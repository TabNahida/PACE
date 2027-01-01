#include <pace/http1/protocol.hpp>
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include "gateway/content_hash.hpp"
#include "gateway/upstream.hpp"
#include "http/header_edits.hpp"
#include "http/header_storage.hpp"
#include "http/hop_fields.hpp"
#include "http/host_pattern.hpp"
#include "http/proxy_route.hpp"
#include "http/response_body_buffer.hpp"
#include "http/stream_exchange.hpp"
#include "http/url.hpp"
#include "http1/client_access.hpp"
#include "http1/forwarded_head.hpp"
#include "http1/socket_deadline.hpp"
#include "http1/upgrade.hpp"
#include "net/proxy_protocol.hpp"
#include "net/socket_ops.hpp"
#include "runtime/random_bytes.hpp"
#include "runtime/utf8.hpp"
#include "websocket/upgrade.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <limits>
#include <mutex>
#include <ranges>
#include <span>
#include <sstream>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#ifdef __linux__
#include <poll.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pace::tcp
{
struct idle_probe
{
    // Whether an idle connection has input waiting or has reached end of stream. Either makes it unusable for a new
    // request: an HTTP/1 origin sends nothing between exchanges, so this is nearly always its FIN.
    static bool has_input(stream& socket)
    {
        char byte = 0;
        for (;;)
        {
            if (::recv(socket.native_handle(), &byte, 1, MSG_PEEK) >= 0)
            {
                return true;
            }
            const auto error = net::last_socket_error();
            if (!net::interrupted(error))
            {
                if (!net::would_block(error))
                {
                    return true;
                }
                // A full final body read leaves the speculative read hint set. The
                // idle probe just observed an empty queue. Wait for level readiness
                // on the next exchange instead of repeating recv before the reply.
                if (socket.context().backend() == io_backend::epoll)
                {
                    socket.read_may_be_ready_ = false;
                }
                return false;
            }
        }
    }

#ifdef __linux__
    // Only group concurrent checkouts on the same worker. Each connection
    // has already left the pool and stays owned by its exchange while suspended.
    struct batch
    {
        std::vector<pollfd> sockets;
        std::size_t active = 0;
        std::size_t checked = 0;

        bool available() const noexcept
        {
            // Bound retained space even if more checkouts arrive during a drain.
            return sockets.size() < 256;
        }
    };

    struct checkout
    {
        batch& group;
        stream& socket;
        std::size_t slot;

        checkout(batch& probes, stream& transport)
            : group(probes)
            , socket(transport)
            , slot(group.sockets.size())
        {
            group.sockets.push_back({socket.native_handle(), POLLIN | POLLRDHUP, 0});
            ++group.active;
        }

        checkout(const checkout&) = delete;
        checkout& operator=(const checkout&) = delete;

        ~checkout()
        {
            // A cancelled exchange may unwind before its peers resume.
            group.sockets[slot].fd = -1;
            if (--group.active == 0)
            {
                group.sockets.clear();
                group.checked = 0;
            }
        }

        bool has_input() const
        {
            // New arrivals never inherit the result of an earlier poll.
            if (slot >= group.checked)
            {
                auto pending = std::span(group.sockets).subspan(group.checked);
                if (pending.size() == 1)
                {
                    return idle_probe::has_input(socket);
                }
                // The pool dials plain TCP with SO_RCVLOWAT = 1. A zero-time
                // poll detects any input, FIN, pending error or invalid fd.
                int count;
                do
                {
                    count = ::poll(pending.data(), pending.size(), 0);
                } while (count < 0 && errno == EINTR);
                if (count < 0)
                {
                    return idle_probe::has_input(socket);
                }
                group.checked = group.sockets.size();
            }
            if (group.sockets[slot].revents)
            {
                return true;
            }
            socket.read_may_be_ready_ = false;
            return false;
        }
    };
#endif
};
} // namespace pace::tcp

namespace pace::gateway
{
using http::body_reader;
using http::body_writer;
using http::handler;
using http::header_field;
using http::header_map;
using http::protocol_error;
using http::request;
using http::request_refused;
using http::response;
using http::response_head_handler;
using http::stream_exchange;
using http::stream_failure;
using http::text;
using http::tunnel;
namespace http_url = http::http_url;

namespace
{
bool positive_or_empty(const std::optional<std::chrono::milliseconds>& value) noexcept
{
    return !value || value->count() > 0;
}

using clock_type = std::chrono::steady_clock;

std::string lower(std::string_view s)
{
    return ascii::to_lower(std::string(s));
}

using ascii::iequals;

std::string_view trim(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
    {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
    {
        s.remove_suffix(1);
    }
    return s;
}

template <class Visit>
void visit_tokens(std::string_view s, Visit visit)
{
    while (!s.empty())
    {
        const auto comma = s.find(',');
        visit(trim(s.substr(0, comma)));
        if (comma == std::string_view::npos)
        {
            break;
        }
        s.remove_prefix(comma + 1);
    }
}

std::vector<std::string> tokens(std::string_view s)
{
    std::vector<std::string> result;
    visit_tokens(s, [&](std::string_view token) { result.push_back(lower(token)); });
    return result;
}

std::string prefix_path(std::string p)
{
    if (p.empty() || p.front() != '/' || p.find_first_of("?#\\%") != std::string::npos)
    {
        throw std::invalid_argument("invalid service prefix");
    }
    for (unsigned char c : p)
    {
        if (c <= 32 || c == 127)
        {
            throw std::invalid_argument("invalid service prefix");
        }
    }
    while (p.size() > 1 && p.back() == '/')
    {
        p.pop_back();
    }
    return p;
}

bool matches(std::string_view path, std::string_view prefix)
{
    return path.starts_with(prefix) && (prefix == "/" || path.size() == prefix.size() || path[prefix.size()] == '/');
}

std::string http_date(std::time_t value)
{
    // Many files share an mtime. Reuse only its UTC spelling, never file metadata or bytes.
    thread_local std::time_t last_time{};
    thread_local std::string last_date;
    if (last_time == value && !last_date.empty())
    {
        return last_date;
    }
    std::tm tm{};
#ifdef _WIN32
    if (gmtime_s(&tm, &value) != 0)
    {
        throw std::runtime_error("invalid file timestamp");
    }
#else
    if (!gmtime_r(&value, &tm))
    {
        throw std::runtime_error("invalid file timestamp");
    }
#endif
    constexpr const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    constexpr const char* months[] =
        {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    std::array<char, 64> text{};
    const auto n = std::snprintf(
        text.data(),
        text.size(),
        "%s, %02d %s %04d %02d:%02d:%02d GMT",
        days[tm.tm_wday],
        tm.tm_mday,
        months[tm.tm_mon],
        tm.tm_year + 1900,
        tm.tm_hour,
        tm.tm_min,
        tm.tm_sec
    );
    if (n < 0 || static_cast<std::size_t>(n) >= text.size())
    {
        throw std::runtime_error("invalid file timestamp");
    }
    last_date.assign(text.data(), static_cast<std::size_t>(n));
    last_time = value;
    return last_date;
}

std::string mime(std::string_view name)
{
    const auto dot = name.find_last_of('.');
    const auto ext = name.substr(dot == std::string_view::npos ? name.size() : dot);
    for (const auto& [suffix, type] : std::array<std::pair<std::string_view, std::string_view>, 15>{
             {{".html", "text/html; charset=utf-8"},
              {".htm", "text/html; charset=utf-8"},
              {".css", "text/css; charset=utf-8"},
              {".js", "text/javascript; charset=utf-8"},
              {".json", "application/json"},
              {".txt", "text/plain; charset=utf-8"},
              {".svg", "image/svg+xml"},
              {".png", "image/png"},
              {".jpg", "image/jpeg"},
              {".jpeg", "image/jpeg"},
              {".gif", "image/gif"},
              {".ico", "image/x-icon"},
              {".wasm", "application/wasm"},
              {".woff2", "font/woff2"},
              {".pdf", "application/pdf"}}
         })
    {
        if (iequals(ext, suffix))
        {
            return std::string(type);
        }
    }
    return "application/octet-stream";
}

struct string_hash
{
    using is_transparent = void;

    std::size_t operator()(std::string_view s) const noexcept
    {
        return std::hash<std::string_view>{}(s);
    }
};

using file_version = std::array<std::uint64_t, 7>;

// The file and its version are immutable. Only a successful stat of the same
// version may advance the next check. Worker hints share this deadline.
struct file_stamp
{
    file_version version;
    std::atomic<clock_type::rep> until;

    file_stamp(const file_version& current, clock_type::time_point next)
        : version(current)
        , until(next.time_since_epoch().count())
    {
    }
};

struct file_check
{
    const file_version* version = nullptr;
    clock_type::time_point until{};
    bool probe = false;

    bool accepts(const std::shared_ptr<file_stamp>& file, clock_type::time_point now) const
    {
        if (probe)
        {
            return file && now.time_since_epoch().count() < file->until.load(std::memory_order_relaxed);
        }
        if (!version)
        {
            return true;
        }
        if (!file || *version != file->version)
        {
            return false;
        }
        if (until != clock_type::time_point{})
        {
            // An earlier metadata check may finish after a more recent one.
            const auto next = until.time_since_epoch().count();
            auto previous = file->until.load(std::memory_order_relaxed);
            while (previous < next && !file->until.compare_exchange_weak(previous, next, std::memory_order_relaxed))
            {
            }
        }
        return true;
    }
};

std::size_t cache_cost(std::string_view key, const response& value)
{
    std::size_t bytes = sizeof(response) + 192 + key.size() * 2 + value.body.capacity() + value.content_type.capacity()
                        + value.version.capacity();
    for (const auto& f : value.headers)
    {
        bytes += sizeof(f) + f.name.capacity() + f.value.capacity();
    }
    for (const auto& f : value.trailers)
    {
        bytes += sizeof(f) + f.name.capacity() + f.value.capacity();
    }
    return bytes;
}
} // namespace

struct response_cache::implementation
{
    // Different control blocks point at the same immutable bytes. Only a
    // rotating reader benefits. Plain cache entries never allocate aliases.
    static constexpr std::size_t file_groups = 16;
    using file_owner = std::shared_ptr<const response>;
    using file_aliases = std::array<file_owner, file_groups - 1>;

    static file_owner alias(const file_owner& value)
    {
        auto holder = std::make_shared<file_owner>(value);
        return {std::move(holder), value.get()};
    }

    struct slot
    {
        std::string key;
        std::shared_ptr<const response> value;
        clock_type::time_point expiry{}, inserted{};
        std::size_t cost = 0;
        bool referenced = false;
        std::shared_ptr<file_stamp> file;
        std::unique_ptr<file_aliases> aliases{};
    };

    struct alignas(128) shard
    {
        // Invalidation is written only on mutation, not on a cache hit. Keep it
        // away from the mutex/stats modified by shared-path readers.
        alignas(128) std::atomic<std::uint64_t> generation{0};
        alignas(128) mutable std::mutex mutex;
        std::vector<slot> slots;
        std::unordered_map<std::string, std::size_t, string_hash, std::equal_to<>> index;
        std::size_t hand = 0, budget = 0;
        cache_statistics stats;
        std::size_t remaining_alias_sets = 0;

        void invalidate() noexcept
        {
            const auto value = generation.load(std::memory_order_relaxed);
            // Saturation permanently disables memoization, preventing ABA.
            if (value != UINT64_MAX)
            {
                generation.store(value + 1, std::memory_order_release);
            }
        }

        void erase(std::size_t n)
        {
            auto& s = slots[n];
            if (!s.value)
            {
                return;
            }
            index.erase(s.key);
            stats.bytes -= s.cost;
            --stats.entries;
            if (s.aliases)
            {
                ++remaining_alias_sets;
            }
            s = {};
            invalidate();
        }

        // Both callers sample the clock under the shard lock. A failed interval
        // probe leads to a real metadata check, so only count the final lookup.
        slot* find(std::string_view key, const file_check& check, clock_type::time_point now)
        {
            if (const auto it = index.find(key); it != index.end())
            {
                auto& entry = slots[it->second];
                if (now >= entry.expiry)
                {
                    erase(it->second);
                }
                else if (check.accepts(entry.file, now))
                {
                    ++stats.hits;
                    entry.referenced = true;
                    return &entry;
                }
            }
            if (!check.probe)
            {
                ++stats.misses;
            }
            return nullptr;
        }
    };

    struct file_hint
    {
        std::string key;
        std::weak_ptr<const response> value;
        std::uint8_t warmup = 0;
        std::shared_ptr<file_stamp> file;
        shard* source = nullptr;
        std::uint64_t generation = UINT64_MAX;
        clock_type::time_point expiry{}, inserted{};

        // Promote only after repeated rotating hits, not during scans or
        // rapid replacement. The shard keeps these owners until erasure.
        // Do not count a second hit or touch the eviction clock here.
        void observe(std::size_t group)
        {
            --warmup;
            if (warmup)
            {
                return;
            }
            std::scoped_lock lock(source->mutex);
            if (source->generation.load(std::memory_order_relaxed) != generation)
            {
                return;
            }
            const auto found = source->index.find(key);
            if (found == source->index.end())
            {
                return;
            }
            auto& entry = source->slots[found->second];
            if (!entry.aliases)
            {
                if (!source->remaining_alias_sets)
                {
                    return;
                }
                entry.aliases = std::make_unique<file_aliases>();
                --source->remaining_alias_sets;
            }
            auto& owner = (*entry.aliases)[group - 1];
            if (!owner)
            {
                owner = alias(entry.value);
            }
            value = owner;
        }
    };

    struct reader
    {
        // Rotating static assets get a small weak index. Only the usual last
        // snapshot can keep an evicted body alive in this context.
        static constexpr std::size_t hint_slots = 61, max_hint_key = 256;
        std::shared_ptr<implementation> owner;
        std::string key;
        std::shared_ptr<const response> value;
        std::shared_ptr<file_stamp> file;
        shard* source = nullptr;
        std::uint64_t generation = UINT64_MAX;
        clock_type::time_point expiry{}, inserted{};
        // Only this reactor writes this counter. statistics() may sample it.
        alignas(128) std::atomic<std::uint64_t> hits{0};
        std::vector<file_hint> hints;
        const file_hint* previous = nullptr;
        std::uint8_t consecutive = 0;
        std::size_t group = 0;

        // Alternating files can collide on every lookup. Probe a few nearby
        // weak hints before falling back to the shared shard. The caller
        // still checks the full key, expiry, generation and file metadata.
        file_hint& select_hint(std::string_view name, clock_type::time_point now)
        {
            const auto first = string_hash{}(name) % hints.size();
            auto index = first;
            const auto limit = std::min<std::size_t>(4, hints.size());
            for (std::size_t i = 0; i < limit; ++i)
            {
                auto& candidate = hints[index];
                if (candidate.generation == UINT64_MAX || now >= candidate.expiry || candidate.key == name)
                {
                    return candidate;
                }
                if (++index == hints.size())
                {
                    index = 0;
                }
            }
            return hints[first];
        }

        explicit reader(std::shared_ptr<implementation> p)
            : owner(std::move(p))
        {
            std::scoped_lock lock(owner->readers_mutex);
            group = owner->readers.empty() ? 0 : owner->next_group;
            owner->next_group = (group + 1) % file_groups;
            owner->readers.insert(this);
        }

        ~reader()
        {
            std::scoped_lock lock(owner->readers_mutex);
            owner->retired_hits += hits.load(std::memory_order_relaxed);
            owner->readers.erase(this);
        }
    };

    mutable std::mutex readers_mutex;
    std::unordered_set<reader*> readers;
    std::uint64_t retired_hits = 0;
    std::size_t next_group = 0;
    cache_options options;
    std::vector<std::unique_ptr<shard>> shards;

    explicit implementation(cache_options o)
        : options(o)
    {
        if (o.ttl.count() < 0 || !o.shards || o.shards > 256 || !o.max_entries)
        {
            throw std::invalid_argument("invalid cache limits");
        }
        const auto count = std::min(o.shards, o.max_entries);
        for (std::size_t i = 0; i < count; ++i)
        {
            auto s = std::make_unique<shard>();
            s->budget = o.max_bytes / count + (i < o.max_bytes % count);
            // One weak hint window across this cache, rounded up by shard.
            s->remaining_alias_sets = (reader::hint_slots + count - 1) / count;
            if (o.max_bytes)
            {
                s->slots.resize(o.max_entries / count + (i < o.max_entries % count));
                s->index.reserve(s->slots.size());
            }
            shards.push_back(std::move(s));
        }
    }

    shard& select(std::string_view key) const
    {
        return *shards[string_hash{}(key) % shards.size()];
    }

    // Ordinary response_cache users have no file metadata or publication ticket.
    std::atomic<std::uint64_t> file_epoch{0};

    void fence_loads() noexcept
    {
        auto epoch = file_epoch.load(std::memory_order_relaxed);
        while (epoch != UINT64_MAX
               && !file_epoch
                       .compare_exchange_weak(epoch, epoch + 1, std::memory_order_release, std::memory_order_relaxed))
        {
        }
    }

    bool erase_file(std::string_view key)
    {
        auto& s = select(key);
        std::scoped_lock lock(s.mutex);
        if (auto it = s.index.find(key); it != s.index.end())
        {
            s.erase(it->second);
            return true;
        }
        return false;
    }

    std::optional<cache_hit> get(std::string_view key, file_check check = {});
    void put(
        std::string key,
        response value,
        std::chrono::seconds ttl,
        std::optional<std::uint64_t> ticket = {},
        std::shared_ptr<file_stamp> file = {}
    );

    // The memoized snapshot of this context's last hit, when it is still the unexpired, unmodified entry for `key`.
    [[nodiscard]] const reader* memoized(const reader* local, std::string_view key, clock_type::time_point now) const
    {
        return local && local->value && local->key == key && now < local->expiry && local->generation != UINT64_MAX
                       && local->source->generation.load(std::memory_order_acquire) == local->generation
                   ? local
                   : nullptr;
    }

    // get_copy's lookup: `make(response, age)` on a hit, counting it, or empty. On a running context it remembers the
    // snapshot so repeated hits skip the shard lock; outside one it copies get(). `make` builds the result in place.
    template <class Make>
    static auto find_copy(const std::shared_ptr<implementation>& self, std::string_view key, Make&& make)
        -> std::optional<std::invoke_result_t<Make&, const response&, std::chrono::seconds>>
    {
        return find_snapshot(self, key, [&](const auto& value, auto age) { return make(*value, age); });
    }

    template <class Make>
    static auto find_snapshot(
        const std::shared_ptr<implementation>& self,
        std::string_view key,
        Make&& make,
        bool shared_file = false,
        file_check check = {}
    ) -> std::optional<std::invoke_result_t<Make&, const std::shared_ptr<const response>&, std::chrono::seconds>>
    {
        auto* io = io_context::current();
        if (!io)
        {
            if (auto found = self->get(key, check))
            {
                return make(found->response, found->age);
            }
            return std::nullopt;
        }
        auto* local = static_cast<reader*>(io->find_local_state(self.get()));
        if (!local)
        {
            local = static_cast<reader*>(io->local_state(self, [&] { return std::make_shared<reader>(self); }).get());
        }
        const auto now = clock_type::now();
        if (self->memoized(local, key, now) && check.accepts(local->file, now))
        {
            local->hits.fetch_add(1, std::memory_order_relaxed);
            // Repeatedly sharing the same file would make all workers update
            // one reference count. Alias that snapshot once per hot reader.
            // The owner retains exactly the same bytes, even after eviction.
            constexpr auto promote = 4;
            if (shared_file && local->consecutive < promote)
            {
                ++local->consecutive;
                if (local->consecutive == promote)
                {
                    local->value = alias(local->value);
                }
            }
            return make(local->value, std::chrono::duration_cast<std::chrono::seconds>(now - local->inserted));
        }
        local->consecutive = 0;
        local->value.reset();
        // A cache hit can rotate among a few files on every request. A weak
        // reference does not keep the body alive. The generation check also
        // rejects a stale entry while another response still owns the bytes.
        file_hint* hint = nullptr;
        const bool remember = shared_file && key.size() <= reader::max_hint_key && self->options.max_entries > 1;
        if (remember && !local->hints.empty())
        {
            hint = &local->select_hint(key, now);
            if (hint->generation != UINT64_MAX && now < hint->expiry && hint->key == key
                && hint->source->generation.load(std::memory_order_acquire) == hint->generation)
            {
                if (auto pinned = hint->value.lock(); pinned && check.accepts(hint->file, now))
                {
                    local->hits.fetch_add(1, std::memory_order_relaxed);
                    if (hint->warmup)
                    {
                        hint->observe(local->group);
                    }
                    // If rotation stops, restore the single-file fast path.
                    // The index is sized once, only comparing the slot address.
                    if (std::exchange(local->previous, hint) == hint)
                    {
                        local->key = key;
                        local->value = pinned;
                        local->file = hint->file;
                        local->source = hint->source;
                        local->generation = hint->generation;
                        local->expiry = hint->expiry;
                        local->inserted = hint->inserted;
                    }
                    return make(
                        std::move(pinned),
                        std::chrono::duration_cast<std::chrono::seconds>(now - hint->inserted)
                    );
                }
            }
        }
        local->previous = nullptr;
        const bool rotating = remember && !hint && !local->key.empty() && local->key != key;
        auto& s = self->select(key);
        {
            std::scoped_lock lock(s.mutex);
            const auto* value = s.find(key, check, clock_type::now());
            if (!value)
            {
                return std::nullopt;
            }
            local->key = key;
            local->value = value->value;
            local->file = value->file;
            local->source = &s;
            local->generation = s.generation.load(std::memory_order_relaxed);
            local->expiry = value->expiry;
            local->inserted = value->inserted;
        }
        if (rotating)
        {
            local->hints.resize(std::min<std::size_t>(self->options.max_entries, reader::hint_slots));
            hint = &local->select_hint(key, now);
        }
        if (hint)
        {
            hint->generation = UINT64_MAX;
            hint->key = key;
            hint->source = &s;
            hint->file = local->file;
            hint->value = local->value;
            // Group zero uses the original control block.
            hint->warmup = local->group ? 16 : 0;
            hint->expiry = local->expiry;
            hint->inserted = local->inserted;
            hint->generation = local->generation;
        }
        return make(
            local->value,
            std::chrono::duration_cast<std::chrono::seconds>(clock_type::now() - local->inserted)
        );
    }

    // Whether find_copy would hit an entry without trailers. Counts nothing and changes nothing.
    [[nodiscard]] bool fresh_without_trailers(std::string_view key) const
    {
        const auto now = clock_type::now();
        if (auto* io = io_context::current())
        {
            if (const auto* local = memoized(static_cast<const reader*>(io->find_local_state(this)), key, now))
            {
                return local->value->trailers.empty();
            }
        }
        auto& s = select(key);
        std::scoped_lock lock(s.mutex);
        const auto it = s.index.find(key);
        return it != s.index.end() && clock_type::now() < s.slots[it->second].expiry
               && s.slots[it->second].value->trailers.empty();
    }
};

response_cache::response_cache(cache_options options)
    : impl_(std::make_shared<implementation>(options))
{
}

response_cache::~response_cache() = default;

std::optional<cache_hit> response_cache::get(std::string_view key) const
{
    return impl_->get(key);
}

std::optional<cache_hit> response_cache::implementation::get(std::string_view key, file_check check)
{
    auto& s = select(key);
    std::scoped_lock lock(s.mutex);
    const auto now = clock_type::now();
    if (const auto* value = s.find(key, check, now))
    {
        return cache_hit{value->value, std::chrono::duration_cast<std::chrono::seconds>(now - value->inserted)};
    }
    return {};
}

std::optional<cache_copy> response_cache::get_copy(std::string_view key) const
{
    return implementation::find_copy(
        impl_,
        key,
        [](const response& value, std::chrono::seconds age) { return cache_copy{value, age}; }
    );
}

void response_cache::put(std::string key, response value, std::chrono::seconds ttl)
{
    impl_->put(std::move(key), std::move(value), ttl);
}

void response_cache::implementation::put(
    std::string key,
    response value,
    std::chrono::seconds ttl,
    std::optional<std::uint64_t> ticket,
    std::shared_ptr<file_stamp> file
)
{
    if (value.body_view().size() > options.max_object_bytes || ttl.count() <= 0 || !options.max_bytes)
    {
        return;
    }
    ttl = std::min(ttl, options.ttl);
    if (ttl.count() <= 0)
    {
        return;
    }
    if (value.shared_body)
    {
        // Keep cache accounting independent of the size of an aliased owner.
        value.body = value.take_body();
    }
    const auto cost = cache_cost(key, value) + (file ? sizeof(file_stamp) : 0);
    auto& s = select(key);
    if (cost > s.budget)
    {
        return;
    }
    auto snapshot = std::make_shared<const response>(std::move(value));
    std::scoped_lock lock(s.mutex);
    // Check publication under the same shard lock as removal. An invalidation
    // must also fence an in-flight fill when there was no cached entry yet.
    if (ticket && (*ticket == UINT64_MAX || *ticket != file_epoch.load(std::memory_order_acquire)))
    {
        return;
    }
    if (const auto it = s.index.find(key); it != s.index.end())
    {
        s.erase(it->second);
    }
    while (s.stats.bytes > s.budget - cost || s.stats.entries == s.slots.size())
    {
        auto& slot = s.slots[s.hand];
        if (slot.value)
        {
            if (slot.referenced && slot.expiry > clock_type::now())
            {
                slot.referenced = false;
            }
            else
            {
                s.erase(s.hand);
                ++s.stats.evictions;
            }
        }
        s.hand = (s.hand + 1) % s.slots.size();
    }
    while (s.slots[s.hand].value)
    {
        s.hand = (s.hand + 1) % s.slots.size();
    }
    const auto now = clock_type::now();
    const auto maximum = std::chrono::duration_cast<std::chrono::seconds>(clock_type::time_point::max() - now);
    const auto expiry = ttl >= maximum ? clock_type::time_point::max() : now + ttl;
    s.index.emplace(key, s.hand);
    s.slots[s.hand] = {std::move(key), std::move(snapshot), expiry, now, cost, true, std::move(file)};
    s.stats.bytes += cost;
    ++s.stats.entries;
    s.invalidate();
}

void response_cache::clear()
{
    for (auto& pointer : impl_->shards)
    {
        auto& s = *pointer;
        std::scoped_lock lock(s.mutex);
        for (std::size_t i = 0; i < s.slots.size(); ++i)
        {
            s.erase(i);
        }
    }
}

cache_statistics response_cache::statistics() const
{
    cache_statistics result;
    {
        std::scoped_lock lock(impl_->readers_mutex);
        result.hits = impl_->retired_hits;
        for (const auto* reader : impl_->readers)
        {
            result.hits += reader->hits.load(std::memory_order_relaxed);
        }
    }
    for (const auto& pointer : impl_->shards)
    {
        const auto& s = *pointer;
        std::scoped_lock lock(s.mutex);
        result.hits += s.stats.hits;
        result.misses += s.stats.misses;
        result.evictions += s.stats.evictions;
        result.bytes += s.stats.bytes;
        result.entries += s.stats.entries;
    }
    return result;
}

namespace
{
// Decode into the owned target. NUL separators let openat borrow each validated
// component directly; the string supplies the final terminator.
void decode_file_path(std::string& target, std::string_view input, bool dotfiles)
{
    std::size_t written = 0;
    std::size_t start = 0;
    auto check_segment = [&]
    {
        const auto part = std::string_view(target).substr(start, written - start);
        // File names are UTF-8 on every platform: Windows converts them to UTF-16, and one spelling of a name
        // keeps the cache key and the file system in agreement.
        if (part == "." || part == ".." || (!dotfiles && part.front() == '.') || part.back() == '.'
            || part.back() == ' ' || !pace::detail::valid_utf8(part))
        {
            throw std::invalid_argument("unsafe path segment");
        }
    };
    const auto hex = [](char c) -> int
    {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f')
        {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F')
        {
            return c - 'A' + 10;
        }
        return -1;
    };
    for (std::size_t i = 0; i < input.size(); ++i)
    {
        unsigned char c = input[i];
        if (c == '%')
        {
            if (i + 2 >= input.size() || hex(input[i + 1]) < 0 || hex(input[i + 2]) < 0)
            {
                throw std::invalid_argument("bad path escape");
            }
            c = static_cast<unsigned char>(hex(input[i + 1]) * 16 + hex(input[i + 2]));
            i += 2;
        }
        if (c < 32 || c == 127 || c == '\\' || c == ':' || c == '#')
        {
            throw std::invalid_argument("bad path character");
        }
        if (c == '/')
        {
            if (written != start)
            {
                check_segment();
                target[written++] = '\0';
                start = written;
            }
        }
        else
        {
            target[written++] = static_cast<char>(c);
        }
    }
    if (written != start)
    {
        check_segment();
    }
    else if (written)
    {
        --written;
    }
    target.resize(written);
}

std::string_view next_file_segment(std::string_view& parts)
{
    const auto end = parts.find('\0');
    const auto part = parts.substr(0, end);
    parts.remove_prefix(end == std::string_view::npos ? parts.size() : end + 1);
    return part;
}
#ifdef _WIN32
struct file_handle
{
    HANDLE value = INVALID_HANDLE_VALUE;

    ~file_handle()
    {
        if (value != INVALID_HANDLE_VALUE)
        {
            CloseHandle(value);
        }
    }
};

std::wstring final_path(HANDLE h)
{
    std::wstring result(32768, L'\0');
    const auto n = GetFinalPathNameByHandleW(h, result.data(), static_cast<DWORD>(result.size()), FILE_NAME_NORMALIZED);
    if (!n || n >= result.size())
    {
        throw std::runtime_error("cannot resolve file handle");
    }
    result.resize(n);
    return result;
}

// Whether a component of `relative`, a resolved path below the root, starts with a dot. `skip_last` leaves out the
// final component.
bool hidden_component(std::wstring_view relative, bool skip_last) noexcept
{
    while (!relative.empty())
    {
        const auto end = relative.find(L'\\');
        if (end == std::wstring_view::npos && skip_last)
        {
            return false;
        }
        if (relative.front() == L'.')
        {
            return true;
        }
        relative.remove_prefix(end == std::wstring_view::npos ? relative.size() : end + 1);
    }
    return false;
}
#else
struct file_handle
{
    int value = -1;

    file_handle() = default;
    file_handle(const file_handle&) = delete;
    file_handle& operator=(const file_handle&) = delete;

    ~file_handle()
    {
        if (value >= 0)
        {
            ::close(value);
        }
    }
};

// The descriptor and the directory-relative lookup must identify the same
// version. Include ctime because a writer may preserve mtime and length.
file_version version_of(const struct stat& info)
{
#ifdef __APPLE__
    const auto modified = info.st_mtimespec;
    const auto changed = info.st_ctimespec;
#else
    const auto modified = info.st_mtim;
    const auto changed = info.st_ctim;
#endif
    return {
        static_cast<std::uint64_t>(info.st_dev),
        static_cast<std::uint64_t>(info.st_ino),
        static_cast<std::uint64_t>(info.st_size),
        static_cast<std::uint64_t>(modified.tv_sec),
        static_cast<std::uint64_t>(modified.tv_nsec),
        static_cast<std::uint64_t>(changed.tv_sec),
        static_cast<std::uint64_t>(changed.tv_nsec)
    };
}

#endif
struct file_conditions
{
    std::string_view none, since, range, if_range;
    bool cache_control{}, pragma{};

    explicit file_conditions(const header_map& headers)
    {
        // A static response needs up to six fields. Keep the same first
        // occurrence as request::header(), including an empty first value.
        for (const auto& field : std::views::reverse(headers))
        {
            const std::string_view name = field.name;
            if (ascii::iequals(name, "Range"))
            {
                range = field.value;
            }
            else if (ascii::iequals(name, "If-Range"))
            {
                if_range = field.value;
            }
            else if (ascii::iequals(name, "If-None-Match"))
            {
                none = field.value;
            }
            else if (ascii::iequals(name, "If-Modified-Since"))
            {
                since = field.value;
            }
            else if (ascii::iequals(name, "Cache-Control"))
            {
                cache_control = !field.value.empty();
            }
            else if (ascii::iequals(name, "Pragma"))
            {
                pragma = !field.value.empty();
            }
        }
    }
};

void condition_file(response& result, const request& req, const file_conditions& fields)
{
    if (result.status != 200)
    {
        return;
    }
    const auto none = fields.none;
    bool unchanged = false;
    if (!none.empty())
    {
        const auto etag = result.header("ETag");
        auto remaining = none;
        while (!remaining.empty())
        {
            auto comma = remaining.find(',');
            auto part = trim(remaining.substr(0, comma));
            if (part.starts_with("W/"))
            {
                part.remove_prefix(2);
            }
            if (part == "*" || part == etag)
            {
                unchanged = true;
            }
            if (comma == std::string_view::npos)
            {
                break;
            }
            remaining.remove_prefix(comma + 1);
        }
    }
    else if (const auto since = fields.since; !since.empty())
    {
        unchanged = since == result.header("Last-Modified");
    }
    if (unchanged)
    {
        result.status = 304;
        result.body.clear();
        result.shared_body.reset();
        return;
    }
    // Range applies only to GET; HEAD describes the complete representation.
    if (req.method != "GET")
    {
        return;
    }
    auto range = fields.range;
    // Ignore unsupported units/multiple ranges; never build a multipart body.
    if (!range.starts_with("bytes=") || range.find(',') != std::string_view::npos)
    {
        return;
    }
    const auto if_range = fields.if_range;
    if (!if_range.empty() && if_range != result.header("ETag") && if_range != result.header("Last-Modified"))
    {
        return;
    }
    range.remove_prefix(6);
    auto dash = range.find('-');
    if (dash == std::string_view::npos)
    {
        return;
    }
    auto number = [](std::string_view s, std::size_t& value)
    {
        auto [p, e] = std::from_chars(s.data(), s.data() + s.size(), value);
        return !s.empty() && e == std::errc{} && p == s.data() + s.size();
    };
    const auto size = result.body_view().size();
    std::size_t first = 0;
    std::size_t last = size ? size - 1 : 0;
    bool valid;
    if (dash == 0)
    {
        std::size_t suffix = 0;
        valid = number(range.substr(1), suffix) && suffix != 0;
        first = suffix >= size ? 0 : size - suffix;
    }
    else
    {
        valid = number(range.substr(0, dash), first);
        if (dash + 1 < range.size())
        {
            valid = number(range.substr(dash + 1), last) && valid;
        }
        last = size ? std::min(last, size - 1) : 0;
    }
    if (!valid)
    {
        return;
    }
    if (!size || first >= size || first > last)
    {
        result.status = 416;
        result.body.clear();
        result.shared_body.reset();
        result.headers.push_back({"Content-Range", "bytes */" + std::to_string(size)});
    }
    else
    {
        result.status = 206;
        result.body = result.body_view().substr(first, last - first + 1);
        result.shared_body.reset();
        result.headers.push_back(
            {"Content-Range",
             "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(size)}
        );
    }
}
} // namespace

struct static_files::implementation
{
    std::string prefix;
    std::filesystem::path root;
    static_files_options options;
    response_cache cache;
    file_handle root_handle;
#ifdef _WIN32
    std::wstring root_name;
#endif
    implementation(std::string p, std::filesystem::path directory, static_files_options o)
        : prefix(prefix_path(std::move(p)))
        , root(std::move(directory))
        , options(std::move(o))
        , cache(options.cache)
    {
        if (options.revalidate_interval.count() < 0)
        {
            throw std::invalid_argument("negative file revalidation interval");
        }
        if (!options.index.empty()
            && (options.index.find_first_of("/\\:%") != std::string::npos || options.index == "."
                || options.index == ".."))
        {
            throw std::invalid_argument("index must be a filename");
        }
        for (unsigned char c : options.cache_control)
        {
            if (c < 32 || c == 127)
            {
                throw std::invalid_argument("invalid cache-control");
            }
        }
#ifdef _WIN32
        root_handle.value = CreateFileW(
            root.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS,
            nullptr
        );
        if (root_handle.value == INVALID_HANDLE_VALUE)
        {
            throw std::system_error(GetLastError(), std::system_category(), "static root");
        }
        root_name = final_path(root_handle.value);
        if (root_name.back() != L'\\')
        {
            root_name += L'\\';
        }
#else
        root_handle.value = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (root_handle.value < 0)
        {
            throw std::system_error(errno, std::generic_category(), "static root");
        }
#endif
    }

    void decode(std::string_view path, std::string& decoded) const
    {
        const auto relative = path.substr(prefix == "/" ? 1 : prefix.size());
        if (decoded.size() < relative.size())
        {
            decoded.resize(relative.size());
        }
        decode_file_path(decoded, relative, options.allow_dotfiles);
    }

    bool invalidate(std::string_view path)
    {
        if (path.find('#') != std::string_view::npos)
        {
            throw std::invalid_argument("unexpected fragment in file path");
        }
        path = path.substr(0, path.find('?'));
        if (!matches(path, prefix))
        {
            throw std::invalid_argument("path outside static file mount");
        }
        std::string key;
        decode(path, key);
        // A directory and its explicit index URL use distinct request keys.
        // No filesystem lookup is needed even if the file has been deleted.
        std::string child;
        if (!options.index.empty())
        {
            child = key;
            if (!child.empty())
            {
                child.push_back('\0');
            }
            child += options.index;
        }
        auto& storage = *cache.impl_;
        storage.fence_loads();
        bool removed = storage.erase_file(key);
        if (!child.empty())
        {
            removed |= storage.erase_file(child);
            const auto parent = key.rfind('\0');
            const auto name = std::string_view(key).substr(parent == std::string::npos ? 0 : parent + 1);
            if (name == options.index)
            {
                removed |=
                    storage.erase_file(std::string_view(key).substr(0, parent == std::string::npos ? 0 : parent));
            }
        }
        return removed;
    }

    std::optional<response> find_file(std::string_view key, file_check check = {}) const
    {
        return response_cache::implementation::find_snapshot(
            cache.impl_,
            key,
            [this](auto&& owner, std::chrono::seconds)
            {
                const auto& value = *owner;
                response copy{.body = {}, .content_type = {}};
                if (options.share_cached_body && !value.body.empty())
                {
                    http::detail::idle_file_headers::local().copy(copy, value);
                    copy.shared_body =
                        std::shared_ptr<const std::string>(std::forward<decltype(owner)>(owner), &value.body);
                    return copy;
                }
                copy.content_type = value.content_type;
                copy.headers = value.headers;
                http::response_body_buffer::acquire(copy.body, value.body.size());
                copy.body.assign(value.body);
                return copy;
            },
            options.share_cached_body,
            check
        );
    }

#ifndef _WIN32
    clock_type::time_point next_validation() const
    {
        const auto duration = options.revalidate_interval;
        if (!duration.count())
        {
            return {};
        }
        const auto now = clock_type::now();
        const auto room = clock_type::time_point::max() - now;
        return duration >= std::chrono::duration_cast<std::chrono::milliseconds>(room) ? clock_type::time_point::max()
                                                                                       : now + duration;
    }

    std::optional<response> checked_file(int parent, const char* leaf, std::string_view path) const
    {
        // Intermediate directories are already open. Never hand a multi-component
        // path to fstatat: AT_SYMLINK_NOFOLLOW only applies to the last component.
        const auto until = next_validation();
        struct stat info{};
        if (::fstatat(parent, leaf, &info, AT_SYMLINK_NOFOLLOW) < 0)
        {
            // A missing leaf is a complete lookup, including for an optional
            // representation or index. Do not open it again or cache the miss.
            if (errno == ENOENT)
            {
                return text("Not Found\n", 404);
            }
            return {};
        }
        if (S_ISREG(info.st_mode))
        {
            const auto version = version_of(info);
            return find_file(path, {&version, until});
        }
        return {};
    }
#endif

    response load(const std::string& path, [[maybe_unused]] bool revalidate, [[maybe_unused]] std::uint64_t ticket)
    {
        std::string_view parts = path;
        std::string_view filename = options.index;
        file_handle file;
        std::uint64_t size = 0;
        std::time_t modified = 0;
#ifdef _WIN32
        // UTF-8 path components (std::filesystem::u8path is deprecated in C++20).
        const auto utf8 = [](std::string_view text)
        { return std::filesystem::path(std::u8string(text.begin(), text.end())); };
        auto name = root;
        bool indexed = false;
        while (!parts.empty())
        {
            filename = next_file_segment(parts);
            name /= utf8(filename);
            const auto attrs = GetFileAttributesW(name.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
            {
                return text("Not Found\n", 404);
            }
        }
        if (GetFileAttributesW(name.c_str()) & FILE_ATTRIBUTE_DIRECTORY)
        {
            if (options.index.empty())
            {
                return text("Not Found\n", 404);
            }
            name /= utf8(options.index);
            filename = options.index;
            indexed = true;
        }
        file.value = CreateFileW(
            name.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr
        );
        if (file.value == INVALID_HANDLE_VALUE)
        {
            return text("Not Found\n", 404);
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file.value, &info)
            || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
            || GetFileType(file.value) != FILE_TYPE_DISK)
        {
            return text("Not Found\n", 404);
        }
        const auto resolved = final_path(file.value);
        if (resolved.size() <= root_name.size()
            || _wcsnicmp(resolved.c_str(), root_name.c_str(), root_name.size()) != 0)
        {
            return text("Not Found\n", 404);
        }
        // The request may have named a component by an alias the segment checks never saw, such as the 8.3 short
        // name GIT~1 for .git. Apply the dotfile rule to the names the file system reports. The configured index
        // is the operator's choice and is exempt, as it is from the request checks.
        if (!options.allow_dotfiles && hidden_component(std::wstring_view(resolved).substr(root_name.size()), indexed))
        {
            return text("Not Found\n", 404);
        }
        size = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        const auto timestamp =
            (std::uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32) | info.ftLastWriteTime.dwLowDateTime;
        modified = static_cast<std::time_t>(timestamp / 10000000 - 11644473600ULL);
#else
        // Borrow the retained root until the first component is opened.
        // No dup/close pair is needed for ordinary file paths.
        while (!parts.empty())
        {
            // Every decoded segment ends in NUL, including the last one.
            const auto* leaf = parts.data();
            filename = next_file_segment(parts);
            const auto parent = file.value < 0 ? root_handle.value : file.value;
            if (revalidate && parts.empty())
            {
                if (auto hit = checked_file(parent, leaf, path))
                {
                    return std::move(*hit);
                }
            }
            const auto fd = ::openat(
                parent,
                leaf,
                O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | (parts.empty() ? 0 : O_DIRECTORY)
            );
            if (fd < 0)
            {
                return text("Not Found\n", 404);
            }
            if (file.value >= 0)
            {
                ::close(file.value);
            }
            file.value = fd;
        }
        struct stat st{};
        if (::fstat(file.value < 0 ? root_handle.value : file.value, &st) < 0)
        {
            return text("Not Found\n", 404);
        }
        if (S_ISDIR(st.st_mode))
        {
            if (options.index.empty())
            {
                return text("Not Found\n", 404);
            }
            const auto parent = file.value < 0 ? root_handle.value : file.value;
            if (revalidate)
            {
                if (auto hit = checked_file(parent, options.index.c_str(), path))
                {
                    return std::move(*hit);
                }
            }
            const auto fd = ::openat(parent, options.index.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0)
            {
                return text("Not Found\n", 404);
            }
            if (file.value >= 0)
            {
                ::close(file.value);
            }
            file.value = fd;
            filename = options.index;
            if (::fstat(file.value, &st) < 0)
            {
                return text("Not Found\n", 404);
            }
        }
        if (!S_ISREG(st.st_mode) || st.st_size < 0)
        {
            return text("Not Found\n", 404);
        }
        size = static_cast<std::uint64_t>(st.st_size);
        modified = st.st_mtime;
#endif
        if (size > options.max_file_bytes || size > std::numeric_limits<std::size_t>::max())
        {
            // The request is fine and the file exists; the server is configured not to serve it. 413 would blame
            // a request body that a GET does not have.
            return text("File exceeds the configured size limit\n", 500);
        }
        response result{.body = {}, .content_type = mime(filename)};
        http::response_body_buffer::prepare_overwrite(result.body, static_cast<std::size_t>(size));
        std::size_t offset = 0;
        while (offset < result.body.size())
        {
#ifdef _WIN32
            DWORD n = 0;
            if (!ReadFile(
                    file.value,
                    result.body.data() + offset,
                    static_cast<DWORD>(std::min<std::size_t>(result.body.size() - offset, 65536)),
                    &n,
                    nullptr
                ))
            {
                return text("File read failed\n", 500);
            }
#else
            const auto n = ::read(file.value, result.body.data() + offset, result.body.size() - offset);
            if (n < 0 && errno == EINTR)
            {
                continue;
            }
            if (n < 0)
            {
                return text("File read failed\n", 500);
            }
#endif
            if (!n)
            {
                return text("File changed during read\n", 503);
            }
            offset += static_cast<std::size_t>(n);
        }
        const auto hash = content_hash(result.body);
        // Quotes, 16 hexadecimal digits, a dash and 20 decimal digits.
        std::array<char, 39> buffer{};
        buffer.front() = '"';
        auto* end = std::to_chars(buffer.data() + 1, buffer.data() + buffer.size(), hash, 16).ptr;
        *end++ = '-';
        end = std::to_chars(end, buffer.data() + buffer.size(), size).ptr;
        *end++ = '"';
        result.headers.reserve(options.cache_control.empty() ? 4 : 5);
        result.headers.push_back({"ETag", std::string(buffer.data(), end)});
        result.headers.push_back({"Last-Modified", http_date(modified)});
        result.headers.push_back({"Accept-Ranges", "bytes"});
        result.headers.push_back({"X-Content-Type-Options", "nosniff"});
        if (!options.cache_control.empty())
        {
            result.headers.push_back({"Cache-Control", options.cache_control});
        }
#ifndef _WIN32
        // Do not publish a snapshot from the current timestamp tick (even on
        // second-resolution filesystems), or from a file changed during read.
        if (revalidate && size <= options.cache.max_object_bytes && std::difftime(std::time(nullptr), st.st_ctime) >= 2)
        {
            const auto until = next_validation();
            struct stat after{};
            if (::fstat(file.value, &after) == 0 && version_of(st) == version_of(after))
            {
                cache.impl_
                    ->put(path, result, options.cache.ttl, ticket, std::make_shared<file_stamp>(version_of(st), until));
            }
        }
#endif
        return result;
    }

    response respond(const request& req, std::string& decoded)
    {
        if (req.method != "GET" && req.method != "HEAD")
        {
            return response{.status = 405, .body = "Method Not Allowed\n", .headers = {{"Allow", "GET, HEAD"}}};
        }
        const auto path = req.path();
        if (!matches(path, prefix))
        {
            return text("Not Found\n", 404);
        }
        try
        {
            decode(path, decoded);
        }
        catch (const std::invalid_argument&)
        {
            return text("Invalid path\n", 400);
        }
        const file_conditions fields(req.headers);
        const bool use_cache = options.cache.max_bytes && !fields.cache_control && !fields.pragma;
        const bool ttl_cache = use_cache && !options.revalidate;
#ifdef _WIN32
        constexpr bool probe = false;
#else
        const bool probe = use_cache && options.revalidate && options.revalidate_interval.count() > 0;
#endif
        if (ttl_cache || probe)
        {
            if (auto cached = find_file(decoded, {.probe = probe}))
            {
                condition_file(*cached, req, fields);
                return std::move(*cached);
            }
        }
        const auto ticket = use_cache ? cache.impl_->file_epoch.load(std::memory_order_acquire) : 0;
        auto result = load(decoded, use_cache && options.revalidate, ticket);
        if (ttl_cache && result.status == 200)
        {
            cache.impl_->put(decoded, result, options.cache.ttl, ticket);
        }
        condition_file(result, req, fields);
        return result;
    }

    static task<response> serve(std::shared_ptr<implementation> self, request req)
    {
        co_return self->respond(req, req.target);
    }
};

static_files::static_files(std::string prefix, std::filesystem::path directory, static_files_options options)
    : impl_(std::make_shared<implementation>(std::move(prefix), std::move(directory), std::move(options)))
{
}

task<response> static_files::operator()(request incoming) const
{
    return implementation::serve(impl_, std::move(incoming));
}

response static_files::serve(const request& incoming) const
{
    std::string decoded;
    return impl_->respond(incoming, decoded);
}

http::handler static_files::as_handler() const
{
    return [files = *this](const request& incoming) { return files.serve(incoming); };
}

bool static_files::invalidate(std::string_view path) const
{
    return impl_->invalidate(path);
}

void static_files::clear_cache() const
{
    impl_->cache.impl_->fence_loads();
    impl_->cache.clear();
}

cache_statistics static_files::cache_statistics() const
{
    return impl_->cache.statistics();
}

namespace
{
// Forwarding fields of a trusted peer that strip_headers keeps on an outgoing request.
enum forwarding_kept : unsigned
{
    keep_forwarded = 1,
    keep_x_forwarded = 2
};

bool x_forwarded_identity(std::string_view name)
{
    return iequals(name, "x-forwarded-for") || iequals(name, "x-forwarded-proto") || iequals(name, "x-forwarded-host");
}

// Whether `name` equals the lower-case, dashed `expected` when ASCII case is ignored and '_' counts as '-': CGI,
// WSGI, PHP and Rack fold X_Forwarded_For and X-Forwarded-For into the same variable.
bool folded_equals(std::string_view name, std::string_view expected)
{
    if (name.size() != expected.size())
    {
        return false;
    }
    for (std::size_t index = 0; index < name.size(); ++index)
    {
        const char c = name[index] == '_' ? '-' : ascii::to_lower(name[index]);
        if (c != expected[index])
        {
            return false;
        }
    }
    return true;
}

// Forwarded and X-Forwarded-*, also spelled with underscores.
bool forwarding_field(std::string_view name)
{
    return folded_equals(name, "forwarded") || (name.size() >= 12 && folded_equals(name.substr(0, 12), "x-forwarded-"));
}

// The client address as forwarding fields write it: an IPv4-mapped IPv6 address as plain IPv4.
std::string_view client_address(const tcp::endpoint& peer)
{
    std::string_view address = peer.address;
    if (address.size() > 7 && iequals(address.substr(0, 7), "::ffff:") && address.find('.') != std::string_view::npos)
    {
        address.remove_prefix(7);
    }
    return address;
}

void strip_headers(
    header_map& headers,
    bool outgoing_request,
    std::string* content_type = nullptr,
    const http::proxy_request_fields* parsed = nullptr,
    unsigned keep = 0,
    std::vector<std::string>* excluded = nullptr
)
{
    std::vector<std::string> named;
    if (!parsed)
    {
        for (const auto& f : headers)
        {
            if (iequals(f.name, "Connection"))
            {
                visit_tokens(
                    f.value,
                    [&](std::string_view token)
                    {
                        if (content_type && iequals(token, "content-type"))
                        {
                            content_type->clear();
                        }
                        if (!iequals(token, "keep-alive"))
                        {
                            named.emplace_back(token);
                        }
                    }
                );
            }
        }
    }
    const std::span<const std::string> nominated = parsed ? parsed->nominated : std::span<const std::string>(named);
    headers.erase_if(
        [&](const header_field& f)
        {
            const std::string_view name = f.name;
            if (http::hop_field(name))
            {
                return true;
            }
            if ((parsed && parsed->close_named && iequals(name, "close"))
                || std::ranges::any_of(nominated, [&](const auto& token) { return iequals(token, name); }))
            {
                return true;
            }
            if (outgoing_request)
            {
                if (((keep & keep_forwarded) && iequals(name, "forwarded"))
                    || ((keep & keep_x_forwarded) && x_forwarded_identity(name)))
                {
                    return false;
                }
                return iequals(name, "host") || iequals(name, "expect") || forwarding_field(name);
            }
            return iequals(name, "content-type");
        }
    );
    if (excluded)
    {
        *excluded = std::move(named);
    }
}

void strip_response_headers(response& message)
{
    strip_headers(message.headers, false, &message.content_type);
}

bool has_connection_upgrade(const header_map& headers)
{
    return std::ranges::any_of(
        headers,
        [](const auto& field)
        {
            if (!iequals(field.name, "Connection"))
            {
                return false;
            }
            const auto list = tokens(field.value);
            return std::ranges::find(list, "upgrade") != list.end();
        }
    );
}

std::string upgrade_protocols(const header_map& headers)
{
    std::string result;
    for (const auto& field : headers)
    {
        if (iequals(field.name, "Upgrade"))
        {
            if (!result.empty())
            {
                result += ", ";
            }
            result += field.value;
        }
    }
    return result;
}

bool valid_connection_policy(http1_connection_policy policy) noexcept
{
    return static_cast<unsigned>(policy) <= static_cast<unsigned>(http1_connection_policy::upgrade_or_close);
}

bool allows_upgrade(http1_connection_policy policy) noexcept
{
    return policy == http1_connection_policy::automatic || policy == http1_connection_policy::upgrade_or_close;
}

bool wants_upgrade(const request& req)
{
    const bool http1 = req.version == "HTTP/1.1";
    return (req.method == "CONNECT" && !req.connect_protocol.empty())
           || (http1 && !req.header("Upgrade").empty() && has_connection_upgrade(req.headers));
}

struct upgrade_request
{
    bool extended;
    std::string protocols;
    std::string key;
};

std::optional<std::uint64_t> content_length(std::string_view field)
{
    std::uint64_t length = 0;
    if (!field.empty())
    {
        const auto [end, error] = std::from_chars(field.data(), field.data() + field.size(), length);
        if (error == std::errc{} && end == field.data() + field.size())
        {
            return length;
        }
    }
    return {};
}

void sanitize_trailers(header_map& fields)
{
    strip_headers(fields, false);
    fields.erase_if([](const auto& field) { return iequals(field.name, "Host"); });
}

bool cache_request(const request& req)
{
    if (req.method != "GET" || !req.body.empty() || req.target.size() > 4096)
    {
        return false;
    }
    return std::none_of(
        req.headers.begin(),
        req.headers.end(),
        [](const auto& f)
        {
            const std::string_view name = f.name;
            return iequals(name, "authorization") || iequals(name, "cookie") || iequals(name, "range")
                   || iequals(name.substr(0, 3), "if-") || iequals(name, "cache-control") || iequals(name, "pragma");
        }
    );
}

bool grpc_type(std::string_view type)
{
    constexpr std::string_view prefix = "application/grpc";
    return iequals(trim(type).substr(0, prefix.size()), prefix);
}

// A route can contain arbitrary bytes, including separators. Frame each component and keep repeated
// representation fields distinct. Freeze the key before rewriting the target or forwarding fields.
std::string routed_cache_key(const request& req, const upstream_route& route, const body_reader* reader)
{
    if (!route.cache_scope || route.cache_scope->empty() || req.chunked || !req.trailers.empty()
        || !req.connect_protocol.empty() || http::wants_event_stream(req)
        || (reader && !req.version.starts_with("HTTP/1.") && !stream_exchange::empty_request(*reader)))
    {
        return {};
    }
    std::string key;
    auto append = [&](std::string_view field)
    {
        key.append(std::to_string(field.size())).push_back(':');
        key.append(field);
    };
    append(*route.cache_scope);
    const bool secure = (req.connection && req.connection->secure) || req.version == "HTTP/3";
    append(req.target_scheme.empty() ? (secure ? "https" : "http") : std::string_view(req.target_scheme));
    append(req.header("Host"));
    append(req.target);
    for (const auto& field : req.headers)
    {
        const std::string_view name = field.name;
        if (iequals(name, "Proxy-Authorization") || iequals(name, "Upgrade") || iequals(name, "Trailer")
            || iequals(name, "Transfer-Encoding")
            || (iequals(name, "Content-Length") && content_length(field.value) != 0)
            || (iequals(name, "Content-Type") && grpc_type(field.value)))
        {
            return {};
        }
        if (iequals(name, "Accept") || iequals(name.substr(0, 7), "Accept-"))
        {
            append(lower(name));
            append(field.value);
        }
    }
    return key;
}

bool routed_cache_response(const response& result)
{
    return result.trailers.empty() && !grpc_type(result.content_type)
           && std::ranges::none_of(
               result.headers,
               [](const auto& field)
               {
                   return iequals(field.name, "Trailer") || iequals(field.name, "grpc-status")
                          || (iequals(field.name, "Content-Type") && grpc_type(field.value));
               }
           );
}

void set_cache_age(response& result, std::chrono::seconds age)
{
    result.headers.erase_if([](const header_field& f) { return iequals(f.name, "Age"); });
    result.headers.push_back({"Age", std::to_string(age.count())});
}

std::chrono::seconds origin_age(const response& result)
{
    std::uint64_t age = 0;
    if (!result.header("Age").empty())
    {
        const auto value = result.header("Age");
        auto [p, e] = std::from_chars(value.data(), value.data() + value.size(), age);
        if (e != std::errc{} || p != value.data() + value.size() || age > 31536000)
        {
            return std::chrono::seconds::max();
        }
    }
    if (!result.header("Date").empty())
    {
        std::istringstream input{std::string(result.header("Date"))};
        input.imbue(std::locale::classic());
        std::tm tm{};
        input >> std::get_time(&tm, "%a, %d %b %Y %H:%M:%S GMT");
        if (input.fail())
        {
            return std::chrono::seconds::max();
        }
#ifdef _WIN32
        const auto timestamp = _mkgmtime(&tm);
#else
        const auto timestamp = timegm(&tm);
#endif
        if (timestamp < 0)
        {
            return std::chrono::seconds::max();
        }
        const auto now = std::time(nullptr);
        if (now > timestamp)
        {
            age = std::max(age, static_cast<std::uint64_t>(now - timestamp));
        }
    }
    return std::chrono::seconds(age);
}

std::chrono::seconds cache_ttl(const response& result, std::chrono::seconds configured, std::chrono::seconds& age)
{
    if (result.status != 200 || result.close)
    {
        return {};
    }
    std::optional<std::chrono::seconds> max_age;
    std::optional<std::chrono::seconds> shared_age;
    bool public_response = false;
    for (const auto& field : result.headers)
    {
        const auto name = lower(field.name);
        if (name == "set-cookie" || name == "vary" || name == "content-range" || name == "pragma")
        {
            return {};
        }
        if (name == "cache-control")
        {
            for (const auto& directive : tokens(field.value))
            {
                if (directive == "public")
                {
                    public_response = true;
                }
                else if (directive.starts_with("max-age=") || directive.starts_with("s-maxage="))
                {
                    auto value = std::string_view(directive).substr(directive.find('=') + 1);
                    std::uint64_t seconds = 0;
                    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
                    if (error != std::errc{} || end != value.data() + value.size() || seconds > 31536000)
                    {
                        return {};
                    }
                    if (directive.starts_with("s-maxage="))
                    {
                        shared_age = std::chrono::seconds(seconds);
                    }
                    else
                    {
                        max_age = std::chrono::seconds(seconds);
                    }
                }
                else
                {
                    return {}; // Unknown/no-store/private/no-cache directives stay uncacheable.
                }
            }
        }
    }
    if (!public_response && !shared_age)
    {
        return {};
    }
    auto ttl = std::min(configured, shared_age.value_or(max_age.value_or(configured)));
    age = origin_age(result);
    if (age >= ttl)
    {
        return {};
    }
    ttl -= age;
    return ttl;
}

// Whether a request path could name something outside its mount once the upstream normalizes it: a "." or ".."
// segment, plain or spelled with %2e, also before a ";parameter"; an encoded slash, backslash or NUL; a raw
// backslash; a %u escape; or escapes that do not decode to UTF-8, such as the overlong dot %c0%ae. The proxy
// forwards paths as received, so it refuses these instead of guessing the upstream's rules.
bool ambiguous_path(std::string_view path)
{
    const auto hex = [](char c) -> int
    {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        c = static_cast<char>(c | 0x20);
        return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    // The current segment up to its first ';': how many dots it has, and whether it has anything else.
    std::size_t dots = 0;
    bool other = false;
    bool parameters = false;
    const auto dot_segment = [&] { return !other && (dots == 1 || dots == 2); };
    bool high = false;
    for (std::size_t i = 0; i < path.size(); ++i)
    {
        char c = path[i];
        bool encoded = false;
        if (c == '%' && i + 1 < path.size() && (path[i + 1] | 0x20) == 'u')
        {
            return true;
        }
        if (c == '%' && i + 2 < path.size() && hex(path[i + 1]) >= 0 && hex(path[i + 2]) >= 0)
        {
            c = static_cast<char>(hex(path[i + 1]) * 16 + hex(path[i + 2]));
            if (c == '/' || c == '\\' || c == '\0')
            {
                return true;
            }
            high = high || static_cast<unsigned char>(c) >= 0x80;
            encoded = true;
            i += 2;
        }
        if (c == '\\')
        {
            return true;
        }
        if (c == '/' && !encoded)
        {
            if (dot_segment())
            {
                return true;
            }
            dots = 0;
            other = false;
            parameters = false;
        }
        else if (c == ';' && !encoded)
        {
            parameters = true;
        }
        else if (!parameters)
        {
            if (c == '.')
            {
                ++dots;
            }
            else
            {
                other = true;
            }
        }
    }
    if (dot_segment())
    {
        return true;
    }
    if (!high)
    {
        return false;
    }
    // Rare: the path has escaped bytes above ASCII. Decode it and require UTF-8.
    std::string decoded;
    decoded.reserve(path.size());
    for (std::size_t i = 0; i < path.size(); ++i)
    {
        if (path[i] == '%' && i + 2 < path.size() && hex(path[i + 1]) >= 0 && hex(path[i + 2]) >= 0)
        {
            decoded.push_back(static_cast<char>(hex(path[i + 1]) * 16 + hex(path[i + 2])));
            i += 2;
        }
        else
        {
            decoded.push_back(path[i]);
        }
    }
    return !pace::detail::valid_utf8(decoded);
}

// Whether a request may be sent again after a connection failed before any response byte arrived.
bool replayable(std::string_view method) noexcept
{
    return method == "GET" || method == "HEAD" || method == "PUT" || method == "DELETE" || method == "OPTIONS"
           || method == "TRACE";
}

// A pooled connection failed before any response byte arrived and the request cannot be replayed. The origin
// most likely closed the connection while it was idle, which says nothing about its health.
struct stale_connection
{
};
} // namespace

struct reverse_proxy::implementation
{
    struct connection
    {
        std::unique_ptr<http1::connection> plain;
        std::unique_ptr<http1::basic_connection<any_stream>> routed;
        std::string scope;
#ifdef PACE_HAS_TLS
        std::unique_ptr<http1::secure_connection> secure;
#endif
        clock_type::time_point used{};
        // The socket may outlive the request that created its pool counters.
        std::shared_ptr<pool_counts> pool;
        bool idle = false;
        bool compact_read = false;

        void set_idle(bool value) noexcept
        {
            if (pool && idle != value)
            {
                idle = value;
                if (idle)
                {
                    pool->idle.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    pool->idle.fetch_sub(1, std::memory_order_relaxed);
                }
            }
        }

        ~connection()
        {
            if (pool)
            {
                set_idle(false);
                pool->open.fetch_sub(1, std::memory_order_relaxed);
            }
        }

        bool open() const
        {
#ifdef PACE_HAS_TLS
            if (secure)
            {
                return secure->is_open();
            }
#endif
            return routed ? routed->is_open() : plain && plain->is_open();
        }

        // `started` reports whether any response byte arrived.
        task<void> send(
            const request& req,
            response& result,
            bool& started,
            const response_head_handler& informational,
            http1::forwarded_head* forwarded,
            http::request_stream* streaming,
            http1::gateway_send gateway
        )
        {
            const auto send_request = [&](auto& client)
            {
                return http1::client_access::send_impl(
                    client,
                    req,
                    result,
                    &started,
                    informational,
                    forwarded,
                    streaming,
                    nullptr,
                    gateway
                );
            };
#ifdef PACE_HAS_TLS
            if (secure)
            {
                return send_request(*secure);
            }
#endif
            return routed ? send_request(*routed) : send_request(*plain);
        }
    };

    struct upstream_state
    {
        std::vector<std::unique_ptr<connection>> idle;
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
        upstream_pool multiplex;
#endif
        // Exchanges in progress, upgrades (handshakes and established tunnels), established tunnels, and the
        // established tunnels that hold their own upstream connection (HTTP/1 upgrades).
        std::size_t active = 0, tunnels = 0, established = 0, connected = 0;
        clock_type::time_point failed_until{};
        // Consecutive HTTP/1 exchanges that ran out of time, since the last completed one.
        unsigned timeouts = 0;
    };

    // One slow response is not evidence of a dead upstream; this many in a row with no response between them is.
    static constexpr unsigned timeout_threshold = 3;

    struct reservation
    {
        upstream_state& state;
        bool tunnel;
        bool requesting = true;
        bool connection = false;

        reservation(upstream_state& owner, bool upgrade) noexcept
            : state(owner)
            , tunnel(upgrade)
        {
            ++state.active;
            state.tunnels += tunnel;
        }

        reservation(const reservation&) = delete;
        reservation& operator=(const reservation&) = delete;

        // An established tunnel leaves the exchange count. One that holds its own upstream connection keeps
        // counting against max_connections.
        void establish(bool own_connection) noexcept
        {
            requesting = false;
            connection = own_connection;
            --state.active;
            ++state.established;
            state.connected += connection;
        }

        ~reservation()
        {
            if (requesting)
            {
                --state.active;
            }
            else
            {
                --state.established;
                state.connected -= connection;
            }
            state.tunnels -= tunnel;
        }
    };

    struct worker_state
    {
        std::vector<upstream_state> upstreams;
#ifdef __linux__
        tcp::idle_probe::batch probes;
#endif
        std::size_t cursor = 0;
#ifdef PACE_HAS_TLS
        std::optional<tls::config> tls_http1, tls_http2;
#endif
#ifdef PACE_HAS_HTTP3
        std::optional<tls::config> tls_http3;
        quic::transport_options quic_transport;
#endif
        explicit worker_state(std::size_t n)
            : upstreams(n)
        {
        }
    };

    std::string prefix;
    reverse_proxy_options options;
    std::vector<upstream_destination> upstreams;
    response_cache cache;
    std::atomic<std::size_t> filling_bytes{0};
    // options.trusted_proxies, parsed.
    std::optional<net::proxy_policy> trusted_peers;

    task<void> send_proxy_header(tcp::stream& stream, const request& req) const
    {
        if (const auto format = options.upstream_proxy_protocol)
        {
            const auto* connection = req.connection.get();
            auto info = connection && connection->peer && connection->local ? proxy_protocol::forward(
                                                                                  *format,
                                                                                  *connection->peer,
                                                                                  *connection->local,
                                                                                  connection->proxy_header.get()
                                                                              )
                                                                            : proxy_protocol::header{.format = *format};
            co_await pace::write(stream, proxy_protocol::encode(info));
        }
    }

    implementation(std::string p, const std::vector<std::string>& urls, reverse_proxy_options o)
        : prefix(prefix_path(std::move(p)))
        , options(std::move(o))
        , cache(options.cache)
    {
        if (urls.empty() || !options.max_connections || options.max_idle_connections > options.max_connections
            || !options.relay_window || options.relay_window > http1::forwarded_head::relay_quantum
            || options.timeout.count() <= 0 || options.idle_timeout.count() < 0 || options.fail_timeout.count() < 0
            || !positive_or_empty(options.tunnel_idle_timeout) || !positive_or_empty(options.tunnel_timeout)
            || !positive_or_empty(options.stream_idle_timeout) || !positive_or_empty(options.stream_timeout))
        {
            throw std::invalid_argument("invalid proxy limits");
        }
        if (options.upstream_authority)
        {
            if (options.preserve_host)
            {
                throw std::invalid_argument("upstream_authority and preserve_host are mutually exclusive");
            }
            (void)http::parse_authority(*options.upstream_authority);
        }
        if (options.http1_response_headers && options.response_headers)
        {
            throw std::invalid_argument("http1_response_headers and response_headers are mutually exclusive");
        }
        if (static_cast<unsigned>(options.forwarded) > static_cast<unsigned>(forwarded_headers::both))
        {
            throw std::invalid_argument("invalid forwarded_headers");
        }
        if (!valid_connection_policy(options.http1_connection))
        {
            throw std::invalid_argument("invalid HTTP/1 connection policy");
        }
        if (!options.trusted_proxies.empty())
        {
            try
            {
                trusted_peers.emplace(tcp::proxy_protocol_options{.trusted_sources = options.trusted_proxies});
            }
            catch (const std::exception&)
            {
                throw std::invalid_argument("invalid trusted proxy network");
            }
        }
        if (options.route && (options.upstream_proxy_protocol
#ifdef PACE_HAS_TLS
                              || options.upstream_tls
#endif
                            ))
        {
            throw std::invalid_argument("a routed proxy requires application-owned TLS and PROXY headers");
        }
        for (const auto& url : urls)
        {
            auto target = parse_upstream(url, options);
            upstreams.push_back(std::move(target));
        }
    }

    // Starts the upstream's cooldown. select() passes over a cooling upstream while another one can take the
    // request.
    void fail(upstream_state& state) const
    {
        state.failed_until = deadline::after(options.fail_timeout).time();
        state.timeouts = 0;
        state.idle.clear();
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
        std::erase_if(state.multiplex.sessions, [](const auto& session) { return session->active == 0; });
#endif
    }

    // Records a failed exchange. A connection or protocol failure starts the cooldown at once and a timeout only as
    // the last of timeout_threshold consecutive ones. A response over a size limit never does: the origin answered.
    void failed(upstream_state& state, const std::system_error& error) const
    {
        if (error.code() == std::errc::message_size)
        {
            return;
        }
        if (error.code() == std::errc::timed_out && ++state.timeouts < timeout_threshold)
        {
            return;
        }
        fail(state);
    }

    // A connection that could not be established before the deadline is a connection failure, not a slow
    // response: the failed() that follows starts the cooldown at once.
    void dial_failed(upstream_state& state, const std::system_error& error, deadline expires) const
    {
        if (error.code() == std::errc::timed_out || expires.expired())
        {
            state.timeouts = timeout_threshold - 1;
        }
    }

#ifdef PACE_HAS_TLS
    // The caller's upstream configuration (or the verified defaults) with the ALPN of one upstream scheme.
    tls::config upstream_tls(std::string alpn) const
    {
        auto configured = options.upstream_tls.value_or(tls::config{});
        configured.alpn = {std::move(alpn)};
        return configured;
    }

    const tls::config& trust(worker_state& worker, bool h2) const
    {
        auto& settings = h2 ? worker.tls_http2 : worker.tls_http1;
        if (!settings)
        {
            settings.emplace(upstream_tls(h2 ? "h2" : "http/1.1"));
        }
        return *settings;
    }
#endif

    // The downstream encoder refuses an interim response it cannot forward: a ninth one, or one with a field it
    // manages. That is the upstream's fault, unlike the std::invalid_argument of a request that cannot be encoded.
    [[noreturn]] static void invalid_informational()
    {
        throw protocol_error("upstream sent an informational response that cannot be forwarded");
    }

    static task<void> forward_informational(body_writer& writer, const response& head)
    {
        auto metadata = head;
        strip_response_headers(metadata);
        try
        {
            co_await writer.inform(metadata);
        }
        catch (const std::invalid_argument&)
        {
            invalid_informational();
        }
    }

    static response_head_handler informational_handler(body_writer* writer)
    {
        if (!writer)
        {
            return {};
        }
        return [writer](const response& head) { return forward_informational(*writer, head); };
    }

    http1_connection_policy connection_policy(const upstream_route* route) const noexcept
    {
        return route && route->http1_connection ? *route->http1_connection : options.http1_connection;
    }

    static bool reusable_route(const upstream_route* route)
    {
        return !route || route->reuse_scope.has_value();
    }

    static std::string_view scope_of(const upstream_route* route)
    {
        return route && route->reuse_scope ? std::string_view(*route->reuse_scope) : std::string_view{};
    }

    std::size_t response_limit(const upstream_route* route) const
    {
        return route && route->max_response_bytes ? std::min(*route->max_response_bytes, options.max_response_bytes)
                                                  : options.max_response_bytes;
    }

    // Constructed only for proxies with the new hooks. The wire request remains the working
    // copy. Keep a separate head for the callback and lend it the body only during the call.
    struct header_edits
    {
        const reverse_proxy_options& options;
        std::unique_ptr<request> original;
        std::optional<header_map> filtered;
        std::vector<std::string> nominated;
        std::vector<std::string> excluded;

        explicit header_edits(const reverse_proxy_options& config)
            : options(config)
        {
        }

        header_edits(const reverse_proxy_options& config, request& incoming)
            : header_edits(config)
        {
            if (options.request_headers)
            {
                auto body = std::exchange(incoming.body, {});
                original = std::make_unique<request>(incoming);
                incoming.body = std::move(body);
                for (const auto value : original->headers.get_all("Connection"))
                {
                    visit_tokens(value, [&](std::string_view token) { nominated.emplace_back(token); });
                }
            }
        }

        static bool managed_request_field(std::string_view name)
        {
            return http::hop_field(name) || iequals(name, "Host") || iequals(name, "Expect")
                   || iequals(name, "Early-Data") || iequals(name, "Sec-WebSocket-Key")
                   || iequals(name, "Sec-WebSocket-Version");
        }

        void send(request& outgoing)
        {
            if (!original)
            {
                return;
            }
            if (!filtered)
            {
                filtered.emplace(std::move(outgoing.headers));
            }
            auto& fields = outgoing.headers;
            fields.clear();
            if (filtered->size() > 1)
            {
                fields.reserve(filtered->size() + 1);
            }
            for (const auto& field : *filtered)
            {
                if (!managed_request_field(field.name))
                {
                    fields.push_back(field);
                }
            }
            original->body.swap(outgoing.body);
            try
            {
                options.request_headers(*original, fields);
                http::detail::validate_edited_fields<managed_request_field>(fields, nominated);
            }
            catch (...)
            {
                original->body.swap(outgoing.body);
                throw http1::response_header_error{};
            }
            original->body.swap(outgoing.body);
            for (const auto& field : *filtered)
            {
                if (managed_request_field(field.name))
                {
                    fields.push_back(field);
                }
            }
        }

        void edit(const upstream_route* route, response& head) const
        {
            try
            {
                http::detail::edit_response_fields(
                    head,
                    [&](unsigned status, header_map& fields)
                    {
                        options.response_headers(status, fields);
                        if (route && route->response_headers)
                        {
                            http::detail::validate_edited_fields(fields, excluded);
                            route->response_headers(status, fields);
                        }
                    },
                    excluded
                );
            }
            catch (...)
            {
                throw http1::response_header_error{};
            }
        }
    };

    static void apply_headers(const upstream_route* route, response& head, const header_edits* edits)
    {
        if (edits && edits->options.response_headers)
        {
            edits->edit(route, head);
        }
        else if (route && route->response_headers)
        {
            route->response_headers(head.status, head.headers);
        }
    }

    static void filter_response(response& head, header_edits* edits)
    {
        strip_headers(head.headers, false, &head.content_type, nullptr, 0, edits ? &edits->excluded : nullptr);
    }

    upstream_target target_for(const request& req, std::size_t index, upstream_protocol protocol) const
    {
        const auto& dest = upstreams[index];
        return {protocol, dest.secure, dest.host, dest.port, std::string(upstream_authority(req, index))};
    }

    template <class Transport>
    static task<Transport> routed_dial(
        const std::function<task<Transport>(const upstream_target&)>& connect,
        upstream_target target
    )
    {
        if (!connect)
        {
            throw protocol_error("missing upstream transport factory");
        }
        try
        {
            auto transport = co_await connect(target);
            if (!transport.is_open() || &transport.context() != &this_context())
            {
                throw protocol_error("invalid routed upstream transport");
            }
            const auto alpn = transport.selected_protocol();
            if ((target.protocol == upstream_protocol::http3 && alpn != "h3")
                || (target.protocol == upstream_protocol::http2 && (target.secure ? alpn != "h2" : !alpn.empty()))
                || (target.protocol == upstream_protocol::http1 && !alpn.empty() && alpn != "http/1.1"))
            {
                throw protocol_error("unexpected routed upstream ALPN");
            }
            co_return transport;
        }
        catch (const std::system_error&)
        {
            throw;
        }
        catch (const std::exception&)
        {
            throw protocol_error("upstream transport factory failed");
        }
    }

    task<std::unique_ptr<connection>> dial_http1(
        [[maybe_unused]] worker_state& worker,
        std::size_t index,
        const request& req,
        const upstream_route* route
    )
    {
        auto transport = std::make_unique<connection>();
        const auto& dest = upstreams[index];
        http1::limits bounds;
        bounds.max_body_bytes = options.max_response_bytes;
        if (route)
        {
            auto stream = co_await routed_dial(route->connect, target_for(req, index, upstream_protocol::http1));
            transport->routed = std::make_unique<http1::basic_connection<any_stream>>(std::move(stream), bounds);
            transport->scope = scope_of(route);
            co_return transport;
        }
        auto stream = co_await pace::http::http_url::connect_url(this_context(), dest);
        stream.set_no_delay();
        if (options.upstream_proxy_protocol)
        {
            co_await send_proxy_header(stream, req);
        }

#ifdef PACE_HAS_TLS
        if (dest.secure)
        {
            tls::stream secure(std::move(stream), trust(worker, false), tls::role::client);
            co_await secure.handshake(dest.host);
            transport->secure = std::make_unique<http1::secure_connection>(std::move(secure), bounds);
        }
        else
        {
            transport->plain = std::make_unique<http1::connection>(std::move(stream), bounds);
        }
#else
        transport->plain = std::make_unique<http1::connection>(std::move(stream), bounds);
#endif
        co_return transport;
    }

    task<void> exchange(
        response& result,
        worker_state& worker,
        std::size_t index,
        request& req,
        const response_head_handler& informational,
        const http::proxy_request_fields* parsed,
        deadline expires,
        header_edits* edits,
        http::request_stream* streaming = nullptr,
        const upstream_route* route = nullptr,
        http1::gateway_body* source = nullptr
    )
    {
        auto& state = worker.upstreams[index];
        std::unique_ptr<connection> transport;
        auto now = clock_type::now();
        if (route && !route->connect)
        {
            throw protocol_error("missing upstream transport factory");
        }
        // Apply the same decision on every attempt. A close request must neither borrow an idle
        // transport nor leave one behind, even if the origin replies with Connection: keep-alive.
        const auto policy = connection_policy(route);
        req.keep_alive = policy == http1_connection_policy::automatic || policy == http1_connection_policy::omit;
        const bool poolable = req.keep_alive && !options.upstream_proxy_protocol && reusable_route(route);
        while (poolable && !state.idle.empty())
        {
            auto slot = std::find_if(
                state.idle.rbegin(),
                state.idle.rend(),
                [&](const auto& entry) { return entry->scope == scope_of(route); }
            );
            if (slot == state.idle.rend())
            {
                break;
            }
            transport = std::move(*slot);
            state.idle.erase(std::prev(slot.base()));
            transport->set_idle(false);
            bool reusable = now - transport->used < options.idle_timeout && transport->open();
            if (reusable && transport->plain)
            {
                auto& socket = transport->plain->transport();
#ifdef __linux__
                if (state.active > 1 && worker.probes.available() && socket.context().backend() == io_backend::epoll)
                {
                    // Let other ready exchanges join this check. Never wait for a
                    // minimum batch or leave these sockets available in the pool.
                    tcp::idle_probe::checkout probe(worker.probes, socket);
                    co_await socket.context().yield();
                    now = clock_type::now();
                    reusable = now - transport->used < options.idle_timeout && !probe.has_input();
                }
                else
#endif
                {
                    reusable = !tcp::idle_probe::has_input(socket);
                }
            }
            if (reusable)
            {
                break;
            }
            transport.reset();
        }
        // The origin may close an idle connection between the probe above and the request reaching it, and the
        // probe cannot see a TLS close at all. A pooled connection that fails before any response byte is replaced
        // by a fresh one, once.
        for (bool pooled = transport != nullptr;; pooled = false)
        {
            if (!transport)
            {
                try
                {
                    transport = co_await with_deadline(expires, dial_http1(worker, index, req, route));
                    if (req.observation && req.observation->pool)
                    {
                        transport->pool = req.observation->pool;
                        transport->pool->created.fetch_add(1, std::memory_order_relaxed);
                        transport->pool->open.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                catch (const std::system_error& error)
                {
                    dial_failed(state, error, expires);
                    throw;
                }
            }
            bool started = false;
            if (req.observation)
            {
                req.observation->outcome.reused = pooled;
            }
            if (edits)
            {
                edits->send(req);
            }
            auto sending = transport->send(
                req,
                result,
                started,
                informational,
                parsed ? &parsed->head : nullptr,
                streaming,
                {.body = transport->plain ? source : nullptr,
                 .omit_keep_alive = policy == http1_connection_policy::omit}
            );
            try
            {
                if (parsed && transport->plain)
                {
                    if (options.relay_threshold && req.method == "GET" && parsed->head.relay)
                    {
                        parsed->head.relay_threshold = options.relay_threshold;
                        parsed->head.relay_window = options.relay_window;
                        parsed->head.idle = options.stream_idle_timeout;
                        parsed->head.lifetime = options.stream_timeout;
                    }
                    parsed->head.compact_read = transport->compact_read;
                    co_await parsed->io.run(transport->plain->transport(), std::move(sending), expires);
                    transport->compact_read = parsed->head.compact_read;
                }
                else
                {
                    if (parsed)
                    {
                        sending = with_deadline(expires, std::move(sending));
                    }
                    co_await std::move(sending);
                }
                break;
            }
            catch (const std::system_error& error)
            {
                if (!pooled || started || (streaming && streaming->upload) || error.code() == std::errc::timed_out
                    || error.code() == std::errc::operation_canceled || expires.expired())
                {
                    throw;
                }
                // The origin may have processed a request that is not safe to repeat.
                if (!replayable(req.method))
                {
                    throw stale_connection{};
                }
            }
            catch (const std::invalid_argument&)
            {
                // Before any response byte this is the request failing to encode, which the caller reports as the
                // client's error. Afterwards the response could not be handled.
                if (!started)
                {
                    throw;
                }
                throw protocol_error("invalid upstream response");
            }
            transport.reset();
        }
        state.timeouts = 0;
        if (poolable && transport->open() && options.max_idle_connections)
        {
            if (state.idle.size() >= options.max_idle_connections)
            {
                if (!route)
                {
                    co_return;
                }
                state.idle.erase(state.idle.begin());
            }
            transport->used = clock_type::now();
            state.idle.push_back(std::move(transport));
            state.idle.back()->set_idle(true);
        }
    }

    static response validate_upgrade(response result, const upgrade_request& change)
    {
        if (result.status != 101)
        {
            if (change.extended && result.status < 300)
            {
                return text("Upstream refused to switch protocols\n", 502);
            }
            return result;
        }
        auto protocols = upgrade_protocols(result.headers);
        const auto offered = tokens(change.protocols);
        const auto selected = tokens(protocols);
        if (!has_connection_upgrade(result.headers) || selected.empty()
            || !std::ranges::all_of(
                selected,
                [&](const auto& token) { return !token.empty() && std::ranges::find(offered, token) != offered.end(); }
            ))
        {
            throw protocol_error("unexpected upstream Upgrade");
        }
        std::string accept;
        if (std::ranges::find(selected, "websocket") != selected.end())
        {
            accept = websocket::accept_key(change.key);
            if (change.key.empty() || result.header("Sec-WebSocket-Accept") != accept)
            {
                throw protocol_error("invalid upstream WebSocket challenge");
            }
        }
        if (change.extended && selected != offered)
        {
            throw protocol_error("upstream selected the wrong tunnel protocol");
        }
        strip_response_headers(result);
        result.headers.erase_if([](const auto& field) { return iequals(field.name, "Sec-WebSocket-Accept"); });
        if (change.extended)
        {
            result.status = 200;
        }
        else
        {
            result.headers.push_back({"Upgrade", std::move(protocols)});
            if (!accept.empty())
            {
                result.headers.push_back({"Sec-WebSocket-Accept", std::move(accept)});
            }
        }
        return result;
    }

    using upstream_transport = std::variant<
        http::tunnel,
        tcp::stream
#ifdef PACE_HAS_TLS
        ,
        tls::stream
#endif
        >;

    struct upgrade_result
    {
        response reply;
        std::string pending;
        std::optional<upstream_transport> transport;
    };

    template <class Stream>
    static task<upgrade_result> request_switch(
        Stream transport,
        const request& req,
        const upgrade_request& change,
        http1::limits bounds,
        const response_head_handler& informational
    )
    {
        std::string pending;
        auto reply = co_await http1::request_upgrade(transport, req, pending, bounds, informational);
        const bool accepted = reply.status == 101;
        auto validated = validate_upgrade(std::move(reply), change);
        if (!accepted)
        {
            co_return upgrade_result{std::move(validated), {}, std::nullopt};
        }
        co_return upgrade_result{std::move(validated), std::move(pending), std::move(transport)};
    }

    template <class Stream>
    static task<void> relay_upgrade(
        Stream& transport,
        std::string& pending,
        tunnel& downstream,
        std::optional<std::chrono::milliseconds> idle_timeout
    )
    {
        http1::raw_connection raw(transport, pending);
        // Small interactive messages need neither a pipe nor a full-size
        // copy buffer. Each direction can switch to splice on bulk traffic.
        constexpr relay_buffer_options sizing{2048 - 16, 16384};
        (void)co_await pace::relay(
            downstream,
            raw,
            {.idle_timeout = idle_timeout,
             .splice = true,
             .a_to_b = sizing,
             .b_to_a = sizing,
             .splice_after_growth = true}
        );
    }

    // Only an upgrade needs to keep both tunnel transports and the relay alive.
    task<response> finish_upgrade(
        task<upgrade_result> opening,
        deadline expires,
        body_writer& writer,
        bool& committed,
        reservation& active,
        const upstream_route* route,
        header_edits* edits
    )
    {
        auto upstream = co_await with_deadline(expires, std::move(opening));
        active.state.timeouts = 0;
        if (!upstream.transport)
        {
            co_return std::move(upstream.reply);
        }
        apply_headers(route, upstream.reply, edits);
        committed = true;
        auto downstream = co_await writer.accept_tunnel(std::move(upstream.reply));
        active.establish(true);
        auto relay = std::visit(
            [&](auto& transport)
            { return relay_upgrade(transport, upstream.pending, downstream, options.tunnel_idle_timeout); },
            upstream.transport.value()
        );
        if (options.tunnel_timeout)
        {
            co_await with_deadline(deadline::after(*options.tunnel_timeout), std::move(relay));
        }
        else
        {
            co_await std::move(relay);
        }
        co_return response{};
    }

    task<upgrade_result> exchange_upgrade(
        worker_state& worker,
        std::size_t index,
        const request& req,
        const upgrade_request& change,
        const response_head_handler& informational,
        deadline expires,
        const upstream_route* route
    )
    {
        const auto& dest = upstreams[index];
        http1::limits bounds;
        bounds.max_body_bytes = response_limit(route);
        if (route)
        {
            auto stream = co_await routed_dial(route->connect, target_for(req, index, upstream_protocol::http1));
            if (!stream.supports_concurrent_io())
            {
                throw protocol_error("Upgrade requires a full-duplex upstream");
            }
            http1::basic_connection<any_stream> client(std::move(stream), bounds);
            auto result = co_await client.request_upgrade(req, informational);
            auto head = validate_upgrade(std::move(result.response), change);
            if (result.tunnel)
            {
                co_return upgrade_result{std::move(head), {}, std::move(*result.tunnel)};
            }
            co_return upgrade_result{std::move(head), {}, std::nullopt};
        }
        std::optional<tcp::stream> connected;
        try
        {
            connected.emplace(co_await http_url::connect_url(this_context(), dest));
        }
        catch (const std::system_error& error)
        {
            dial_failed(worker.upstreams[index], error, expires);
            throw;
        }
        auto stream = std::move(*connected);
        stream.set_no_delay();
        if (options.upstream_proxy_protocol)
        {
            co_await send_proxy_header(stream, req);
        }

#ifdef PACE_HAS_TLS
        if (dest.secure)
        {
            tls::stream secure(std::move(stream), trust(worker, false), tls::role::client);
            co_await secure.handshake(dest.host);
            co_return co_await request_switch(std::move(secure), req, change, bounds, informational);
        }
#else
        (void)worker;
        if (dest.secure)
        {
            throw protocol_error("HTTP/1.1 fallback requires the TLS module");
        }
#endif
        co_return co_await request_switch(std::move(stream), req, change, bounds, informational);
    }

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
    task<std::shared_ptr<upstream_session>> dial(
        worker_state& worker,
        std::size_t index,
        const request& req,
        const upstream_route* route
    )
    {
#if !defined(PACE_HAS_HTTP3) && !defined(PACE_HAS_TLS)
        (void)worker; // Only TLS and HTTP/3 upstreams keep per-worker state.
#endif
        const auto& dest = upstreams[index];
        const auto authority = std::string(upstream_authority(req, index));
        auto& io = this_context();
        std::shared_ptr<upstream_session> session;
        if (route)
        {
#ifdef PACE_HAS_HTTP3
            if (dest.protocol == upstream_protocol::http3)
            {
                auto stream = co_await routed_dial(route->connect_quic, target_for(req, index, dest.protocol));
                http3::limits bounds;
                bounds.max_body_bytes = options.max_response_bytes;
                session = std::make_shared<upstream_session>(
                    http3::connection(std::move(stream), authority, bounds),
                    authority
                );
            }
#endif
#ifdef PACE_HAS_HTTP2
            if (dest.protocol == upstream_protocol::http2)
            {
                auto stream = co_await routed_dial(route->connect, target_for(req, index, dest.protocol));
                if (!stream.supports_concurrent_io())
                {
                    throw protocol_error("HTTP/2 requires a full-duplex upstream");
                }
                http2::limits bounds;
                bounds.max_body_bytes = options.max_response_bytes;
                const auto scheme = dest.secure ? http::scheme::https : http::scheme::http;
                session = std::make_shared<upstream_session>(
                    http2::connection(tunnel::own(std::move(stream)), authority, scheme, bounds),
                    authority
                );
            }
#endif
            if (!session)
            {
                throw protocol_error("missing routed upstream");
            }
            co_await session->wait_for_settings();
            co_return session;
        }
#ifdef PACE_HAS_HTTP3
        if (dest.protocol == upstream_protocol::http3)
        {
            if (!worker.tls_http3)
            {
                worker.tls_http3.emplace(upstream_tls("h3"));
            }
            auto stream = co_await http3::connect_url(io, *worker.tls_http3, dest, worker.quic_transport);
            http3::limits bounds;
            bounds.max_body_bytes = options.max_response_bytes;
            session =
                std::make_shared<upstream_session>(http3::connection(std::move(stream), authority, bounds), authority);
        }
#endif
#ifdef PACE_HAS_HTTP2
        if (dest.protocol == upstream_protocol::http2)
        {
            auto stream = co_await http_url::connect_url(io, dest);
            stream.set_no_delay();
            if (options.upstream_proxy_protocol)
            {
                co_await send_proxy_header(stream, req);
            }
            http2::limits bounds;
            bounds.max_body_bytes = options.max_response_bytes;
#ifdef PACE_HAS_TLS
            if (dest.secure)
            {
                tls::stream secure(std::move(stream), trust(worker, true), tls::role::client);
                co_await secure.handshake(dest.host);
                if (secure.selected_protocol() != "h2")
                {
                    throw protocol_error("upstream did not negotiate h2");
                }
                session = std::make_shared<upstream_session>(
                    http2::connection(std::move(secure), authority, bounds),
                    authority
                );
            }
            else
#endif
            {
                session = std::make_shared<upstream_session>(
                    http2::connection(std::move(stream), authority, bounds),
                    authority
                );
            }
        }
#else
        (void)req;
#endif
        if (!session)
        {
            throw std::logic_error("missing multiplexed upstream");
        }
        co_await session->wait_for_settings();
        co_return session;
    }

    task<std::shared_ptr<upstream_session>> acquire(
        worker_state& worker,
        std::size_t index,
        const request& req,
        bool wait_for_credit,
        deadline expires,
        const upstream_route* route
    )
    {
        if (route)
        {
#ifdef PACE_HAS_HTTP3
            if (upstreams[index].protocol == upstream_protocol::http3 ? !route->connect_quic : !route->connect)
#else
            if (!route->connect)
#endif
            {
                throw protocol_error("missing upstream transport factory");
            }
        }
        if (options.upstream_proxy_protocol || !reusable_route(route))
        {
            return with_deadline(expires, dial(worker, index, req, route));
        }
        auto connect = [this, &worker, index, &req, route] { return dial(worker, index, req, route); };
        return worker.upstreams[index].multiplex.acquire(
            options,
            session_key{upstream_authority(req, index), scope_of(route)},
            std::move(connect),
            wait_for_credit,
            expires
        );
    }

    struct stream_slot
    {
        std::shared_ptr<upstream_session> session;
        upstream_pool& pool;
        const reverse_proxy_options& options;

        explicit stream_slot(
            const std::shared_ptr<upstream_session>& session,
            upstream_pool& pool,
            const reverse_proxy_options& options
        )
            : session(session)
            , pool(pool)
            , options(options)
        {
            ++session->active;
        }

        ~stream_slot()
        {
            --session->active;
            session->last_used = clock_type::now();
            pool.prune(options);
            pool.notify();
        }

        stream_slot(const stream_slot&) = delete;
        stream_slot& operator=(const stream_slot&) = delete;
    };

#endif

    struct stream_budget
    {
        const reverse_proxy_options& options;
        cancellation_source stop;
        io_context::timer_handle setup, idle, lifetime;
        deadline idle_until;

        stream_budget(const reverse_proxy_options& settings, deadline expires, const cancellation_token& parent)
            : options(settings)
            , stop(parent.expires())
        {
            stop.link(parent);
            setup = arm(expires);
        }

        io_context::timer_handle arm(deadline expires)
        {
            if (expires.time() == deadline::clock::time_point::max())
            {
                return {};
            }
            return this_context().call_at(expires.time(), [this] { stop.request_timeout(); });
        }

        // A transfer can make progress thousands of times before its first idle
        // check. Keep the timer in place and update only the absolute deadline.
        void progress() noexcept
        {
            if (options.stream_idle_timeout && idle_until.time() != clock_type::time_point::max())
            {
                idle_until = deadline::after(*options.stream_idle_timeout);
            }
        }

        void arm_idle(io_context& io)
        {
            if (idle_until.time() == clock_type::time_point::max())
            {
                return;
            }
            idle = io.call_at(
                idle_until.time(),
                [this, &io]
                {
                    if (idle_until.expired())
                    {
                        stop.request_timeout();
                        return;
                    }
                    try
                    {
                        arm_idle(io);
                    }
                    catch (...)
                    {
                        // A stopped context or failed registration must not leave
                        // an unbounded transfer or terminate the reactor.
                        stop.request_cancellation();
                    }
                }
            );
        }

        void response_started()
        {
            setup.cancel();
            if (options.stream_timeout)
            {
                lifetime = arm(deadline::after(*options.stream_timeout));
            }
            if (options.stream_idle_timeout)
            {
                idle_until = deadline::after(*options.stream_idle_timeout);
                arm_idle(this_context());
            }
        }
    };

    struct request_limit_exceeded
    {
    };

    // Only a scoped streaming miss owns a fill. Reserve against a separate in-flight budget before
    // copying the head. A failed exchange drops the tentative copy, even after the last body chunk.
    struct cache_fill
    {
        implementation& owner;
        const std::string& key;
        std::optional<response> snapshot;
        std::size_t charge = 0, limit = 0;
        std::chrono::seconds ttl{}, age{};
        clock_type::time_point started{};

        cache_fill(implementation& service, const std::string& frozen_key)
            : owner(service)
            , key(frozen_key)
        {
        }

        cache_fill(const cache_fill&) = delete;
        cache_fill& operator=(const cache_fill&) = delete;

        ~cache_fill()
        {
            discard();
        }

        void discard()
        {
            snapshot.reset();
            if (charge)
            {
                owner.filling_bytes.fetch_sub(charge, std::memory_order_relaxed);
                charge = 0;
            }
        }

        void begin(const response& head, std::optional<std::uint64_t> length)
        {
            const auto& bounds = owner.options.cache;
            if (!head.body_view().empty() || !routed_cache_response(head))
            {
                return;
            }
            ttl = cache_ttl(head, bounds.ttl, age);
            const auto overhead = cache_cost(key, head);
            if (ttl.count() <= 0 || overhead >= bounds.max_bytes)
            {
                return;
            }
            limit = std::min(bounds.max_object_bytes, bounds.max_bytes - overhead);
            if (length && *length > limit)
            {
                return;
            }
            limit = static_cast<std::size_t>(length.value_or(limit));
            const auto bytes = overhead + limit;
            auto used = owner.filling_bytes.load(std::memory_order_relaxed);
            do
            {
                if (bytes > bounds.max_bytes - used)
                {
                    return;
                }
            } while (!owner.filling_bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
            charge = bytes;
            started = clock_type::now();
            snapshot = head;
            strip_response_headers(*snapshot);
            finish_response(*snapshot);
        }

        void append(std::string_view chunk)
        {
            if (snapshot)
            {
                if (chunk.size() > limit - snapshot->body.size())
                {
                    discard();
                    return;
                }
                snapshot->body.append(chunk);
            }
        }

        void publish()
        {
            if (!snapshot)
            {
                return;
            }
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(clock_type::now() - started);
            if (elapsed < ttl)
            {
                set_cache_age(*snapshot, age + elapsed);
                owner.cache.put(key, std::move(*snapshot), ttl - elapsed);
            }
        }
    };

    struct stream_response
    {
        body_reader* input = nullptr;
        body_writer& output;
        bool& committed;
        bool http1 = false, head = false;
        std::size_t remaining = 0;
        stream_budget& budget;
        const upstream_route* route = nullptr;
        cache_fill* fill = nullptr;
        header_edits* edits = nullptr;
        std::size_t uploaded = 0;
        bool consumed = false, upload_complete = false;

        task<std::string> upload()
        {
            auto chunk = co_await input->read();
            upload_complete = chunk.empty();
            if (!upload_complete)
            {
                if (route && route->max_request_bytes && chunk.size() > *route->max_request_bytes - uploaded)
                {
                    throw request_limit_exceeded{};
                }
                uploaded += chunk.size();
                consumed = true;
                budget.progress();
            }
            co_return chunk;
        }

        header_map trailers() const
        {
            auto fields = input->trailers();
            sanitize_trailers(fields);
            return fields;
        }

        task<void> receive(response metadata, body_reader& body, http1::gateway_body* source = nullptr)
        {
            const auto declared = content_length(metadata.header("Content-Length"));
            std::optional<std::size_t> length;
            if (head || metadata.status == 204 || metadata.status == 205 || metadata.status == 304)
            {
                if (metadata.status == 304 || (head && metadata.status != 204 && metadata.status != 205))
                {
                    metadata.representation_length = declared;
                }
                length = 0;
            }
            else if (declared && *declared > remaining)
            {
                throw stream_failure("upstream response body exceeds the gateway limit");
            }
            else if (!http1 && declared)
            {
                // HTTP/1.1 streams use chunked framing so trailers can follow the body.
                length = static_cast<std::size_t>(*declared);
            }
            if (fill)
            {
                fill->begin(metadata, declared);
            }
            filter_response(metadata, edits);
            metadata.close = false;
            metadata.chunked = false;
            apply_headers(route, metadata, edits);
            budget.response_started();
            committed = true;
            co_await output.start(std::move(metadata), length);
            const bool direct = source && source->stream;
            for (;;)
            {
                std::string chunk;
                std::string_view bytes;
                if (direct)
                {
                    if (!source->remaining)
                    {
                        break;
                    }
                    bytes = co_await source->read();
                }
                else
                {
                    chunk = co_await body.read();
                    if (chunk.empty())
                    {
                        break;
                    }
                    bytes = chunk;
                }
                if (bytes.size() > remaining)
                {
                    throw stream_failure("upstream response body exceeds the gateway limit");
                }
                remaining -= bytes.size();
                if (fill)
                {
                    fill->append(bytes);
                }
                else if (direct && !source->remaining)
                {
                    if (auto final = stream_exchange::finish_borrowed_response(output, bytes))
                    {
                        co_await std::move(*final);
                        budget.progress();
                        co_return;
                    }
                }
                else if (
                    !direct && source && source->window && length == bytes.size()
                    && stream_exchange::finish_small_response(output, chunk)
                )
                {
                    // A fixed-length HTTP/1 body has no more reads or trailers.
                    budget.progress();
                    co_return;
                }
                co_await output.write(bytes);
                budget.progress();
            }
            auto fields = body.trailers();
            if (fill && (!fields.empty() || (declared && fill->snapshot && fill->snapshot->body.size() != *declared)))
            {
                fill->discard();
            }
            sanitize_trailers(fields);
            co_await output.finish(std::move(fields));
        }
    };

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
    static response acquisition_failed(deadline expires)
    {
        if (expires.expired())
        {
            return text("Upstream timeout\n", 504);
        }
        return text("No available upstream stream\n", 503);
    }

    task<response> exchange_multiplex(
        worker_state& worker,
        std::size_t index,
        request& req,
        stream_response* duplex,
        std::optional<std::size_t> length,
        std::shared_ptr<upstream_session> session,
        const response_head_handler& informational,
        deadline expires,
        const upstream_route* route,
        header_edits* edits
    )
    {
        auto& pool = worker.upstreams[index].multiplex;
        for (bool retried = false;; retried = true)
        {
            if (!session)
            {
                session = co_await acquire(worker, index, req, true, expires, route);
                if (!session)
                {
                    co_return acquisition_failed(expires);
                }
            }
            const stream_slot slot(session, pool, options);
            if (edits)
            {
                edits->send(req);
            }
            try
            {
                if (!duplex)
                {
                    co_return co_await session->send(req, informational);
                }
                co_return co_await session->send(
                    req,
                    [duplex] { return duplex->upload(); },
                    [duplex](const response& head, body_reader& body) { return duplex->receive(head, body); },
                    [duplex] { return duplex->trailers(); },
                    length,
                    informational
                );
            }
            catch (const request_refused&)
            {
                if (session->reusable() || retried || (duplex && (duplex->consumed || duplex->committed)))
                {
                    throw;
                }
            }
            session.reset();
        }
    }

    task<std::optional<response>> exchange_extended(
        worker_state& worker,
        std::size_t index,
        request& req,
        body_writer& writer,
        bool& committed,
        reservation& active,
        deadline expires,
        const cancellation_token& parent,
        std::shared_ptr<upstream_session> session,
        const upstream_route* route,
        header_edits* edits
    )
    {
        auto& pool = worker.upstreams[index].multiplex;
        for (bool retried = false;; retried = true)
        {
            if (!session)
            {
                session = co_await acquire(worker, index, req, true, expires, route);
                if (!session)
                {
                    co_return acquisition_failed(expires);
                }
            }
            const stream_slot slot(session, pool, options);
            if (!session->extended_connect())
            {
                // A replacement session may require fallback to an HTTP/1 Upgrade.
                if (edits && edits->filtered)
                {
                    req.headers = std::move(*edits->filtered);
                    edits->filtered.reset();
                }
                co_return std::nullopt;
            }
            if (edits)
            {
                edits->send(req);
            }
            std::pair<response, std::optional<tunnel>> opened;
            try
            {
                stream_budget budget(options, expires, parent);
                stream_response duplex{
                    nullptr,
                    writer,
                    committed,
                    false,
                    false,
                    response_limit(route),
                    budget,
                    route,
                    nullptr,
                    edits
                };
                auto opening = session->open_tunnel(
                    req,
                    [&duplex](const response& head, body_reader& body) { return duplex.receive(head, body); },
                    informational_handler(&writer)
                );
                opened = co_await task_access::bind(std::move(opening), budget.stop.token());
            }
            catch (const request_refused&)
            {
                if (session->reusable() || retried)
                {
                    throw;
                }
                session.reset();
                continue;
            }
            auto& [head, upstream] = opened;
            filter_response(head, edits);
            head.headers.erase_if(
                [](const auto& field)
                { return iequals(field.name, "Sec-WebSocket-Accept") || iequals(field.name, "Sec-WebSocket-Key"); }
            );
            if (upstream)
            {
                apply_headers(route, head, edits);
                committed = true;
                auto downstream = co_await writer.accept_tunnel(std::move(head));
                active.establish(false);
                const auto tunnel_expires =
                    options.tunnel_timeout ? deadline::after(*options.tunnel_timeout) : deadline{};
                auto relay = pace::relay(downstream, *upstream, {.idle_timeout = options.tunnel_idle_timeout});
                (void)co_await with_deadline(tunnel_expires, std::move(relay));
                co_return response{};
            }
            co_return std::move(head);
        }
    }
#endif

    std::size_t select(
        worker_state& worker,
        [[maybe_unused]] const request& req,
        bool upgrade,
        [[maybe_unused]] bool extended,
        [[maybe_unused]] bool allow_wait,
        const std::vector<bool>& tried,
        bool cooling = false,
        [[maybe_unused]] const upstream_route* route = nullptr
    ) const
    {
        const auto now = clock_type::now();
        auto chosen = upstreams.size();
        for (std::size_t i = 0; i < upstreams.size(); ++i)
        {
            const auto n = (worker.cursor + i) % upstreams.size();
            auto& state = worker.upstreams[n];
            // An HTTP/1 tunnel keeps its upstream connection, so it keeps counting against max_connections.
            if ((!tried.empty() && tried[n]) || (!cooling && state.failed_until > now)
                || state.active + state.connected >= options.max_connections
                || (upgrade && state.tunnels >= options.max_tunnels))
            {
                continue;
            }
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
            if (!options.upstream_proxy_protocol && reusable_route(route)
                && upstreams[n].protocol != upstream_protocol::http1 && (!upgrade || extended))
            {
                state.multiplex.prune(options);
                const session_key key{upstream_authority(req, n), scope_of(route)};
                if (!state.multiplex.available(options, key)
                    && (!allow_wait || !state.multiplex.can_wait_for_credit(key)))
                {
                    continue;
                }
            }
#endif
            if (chosen == upstreams.size()
                || state.active + state.established
                       < worker.upstreams[chosen].active + worker.upstreams[chosen].established)
            {
                chosen = n;
            }
            if (options.balance == load_balance::round_robin)
            {
                break;
            }
        }
        return chosen;
    }

    // Whether every upstream is in its cooldown. Only then is a cooling upstream tried: the last upstream is never
    // ejected, but a healthy one that is merely busy is not bypassed for one known to be failing.
    bool all_cooling(const worker_state& worker) const
    {
        const auto now = clock_type::now();
        return std::ranges::all_of(worker.upstreams, [&](const auto& state) { return state.failed_until > now; });
    }

    static response transport_failure(const std::system_error& error)
    {
        return text(
            error.code() == std::errc::timed_out ? "Upstream timeout\n" : "Upstream unavailable\n",
            error.code() == std::errc::timed_out ? 504 : 502
        );
    }

    static worker_state& local_worker(const std::shared_ptr<implementation>& self)
    {
        auto& io = this_context();
        auto* worker = static_cast<worker_state*>(io.find_local_state(self.get()));
        if (!worker)
        {
            worker = static_cast<worker_state*>(
                io.local_state(self, [&] { return std::make_shared<worker_state>(self->upstreams.size()); }).get()
            );
        }
        return *worker;
    }

    void rewrite_target(request& req, const upstream_destination& destination) const
    {
        if (options.strip_prefix && prefix != "/")
        {
            req.target.erase(0, prefix.size());
        }
        if (req.target.empty() || req.target.front() == '?')
        {
            req.target.insert(req.target.begin(), '/');
        }
        if (!destination.target.empty())
        {
            req.target.insert(0, destination.target);
        }
    }

    // With preserve_host, rewrites the client's Host to one spelling per authority, so that spellings of one name do
    // not open upstream sessions of their own: lower case, without a trailing dot or the downstream scheme's default
    // port, an IPv6 address in canonical form.
    void normalize_host(request& req) const
    {
        if (!options.preserve_host)
        {
            return;
        }
        for (auto& field : req.headers)
        {
            if (!iequals(field.name, "Host"))
            {
                continue;
            }
            try
            {
                const auto parsed = http::parse_authority(field.value);
                const auto* connection = req.connection.get();
                const bool secure = (connection && connection->secure) || req.version == "HTTP/3";
                const std::uint16_t default_port = connection && connection->authority_default_port
                                                       ? connection->authority_default_port
                                                       : static_cast<std::uint16_t>(secure ? 443 : 80);
                auto host = parsed.name.find(':') != std::string::npos ? "[" + parsed.name + "]" : parsed.name;
                if (parsed.port && *parsed.port != default_port)
                {
                    host.append(":").append(std::to_string(*parsed.port));
                }
                field.value = std::move(host);
            }
            catch (const std::invalid_argument&) // NOLINT(bugprone-empty-catch): servers validate Host; keep it as sent
            {
            }
            return;
        }
    }

    // Select the same authority for dialing callbacks and multiplexed sessions, both before and after rewriting Host.
    std::string_view upstream_authority(const request& req, std::size_t index) const
    {
        if (options.upstream_authority)
        {
            return *options.upstream_authority;
        }
        if (options.preserve_host)
        {
            if (const auto host = req.header("Host"); !host.empty())
            {
                return host;
            }
        }
        return upstreams[index].authority;
    }

    // Removes the fields that must not travel upstream, then adds the client identity options.forwarded selects and,
    // with preserve_host, the client's Host. Fields of the kinds the proxy adds survive the removal only from a
    // trusted peer, whose values the proxy extends.
    void prepare_request_fields(request& req, const http::proxy_request_fields* parsed = nullptr) const
    {
        const bool early =
            req.early_data
            || std::any_of(
                req.headers.begin(),
                req.headers.end(),
                [](const header_field& field) { return iequals(field.name, "Early-Data") && field.value == "1"; }
            );
        const auto mode = options.forwarded;
        const bool forwarded = mode == forwarded_headers::forwarded || mode == forwarded_headers::both;
        const bool x_forwarded = mode == forwarded_headers::x_forwarded || mode == forwarded_headers::both;
        std::string host;
        if (options.preserve_host || forwarded || x_forwarded)
        {
            host = req.header("Host");
        }
        const auto* connection = req.connection.get();
        const auto& peer = connection ? connection->peer : std::optional<tcp::endpoint>{};
        unsigned keep = 0;
        if (trusted_peers && peer && trusted_peers->trusts(*peer))
        {
            keep = (forwarded ? keep_forwarded : 0U) | (x_forwarded ? keep_x_forwarded : 0U);
        }
        strip_headers(req.headers, true, nullptr, parsed, keep);
        sanitize_trailers(req.trailers);
        if (early)
        {
            req.headers.erase_if([](const header_field& f) { return iequals(f.name, "Early-Data"); });
            req.headers.push_back({"Early-Data", "1"});
        }
        if (forwarded || x_forwarded)
        {
            const bool secure = (connection && connection->secure) || req.version == "HTTP/3";
            add_client_identity(req, forwarded, x_forwarded, peer, secure ? "https" : "http", host);
        }
        if (options.upstream_authority)
        {
            req.headers.push_back({"Host", *options.upstream_authority});
        }
        else if (options.preserve_host && !host.empty())
        {
            req.headers.push_back({"Host", std::move(host)});
        }
    }

    // A Forwarded parameter value: a token as is, anything else as a quoted string (RFC 7239 section 4).
    static void append_forwarded_value(std::string& out, std::string_view value)
    {
        const bool plain =
            !value.empty()
            && std::ranges::all_of(
                value,
                [](unsigned char c)
                {
                    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                           || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
                }
            );
        if (plain)
        {
            out += value;
            return;
        }
        out += '"';
        for (const char c : value)
        {
            if (c == '"' || c == '\\')
            {
                out += '\\';
            }
            out += c;
        }
        out += '"';
    }

    // Appends this hop to the forwarding fields a trusted peer sent, which strip_headers kept, or adds them anew.
    static void add_client_identity(
        request& req,
        bool forwarded,
        bool x_forwarded,
        const std::optional<tcp::endpoint>& peer,
        std::string_view proto,
        std::string_view host
    )
    {
        std::string inbound_forwarded;
        std::string inbound_for;
        std::string inbound_proto;
        std::string inbound_host;
        const auto join = [](std::string& list, std::string_view value)
        {
            if (!list.empty())
            {
                list += ", ";
            }
            list += value;
        };
        for (const auto& field : req.headers)
        {
            if (iequals(field.name, "forwarded"))
            {
                join(inbound_forwarded, field.value);
            }
            else if (iequals(field.name, "x-forwarded-for"))
            {
                join(inbound_for, field.value);
            }
            else if (iequals(field.name, "x-forwarded-proto"))
            {
                join(inbound_proto, field.value);
            }
            else if (iequals(field.name, "x-forwarded-host"))
            {
                join(inbound_host, field.value);
            }
        }
        req.headers.erase_if([](const header_field& field)
                             { return iequals(field.name, "forwarded") || x_forwarded_identity(field.name); });
        if (forwarded)
        {
            std::string element = "for=";
            if (!peer)
            {
                element += "unknown";
            }
            else if (const auto address = client_address(*peer); address.find(':') != std::string_view::npos)
            {
                append_forwarded_value(element, "[" + std::string(address) + "]");
            }
            else
            {
                element += address;
            }
            element.append(";proto=").append(proto);
            if (!host.empty())
            {
                element += ";host=";
                append_forwarded_value(element, host);
            }
            join(inbound_forwarded, element);
            req.headers.push_back({"Forwarded", std::move(inbound_forwarded)});
        }
        if (x_forwarded)
        {
            if (peer)
            {
                join(inbound_for, client_address(*peer));
            }
            if (!inbound_for.empty())
            {
                req.headers.push_back({"X-Forwarded-For", std::move(inbound_for)});
            }
            req.headers.push_back({"X-Forwarded-Proto", inbound_proto.empty() ? std::string(proto) : inbound_proto});
            if (!inbound_host.empty() || !host.empty())
            {
                req.headers.push_back({"X-Forwarded-Host", inbound_host.empty() ? std::string(host) : inbound_host});
            }
        }
    }

    static void set_http1_framing(request& req, const upstream_destination& destination)
    {
        if (req.header("Host").empty())
        {
            req.headers.push_back({"Host", destination.authority});
        }
        req.version = "HTTP/1.1";
        req.chunked = !req.trailers.empty();
    }

    static void finish_response(response& result)
    {
        result.close = false;
        sanitize_trailers(result.trailers);
        result.chunked = !result.trailers.empty();
        result.version = "HTTP/1.1";
    }

    // Only bodyless HTTP/1 requests on routes whose upstreams all use HTTP/1 reach this entry.
    // Avoid retaining the multiplexing, tunnel and cache exchange state across a pooled read.
    static task<void> forward_http1(
        const std::shared_ptr<implementation>& self,
        request& req,
        response& result,
        const http::proxy_request_fields& parsed,
        header_edits* edits
    )
    {
        const auto path = req.path();
        if (!matches(path, self->prefix))
        {
            result = text("Not Found\n", 404);
            co_return;
        }
        if (req.target.find('#') != std::string::npos)
        {
            result = text("Invalid target\n", 400);
            co_return;
        }
        if (ambiguous_path(path))
        {
            result = text("Invalid path\n", 400);
            co_return;
        }
        self->normalize_host(req);
        const auto parent = co_await this_task::cancellation();
        parent.throw_if_cancelled();
        auto& worker = local_worker(self);
        const auto expires = deadline::after(self->options.timeout);
        auto chosen = self->select(worker, req, false, false, false, {});
        if (chosen == self->upstreams.size() && self->all_cooling(worker))
        {
            chosen = self->select(worker, req, false, false, false, {}, true);
        }
        if (chosen == self->upstreams.size())
        {
            result = text("No available upstream\n", 503);
            co_return;
        }
        auto& state = worker.upstreams[chosen];
        reservation active(state, false);
        if (req.observation)
        {
            req.observation->selected(self->prefix, chosen);
        }
        worker.cursor = (chosen + 1) % worker.upstreams.size();
        const auto& destination = self->upstreams[chosen];
        self->rewrite_target(req, destination);
        self->prepare_request_fields(req, &parsed);
        set_http1_framing(req, destination);
        const operation_options info_budget{.cancellation = parent, .deadline = expires};

        struct interim_state
        {
            const http::proxy_request_fields* parsed;
            const operation_options& budget;

            task<void> send(const response& head) const
            {
                auto metadata = head;
                strip_response_headers(metadata);
                try
                {
                    co_await with_options(budget, parsed->inform(metadata));
                }
                catch (const std::invalid_argument&)
                {
                    invalid_informational();
                }
            }
        } interim{&parsed, info_budget};

        const response_head_handler informational = [&interim](const response& head) { return interim.send(head); };
        try
        {
            co_await self->exchange(result, worker, chosen, req, informational, &parsed, expires, edits);
            finish_response(result);
            parsed.head.accepted = true;
            co_return;
        }
        catch (const http1::response_header_error&)
        {
            if (edits)
            {
                throw;
            }
            // A local decorator failed before commitment. Do not penalize the origin.
            result = text("Invalid response headers\n", 500);
            co_return;
        }
        catch (const stale_connection&)
        {
            result = text("Upstream closed the connection\n", 502);
            co_return;
        }
        catch (const std::invalid_argument&)
        {
            // The request cannot be written as HTTP/1.1; nothing was sent.
            result = text("Invalid request\n", 400);
            co_return;
        }
        catch (const protocol_error& error)
        {
            self->failed(state, error);
            if (parsed.head.relaying)
            {
                throw;
            }
            result = text("Invalid upstream response\n", 502);
            co_return;
        }
        catch (const std::system_error& error)
        {
            parent.throw_if_cancelled();
            if (error.code() == std::errc::operation_canceled || parsed.head.writing_downstream)
            {
                throw;
            }
            self->failed(state, error);
            if (parsed.head.relaying)
            {
                throw;
            }
            result = transport_failure(error);
            co_return;
        }
    }

    // Keep the streaming callbacks and timers out of forward's coroutine frame. MSVC x64 can otherwise
    // fail to emit the tail calls for symmetric transfer (C4737).
    task<void> stream_http1(
        worker_state& worker,
        std::size_t chosen,
        request& req,
        body_reader& reader,
        body_writer& writer,
        bool& committed,
        deadline expires,
        bool upload,
        bool http1,
        std::optional<std::size_t> length,
        const upstream_route* route,
        cache_fill* fill,
        header_edits* edits
    )
    {
        const auto parent = co_await this_task::cancellation();
        stream_budget budget(options, expires, parent);
        stream_response duplex{
            &reader,
            writer,
            committed,
            http1,
            req.method == "HEAD",
            response_limit(route),
            budget,
            route,
            fill,
            edits
        };
        response result{.body = {}, .content_type = {}};
        http::request_stream streaming;
        if (upload)
        {
            streaming.upload = [&] { return duplex.upload(); };
            // Multiplexed requests may carry trailers even with a declared length.
            if (http1 && length)
            {
                streaming.content_length = length;
            }
            else
            {
                req.chunked = true;
                streaming.trailers = [&] { return duplex.trailers(); };
            }
        }
        http1::gateway_body source{stream_exchange::preferred_response_input(reader)};
        streaming.receive = [&](const response& metadata, body_reader& body)
        { return duplex.receive(metadata, body, &source); };
        streaming.informational = informational_handler(&writer);
        auto sending = exchange(
            result,
            worker,
            chosen,
            req,
            streaming.informational,
            nullptr,
            expires,
            edits,
            &streaming,
            route,
            &source
        );
        auto bound = task_access::bind(std::move(sending), budget.stop.token());
        co_await std::move(bound);
        if (upload && !duplex.upload_complete)
        {
            reader.abandon();
        }
    }

#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
    // As for stream_http1, keep the address-taken timers and duplex state in the
    // child frame. MSVC 14.52 x64 otherwise fails symmetric transfer in forward.
    task<response> stream_multiplex(
        worker_state& worker,
        std::size_t chosen,
        request& req,
        body_reader& reader,
        body_writer& writer,
        bool& committed,
        deadline expires,
        bool http1,
        bool head,
        std::optional<std::size_t> length,
        std::shared_ptr<upstream_session> initial,
        const response_head_handler& informational,
        const upstream_route* route,
        cache_fill* fill,
        header_edits* edits
    )
    {
        const auto parent = co_await this_task::cancellation();
        stream_budget budget(options, expires, parent);
        stream_response
            duplex{&reader, writer, committed, http1, head, response_limit(route), budget, route, fill, edits};
        auto sending = exchange_multiplex(
            worker,
            chosen,
            req,
            &duplex,
            length,
            std::move(initial),
            informational,
            expires,
            route,
            edits
        );
        auto bound = task_access::bind(std::move(sending), budget.stop.token());
        auto result = co_await std::move(bound);
        if (committed && !duplex.upload_complete)
        {
            reader.abandon();
        }
        co_return result;
    }
#endif

    // Check the current limit before copying a potentially large body from the immutable entry.
    std::optional<response> lookup_response(std::string_view key, const request& req, const upstream_route* route) const
    {
        auto cached = response_cache::implementation::find_copy(
            cache.impl_,
            key,
            [&](const response& value, std::chrono::seconds resident)
            {
                if (route && value.body.size() > response_limit(route))
                {
                    return text("Upstream response too large\n", 502);
                }
                // Age is normalized on insertion. Resident time uses a monotonic clock.
                const auto stored = value.header("Age");
                std::uint64_t initial = 0;
                if (!stored.empty())
                {
                    (void)std::from_chars(stored.data(), stored.data() + stored.size(), initial);
                }
                auto result = value;
                set_cache_age(result, resident + std::chrono::seconds(initial));
                if (req.observation)
                {
                    req.observation->outcome.cache_hit = true;
                }
                return result;
            }
        );
        if (!cached && req.observation)
        {
            req.observation->outcome.cache_miss = true;
        }
        return cached;
    }

    // Keep protocol negotiation, the WebSocket nonce and tunnel awaits out of
    // forward's frame so MSVC x64 can emit symmetric transfers (C4737).
    // A declined HTTP/1 upgrade still needs normal buffered response processing.
    task<bool> forward_upgrade(
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
        std::shared_ptr<upstream_session> initial,
        const cancellation_token& parent,
#endif
        worker_state& worker,
        std::size_t chosen,
        request& req,
        upgrade_request& change,
        const response_head_handler& informational,
        deadline expires,
        body_writer& writer,
        bool& committed,
        reservation& active,
        const upstream_route* route,
        response& result,
        header_edits* edits
    )
    {
        const auto protocols = tokens(change.protocols);
        const bool websocket = std::ranges::find(protocols, "websocket") != protocols.end();
        if (websocket && req.header("Sec-WebSocket-Version") != "13")
        {
            result = text("Invalid WebSocket version\n", 400);
            co_return true;
        }
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
        if (upstreams[chosen].protocol != upstream_protocol::http1 && change.extended)
        {
            req.headers.erase_if(
                [](const auto& field)
                { return iequals(field.name, "Sec-WebSocket-Key") || iequals(field.name, "Sec-WebSocket-Accept"); }
            );
            auto reply = co_await exchange_extended(
                worker,
                chosen,
                req,
                writer,
                committed,
                active,
                expires,
                parent,
                std::move(initial),
                route,
                edits
            );
            if (reply)
            {
                result = committed ? response{} : std::move(*reply);
                co_return true;
            }
        }
#endif
        if (change.extended)
        {
            req.method = "GET";
            req.connect_protocol.clear();
            if (websocket)
            {
                std::array<unsigned char, 16> nonce{};
                random_bytes(nonce);
                change.key = websocket::base64(nonce);
                req.headers.erase_if([](const auto& field) { return iequals(field.name, "Sec-WebSocket-Key"); });
                req.headers.push_back({"Sec-WebSocket-Key", change.key});
            }
        }
        else if (websocket)
        {
            change.key = req.header("Sec-WebSocket-Key");
            if (!websocket::valid_key(change.key))
            {
                result = text("Invalid WebSocket challenge\n", 400);
                co_return true;
            }
        }
        req.headers.push_back({"Upgrade", change.protocols});
        if (req.header("Host").empty())
        {
            req.headers.push_back({"Host", upstreams[chosen].authority});
        }
        req.version = "HTTP/1.1";
        req.chunked = false;
        req.trailers.clear();
        req.keep_alive = true;
        if (edits)
        {
            edits->send(req);
        }
        result = co_await finish_upgrade(
            exchange_upgrade(worker, chosen, req, change, informational, expires, route),
            expires,
            writer,
            committed,
            active,
            route,
            edits
        );
        co_return committed;
    }

    void finish_buffered(
        response& result,
        const std::string& key,
        const upstream_route* route,
        const cancellation_token& parent,
        header_edits* edits
    )
    {
        const bool store = !key.empty() && result.body.size() <= options.cache.max_object_bytes
                           && (!route || routed_cache_response(result));
        std::chrono::seconds age{};
        const auto ttl = store ? cache_ttl(result, options.cache.ttl, age) : std::chrono::seconds{};
        filter_response(result, edits);
        finish_response(result);
        if (ttl.count() > 0)
        {
            parent.throw_if_cancelled();
            set_cache_age(result, age);
            cache.put(key, result, ttl);
        }
    }

    static task<response> forward(
        const std::shared_ptr<implementation>& self,
        request& req,
        body_reader* reader,
        body_writer* writer,
        bool* committed,
        const upstream_route* route,
        deadline expires,
        header_edits* edits
    )
    {
        const auto path = req.path();
        if (!matches(path, self->prefix))
        {
            co_return text("Not Found\n", 404);
        }
        const bool permit_upgrade = allows_upgrade(self->connection_policy(route));
        if ((req.method == "CONNECT" && (!permit_upgrade || !writer || req.connect_protocol.empty()))
            || (permit_upgrade && !writer && !req.header("Upgrade").empty()))
        {
            co_return text("Upgrade/tunnel unsupported\n", 501);
        }
        if (req.target.find('#') != std::string::npos)
        {
            co_return text("Invalid target\n", 400);
        }
        if (ambiguous_path(path))
        {
            co_return text("Invalid path\n", 400);
        }
        self->normalize_host(req);
        const auto parent = co_await this_task::cancellation();
        parent.throw_if_cancelled();
        const bool offered_upgrade = (writer || !permit_upgrade) && wants_upgrade(req);
        const bool upgrade = permit_upgrade && offered_upgrade;
        std::string key;
        if (self->options.cache.max_bytes && !offered_upgrade && cache_request(req))
        {
            if (route)
            {
                key = routed_cache_key(req, *route, reader);
            }
            else if (!reader)
            {
                key = std::string(req.header("Host")) + "\n" + req.target;
            }
        }
        std::unique_ptr<cache_fill> fill;
        if (!key.empty())
        {
            if (auto cached = self->lookup_response(key, req, route))
            {
                co_return std::move(*cached);
            }
            if (reader)
            {
                fill = std::make_unique<cache_fill>(*self, key);
            }
        }
        auto* worker = &local_worker(self);

        std::size_t chosen = self->upstreams.size();
        std::optional<reservation> active;
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
        const bool extended = !req.connect_protocol.empty();
        std::shared_ptr<upstream_session> initial;
#endif
        std::vector<bool> tried;
        std::vector<bool> deferred;
        // Two passes over the upstreams outside their cooldown, the second willing to wait for stream credit. Only
        // when both find nothing and every upstream is cooling are the cooling ones tried, the same way.
        for (unsigned pass = 0; pass < 4; ++pass)
        {
            const bool cooling = pass >= 2;
            const bool allow_wait = pass % 2 != 0;
            if (pass == 2)
            {
                if (!self->all_cooling(*worker))
                {
                    break;
                }
                tried.clear();
                deferred.clear();
            }
            for (;;)
            {
                chosen = self->select(
                    *worker,
                    req,
                    upgrade,
                    !req.connect_protocol.empty(),
                    allow_wait,
                    allow_wait ? deferred : tried,
                    cooling,
                    route
                );
                if (chosen == self->upstreams.size())
                {
                    break;
                }
                auto& state = worker->upstreams[chosen];
                active.emplace(state, upgrade);
                if (req.observation)
                {
                    req.observation->selected(self->prefix, chosen);
                }
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
                if (self->upstreams[chosen].protocol != upstream_protocol::http1 && (!upgrade || extended))
                {
                    try
                    {
                        initial = co_await self->acquire(*worker, chosen, req, allow_wait, expires, route);
                    }
                    catch (const protocol_error&)
                    {
                        self->fail(state);
                        co_return text("Invalid upstream response\n", 502);
                    }
                    catch (const std::system_error& error)
                    {
                        parent.throw_if_cancelled();
                        if (error.code() == std::errc::operation_canceled)
                        {
                            throw;
                        }
                        self->fail(state);
                        co_return transport_failure(error);
                    }
                    if (!initial)
                    {
                        if (expires.expired())
                        {
                            co_return acquisition_failed(expires);
                        }
                        active.reset();
                        if (tried.empty())
                        {
                            tried.resize(self->upstreams.size());
                            deferred.resize(self->upstreams.size());
                        }
                        tried[chosen] = true;
                        deferred[chosen] = allow_wait
                                           || !state.multiplex.can_wait_for_credit(
                                               {self->upstream_authority(req, chosen), scope_of(route)}
                                           );
                        continue;
                    }
                }
#endif
                break;
            }
            if (active)
            {
                break;
            }
        }
        if (!active)
        {
            co_return text("No available upstream\n", 503);
        }
        worker->cursor = (chosen + 1) % worker->upstreams.size();
        auto& state = worker->upstreams[chosen];

        const auto& destination = self->upstreams[chosen];
        const bool multiplex = destination.protocol != upstream_protocol::http1;
        const auto declared = content_length(req.header("Content-Length"));
        [[maybe_unused]] const auto length =
            declared && *declared <= SIZE_MAX ? std::optional{static_cast<std::size_t>(*declared)} : std::nullopt;
        [[maybe_unused]] const bool te_trailers = iequals(trim(req.header("TE")), "trailers");
        [[maybe_unused]] const bool http1 = req.version.starts_with("HTTP/1.");
        const bool upload = req.chunked || declared.value_or(0) || req.version == "HTTP/2" || req.version == "HTTP/3";
        const bool events = http::wants_event_stream(req);
        self->rewrite_target(req, destination);
        const bool head = req.method == "HEAD";
        std::optional<upgrade_request> change;
        if (upgrade)
        {
            const bool extended_connect = !req.connect_protocol.empty();
            change.emplace(
                extended_connect,
                extended_connect ? req.connect_protocol : upgrade_protocols(req.headers),
                std::string{}
            );
        }
        self->prepare_request_fields(req);
        const auto informational = informational_handler(writer);
        response result{.body = {}, .content_type = {}};
        try
        {
            if (change)
            {
                auto negotiation = self->forward_upgrade(
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
                    std::move(initial),
                    parent,
#endif
                    *worker,
                    chosen,
                    req,
                    *change,
                    informational,
                    expires,
                    *writer,
                    *committed,
                    *active,
                    route,
                    result,
                    edits
                );
                if (co_await std::move(negotiation))
                {
                    co_return result;
                }
            }
#if defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
            else if (multiplex)
            {
                if (te_trailers)
                {
                    req.headers.push_back({"TE", "trailers"});
                }
                if (reader)
                {
                    auto sending = self->stream_multiplex(
                        *worker,
                        chosen,
                        req,
                        *reader,
                        *writer,
                        *committed,
                        expires,
                        http1,
                        head,
                        length,
                        std::move(initial),
                        informational,
                        route,
                        fill.get(),
                        edits
                    );
                    result = co_await std::move(sending);
                    if (*committed)
                    {
                        if (fill)
                        {
                            parent.throw_if_cancelled();
                            fill->publish();
                        }
                        co_return response{};
                    }
                }
                else
                {
                    auto exchange = self->exchange_multiplex(
                        *worker,
                        chosen,
                        req,
                        nullptr,
                        length,
                        std::move(initial),
                        informational,
                        expires,
                        route,
                        edits
                    );
                    result = co_await with_deadline(expires, std::move(exchange));
                }
            }
#endif
            else
            {
                set_http1_framing(req, destination);
                if (reader
                    && (upload || events || (route && (route->max_response_bytes || self->options.cache.max_bytes))))
                {
                    auto sending = self->stream_http1(
                        *worker,
                        chosen,
                        req,
                        *reader,
                        *writer,
                        *committed,
                        expires,
                        upload && (http1 || !stream_exchange::empty_request(*reader)),
                        http1,
                        length,
                        route,
                        fill.get(),
                        edits
                    );
                    co_await std::move(sending);
                    if (fill)
                    {
                        parent.throw_if_cancelled();
                        fill->publish();
                    }
                    co_return result;
                }
                co_await with_deadline(
                    expires,
                    self->exchange(result, *worker, chosen, req, informational, nullptr, expires, edits, nullptr, route)
                );
            }
        }
        catch (const request_limit_exceeded&)
        {
            if (committed && *committed)
            {
                throw;
            }
            co_return text("Request body too large\n", 413);
        }
        catch (const request_refused&)
        {
            co_return text("Upstream refused the request\n", 502);
        }
        catch (const stream_failure&)
        {
            if (committed && *committed)
            {
                throw;
            }
            co_return text("Invalid upstream stream\n", 502);
        }
        catch (const stale_connection&)
        {
            co_return text("Upstream closed the connection\n", 502);
        }
        catch (const std::invalid_argument&)
        {
            if (committed && *committed)
            {
                throw;
            }
            // The request cannot be written for the upstream's protocol; it was not sent.
            co_return text("Invalid request\n", 400);
        }
        catch (const protocol_error& error)
        {
            if (committed && *committed)
            {
                throw;
            }
            self->failed(state, error);
            co_return text("Invalid upstream response\n", 502);
        }
        catch (const std::system_error& error)
        {
            parent.throw_if_cancelled();
            if ((committed && *committed) || error.code() == std::errc::operation_canceled)
            {
                throw;
            }
            if (!multiplex || error.code() != std::errc::timed_out)
            {
                self->failed(state, error);
            }
            co_return transport_failure(error);
        }
        if (result.body.size() > self->response_limit(route))
        {
            co_return text("Upstream response too large\n", 502);
        }
        if ((head && result.status != 204 && result.status != 205) || result.status == 304)
        {
            result.representation_length = content_length(result.header("Content-Length"));
        }
        self->finish_buffered(result, key, route, parent, edits);
        co_return result;
    }

    [[nodiscard]] bool edits_headers() const noexcept
    {
        return options.request_headers || options.response_headers;
    }

    static response invalid_headers()
    {
        return text("Invalid proxy headers\n", 500);
    }

    // Separate frames keep the ordinary proxy free of saved request fields. Direct
    // HTTP/1 edits the origin head in the parser before a bounded relay can commit.
    static task<void> edited_http1(
        const std::shared_ptr<implementation>& self,
        request& req,
        response& result,
        const http::proxy_request_fields& parsed
    )
    {
        header_edits edits(self->options, req);
        const auto& origin =
            self->options.response_headers ? self->options.response_headers : self->options.http1_response_headers;
        std::optional<http1::forwarded_head::scoped_edit> composed;
        if (origin && parsed.head.edit)
        {
            composed.emplace(parsed.head, origin);
        }
        else if (origin)
        {
            parsed.head.edit = &origin;
        }
        try
        {
            co_await forward_http1(self, req, result, parsed, &edits);
            if (!parsed.head.accepted && self->options.response_headers)
            {
                edits.edit(nullptr, result);
            }
        }
        catch (const http1::response_header_error&)
        {
            result = invalid_headers();
        }
    }

    static task<response> edited_forward(
        const std::shared_ptr<implementation>& self,
        request& req,
        body_reader* reader,
        body_writer* writer,
        bool* committed,
        const upstream_route* route,
        deadline expires
    )
    {
        header_edits edits(self->options, req);
        try
        {
            auto reply = co_await forward(self, req, reader, writer, committed, route, expires, &edits);
            if (!committed || !*committed)
            {
                apply_headers(route, reply, &edits);
            }
            co_return reply;
        }
        catch (const http1::response_header_error&)
        {
            if (committed && *committed)
            {
                throw;
            }
            co_return invalid_headers();
        }
    }

    // Rejections and local limits have no upstream exchange.
    response local_reply(response result, const upstream_route* route = nullptr) const
    {
        if (options.response_headers)
        {
            try
            {
                header_edits{options}.edit(route, result);
            }
            catch (const http1::response_header_error&)
            {
                return invalid_headers();
            }
        }
        return result;
    }

    static task<bool> buffer_body(request& req, body_reader& reader, std::optional<std::size_t> maximum = {})
    {
        auto limit = reader.buffered_limit().value_or(http1::limits{}.max_body_bytes);
        if (maximum)
        {
            limit = std::min(limit, *maximum);
        }
        for (auto chunk = co_await reader.read(); !chunk.empty(); chunk = co_await reader.read())
        {
            if (req.body.size() > limit || chunk.size() > limit - req.body.size())
            {
                co_return false;
            }
            req.body += chunk;
        }
        req.trailers = reader.trailers();
        co_return true;
    }

    static task<response> serve_routed(
        const std::shared_ptr<implementation>& self,
        request& req,
        body_reader* reader,
        body_writer* writer,
        bool* committed,
        deadline expires
    )
    {
        const auto parent = co_await this_task::cancellation();
        parent.throw_if_cancelled();
        upstream_route route;
        try
        {
            auto decision = self->options.route(req);
            route = co_await with_deadline(expires, std::move(decision));
        }
        catch (const std::system_error& error)
        {
            parent.throw_if_cancelled();
            if (error.code() == std::errc::operation_canceled)
            {
                throw;
            }
            co_return self->local_reply(transport_failure(error));
        }
        catch (const std::exception&)
        {
            parent.throw_if_cancelled();
            co_return self->local_reply(text("Route unavailable\n", 502));
        }
        parent.throw_if_cancelled();
        if (route.rejection)
        {
            co_return self->local_reply(std::move(*route.rejection), &route);
        }
        if (route.http1_connection && !valid_connection_policy(*route.http1_connection))
        {
            co_return self->local_reply(text("Invalid upstream connection policy\n", 502), &route);
        }
        if (route.max_request_bytes
            && (req.body.size() > *route.max_request_bytes
                || content_length(req.header("Content-Length")).value_or(0) > *route.max_request_bytes))
        {
            co_return self->local_reply(text("Request body too large\n", 413), &route);
        }
        // Decide on the head. A suppressed offer is a normal streaming upload, whereas a
        // permitted HTTP/1 Upgrade needs the entire body before handing off the connection.
        if (reader && req.version == "HTTP/1.1" && wants_upgrade(req)
            && allows_upgrade(self->connection_policy(&route)))
        {
            if (!(co_await buffer_body(req, *reader, route.max_request_bytes)))
            {
                co_return self->local_reply(text("Request body too large\n", 413), &route);
            }
            reader = nullptr;
        }
        if (self->edits_headers())
        {
            co_return co_await edited_forward(self, req, reader, writer, committed, &route, expires);
        }
        auto reply = co_await forward(self, req, reader, writer, committed, &route, expires, nullptr);
        if (!committed || !*committed)
        {
            apply_headers(&route, reply, nullptr);
        }
        co_return reply;
    }

    static task<response> serve(
        const std::shared_ptr<implementation>& self,
        request& req,
        body_reader* reader = nullptr,
        body_writer* writer = nullptr,
        bool* committed = nullptr
    )
    {
        const auto expires = deadline::after(self->options.timeout);
        if (self->options.route)
        {
            return serve_routed(self, req, reader, writer, committed, expires);
        }
        if (self->edits_headers())
        {
            return edited_forward(self, req, reader, writer, committed, nullptr, expires);
        }
        return forward(self, req, reader, writer, committed, nullptr, expires, nullptr);
    }

    static task<response> serve_owned(std::shared_ptr<implementation> self, request req)
    {
        co_return co_await serve(self, req);
    }

    // Whether `req` is a body-less HTTP/1 GET that serve() answers from a fresh cache entry without trailers. Checked
    // on the request head; counts no hit. Such a hit gains nothing from streaming, so the server reads it buffered and
    // skips the setup of a streamed exchange. If the entry expires in between, serve() forwards the request buffered.
    [[nodiscard]] bool buffered_hit(const request& req) const
    {
        if (options.route || !options.cache.max_bytes || req.method != "GET" || !req.version.starts_with("HTTP/1.")
            || req.chunked || !req.header("Content-Length").empty() || !req.header("Upgrade").empty()
            || req.target.find('#') != std::string::npos || !matches(req.path(), prefix) || !cache_request(req))
        {
            return false;
        }
        return cache.impl_->fresh_without_trailers(std::string(req.header("Host")) + "\n" + req.target);
    }

    // The handler behind as_handler(): serve_stream() for a request head, except for a buffered_hit(), and serve()
    // for a complete request.
    class handler_implementation final : public http::detail::handler_base
    {
    public:
        explicit handler_implementation(std::shared_ptr<implementation> state)
            : handler_base(true)
            , state_(std::move(state))
        {
            http::detail::streaming_function stream =
                [state = state_](request req, body_reader& reader, body_writer& writer)
            { return serve_stream(state, std::move(req), reader, writer); };
            if (!state_->options.route && !state_->options.cache.max_bytes
                && std::ranges::all_of(
                    state_->upstreams,
                    [](const auto& entry) { return entry.protocol == upstream_protocol::http1; }
                ))
            {
                http::proxy_route proxy{.stream = std::move(stream), .forward = {}};
                if (state_->edits_headers())
                {
                    proxy.forward =
                        [state = state_](request& req, response& result, const http::proxy_request_fields& fields)
                    { return edited_http1(state, req, result, fields); };
                }
                else if (state_->options.http1_response_headers)
                {
                    proxy.forward =
                        [state = state_](request& req, response& result, const http::proxy_request_fields& fields)
                    {
                        if (fields.head.edit)
                        {
                            return edited_http1(state, req, result, fields);
                        }
                        fields.head.edit = &state->options.http1_response_headers;
                        return forward_http1(state, req, result, fields, nullptr);
                    };
                }
                else
                {
                    proxy.forward =
                        [state = state_](request& req, response& result, const http::proxy_request_fields& fields)
                    { return forward_http1(state, req, result, fields, nullptr); };
                }
                stream_ = std::move(proxy);
            }
            else
            {
                stream_ = std::move(stream);
            }
        }

        task<response> call(request& incoming, bool borrowed) const override
        {
            return borrowed ? serve(state_, incoming) : serve_owned(state_, std::move(incoming));
        }

        [[nodiscard]] const http::detail::streaming_function* stream_for(const request& incoming) const override
        {
            return state_->buffered_hit(incoming) ? nullptr : &stream_;
        }

    private:
        std::shared_ptr<implementation> state_;
        http::detail::streaming_function stream_;
    };

    static task<void> serve_stream(
        std::shared_ptr<implementation> self,
        request req,
        body_reader& reader,
        body_writer& writer
    )
    {
        const bool buffer_request =
            !self->options.route
            && (wants_upgrade(req) ? req.version == "HTTP/1.1" && allows_upgrade(self->options.http1_connection)
                                   : self->options.cache.max_bytes && req.method == "GET");
        if (buffer_request && !(co_await buffer_body(req, reader)))
        {
            auto reply = self->local_reply({.status = 413, .body = {}});
            auto body = reply.take_body();
            co_await writer.start(std::move(reply), body.size());
            if (!body.empty())
            {
                co_await writer.write(body);
            }
            co_return;
        }
        const bool http10 = req.version == "HTTP/1.0";
        bool committed = false;
        auto reply = co_await serve(self, req, buffer_request ? nullptr : &reader, &writer, &committed);
        if (!committed)
        {
            if (const auto* send = stream_exchange::buffered_sender(writer); send && reply.trailers.empty())
            {
                reply.chunked = false;
                co_await send->send(std::move(reply));
                co_return;
            }
            auto body = reply.take_body();
            auto trailers = std::exchange(reply.trailers, {});
            reply.chunked = false;
            auto length = trailers.empty() || http10 ? std::optional{body.size()} : std::nullopt;
            co_await writer.start(std::move(reply), length);
            co_await writer.write(body);
            if (!trailers.empty() && !http10)
            {
                co_await writer.finish(std::move(trailers));
            }
        }
    }
};

// NOLINTNEXTLINE(performance-unnecessary-value-param): public API; the by-value signature is kept for ABI stability
reverse_proxy::reverse_proxy(std::string prefix, std::vector<std::string> upstreams, reverse_proxy_options options)
    : impl_(std::make_shared<implementation>(std::move(prefix), upstreams, std::move(options)))
{
}

task<response> reverse_proxy::operator()(request incoming) const
{
    return implementation::serve_owned(impl_, std::move(incoming));
}

handler reverse_proxy::as_handler() const
{
    return http::detail::handler_access::make(std::make_shared<const implementation::handler_implementation>(impl_));
}

void reverse_proxy::clear_cache() const
{
    impl_->cache.clear();
}

cache_statistics reverse_proxy::cache_statistics() const
{
    return impl_->cache.statistics();
}

} // namespace pace::gateway
