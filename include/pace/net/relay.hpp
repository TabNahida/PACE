#pragma once

#include <pace/net/tcp.hpp>
#include <pace/runtime/task_group.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>

namespace pace::tls
{
class stream;
} // namespace pace::tls

namespace pace
{
/// Copy read capacities in bytes. Full reads double the next capacity up to
/// maximum. Short reads are forwarded immediately. Equal sizes disable growth.
struct relay_buffer_options
{
    std::size_t initial = std::size_t{16} * 1024;
    std::size_t maximum = std::size_t{16} * 1024;
};

/// Unset durations disable the respective limit; a set duration must be positive (std::invalid_argument).
struct relay_options
{
    /// Ends the relay when neither direction has moved a byte for this long.
    std::optional<std::chrono::milliseconds> idle_timeout{};
    /// Ends the relay this long after the first direction sees EOF.
    std::optional<std::chrono::milliseconds> linger{};
    /// Request Linux splice for two TCP streams with the default observer. Copy is the portable fallback.
    bool splice = false;
    /// Copy capacity, including fallback after splice. Each pump grows independently.
    relay_buffer_options a_to_b{}, b_to_a{};
    /// With splice enabled, defer the attempt in each direction until its copy buffer reaches maximum.
    bool splice_after_growth = false;
};

enum class relay_direction
{
    a_to_b,
    b_to_a
};

/// A relay policy can suspend before a write to enforce a per-direction or shared bandwidth budget.
template <class Observer>
concept relay_observer = requires(Observer& observer, relay_direction direction, std::size_t bytes) {
    { observer.before_write(direction, bytes) } -> std::same_as<task<void>>;
};

struct relay_result
{
    std::uint64_t a_to_b = 0;
    std::uint64_t b_to_a = 0;
};

/// Implementation support for the pooled transfer buffers and inactivity/half-close timers.
struct relay_access
{
    using buffer = std::array<std::byte, std::size_t{16} * 1024>;

    struct pool
    {
        std::array<std::unique_ptr<buffer>, 16> idle;
        std::size_t count = 0;
    };

    struct lease
    {
        pool& owner;
        std::unique_ptr<buffer> data;

        explicit lease(pool& cache)
            : owner(cache)
            , data(cache.count ? std::move(cache.idle[--cache.count]) : std::make_unique_for_overwrite<buffer>())
        {
        }

        ~lease()
        {
            if (owner.count < owner.idle.size())
            {
                owner.idle[owner.count++] = std::move(data);
            }
        }

        lease(const lease&) = delete;
        lease& operator=(const lease&) = delete;
    };

    struct state
    {
        io_context& io;
        relay_options options;
        cancellation_source timeout;
        std::chrono::steady_clock::time_point idle_deadline{};
        io_context::timer_handle idle_timer;
        io_context::timer_handle linger_timer;
        bool half_closed = false;

        void progress()
        {
            if (options.idle_timeout)
            {
                idle_deadline = io.sleep_for(*options.idle_timeout).deadline;
            }
        }

        void arm_idle()
        {
            idle_timer = io.call_at(
                idle_deadline,
                [this]
                {
                    if (std::chrono::steady_clock::now() >= idle_deadline)
                    {
                        timeout.request_timeout();
                    }
                    else
                    {
                        arm_idle();
                    }
                }
            );
        }

        void eof()
        {
            if (!half_closed && options.linger)
            {
                linger_timer = io.call_after(*options.linger, [this] { timeout.request_timeout(); });
            }
            half_closed = true;
        }
    };

    /// The default observer of relay(): none.
    struct no_observer
    {
    };

    template <byte_stream Stream>
    static decltype(auto) endpoint(Stream& stream)
    {
        if constexpr (std::same_as<Stream, tls::stream>)
        {
            return typename Stream::relay_view(stream);
        }
        else
        {
            return (stream); // NOLINT(readability-redundant-parentheses): decltype(auto) returns a reference
        }
    }

    /// The opt-in of PACE's own wrappers that name the TCP socket under them with a private
    /// `tcp::stream* relay_socket(bool) noexcept`: they declare, privately and next to a friendship with relay_access,
    /// `using relay_socket_opt_in = relay_access::socket_opt_in;`. Not for application types: splicing bypasses a
    /// stream's own read_some and write_all.
    struct socket_opt_in
    {
    };

    template <class Stream>
    static constexpr bool forwards_socket = requires(Stream& stream, bool reading) {
        requires std::same_as<typename Stream::relay_socket_opt_in, socket_opt_in>;
        { stream.relay_socket(reading) } noexcept -> std::same_as<tcp::stream*>;
    };

    /// The TCP socket under `stream` that a relay may splice, or null.
    template <class Stream>
    static tcp::stream* forwarded_socket([[maybe_unused]] Stream& stream, [[maybe_unused]] bool reading) noexcept
    {
        if constexpr (std::same_as<Stream, tcp::stream>)
        {
            return &stream;
        }
        else if constexpr (forwards_socket<Stream>)
        {
            return stream.relay_socket(reading);
        }
        else
        {
            return nullptr;
        }
    }

#if defined(__linux__)
    template <class Stream>
    static constexpr bool spliceable = std::same_as<Stream, tcp::stream> || forwards_socket<Stream>;

    template <class Stream>
    static tcp::stream* splice_socket(Stream& stream, bool reading) noexcept
    {
        return forwarded_socket(stream, reading);
    }
#endif

    static pool& buffers(io_context& io)
    {
        static const auto key = std::make_shared<char>();
        return *static_cast<pool*>(io.local_state(key, [] { return std::make_shared<pool>(); }).get());
    }
};

namespace detail
{
#if defined(__linux__)
// Returns false to finish via the copy loop.
void relay_prefetch(tcp::stream&) noexcept;
task<bool> relay_splice(tcp::stream&, tcp::stream&, std::uint64_t&, relay_access::state&);
#endif

template <byte_stream From, byte_stream To, class Observer>
task<void> relay_direction_copy(
    From& from,
    To& to,
    relay_direction direction,
    std::uint64_t& transferred,
    relay_access::state& state,
    Observer& observer
)
{
#if defined(__linux__)
    constexpr bool spliceable = relay_access::spliceable<From> && relay_access::spliceable<To>
                                && std::same_as<Observer, relay_access::no_observer>;
    bool try_splice = state.options.splice && spliceable;
#endif
    const auto sizing = direction == relay_direction::a_to_b ? state.options.a_to_b : state.options.b_to_a;
    auto capacity = sizing.initial;
    std::optional<relay_access::lease> pooled;
    const bool grow_first = state.options.splice && state.options.splice_after_growth;
    std::unique_ptr<std::byte[]> owned;
    std::span<std::byte> buffer;
    std::size_t quantum = 0;
    for (;;)
    {
#if defined(__linux__)
        if constexpr (spliceable)
        {
            if (try_splice && (!grow_first || capacity == sizing.maximum))
            {
                auto* source = relay_access::splice_socket(from, true);
                auto* target = relay_access::splice_socket(to, false);
                if (source && target)
                {
                    // No copy is outstanding. Release its storage for the lifetime of the pipe.
                    buffer = {};
                    pooled.reset();
                    owned.reset();
                    if (co_await relay_splice(*source, *target, transferred, state))
                    {
                        co_return;
                    }
                    try_splice = false;
                }
            }
        }
        if constexpr (
            relay_access::spliceable<From>
            && (std::same_as<From, tcp::stream> || std::same_as<Observer, relay_access::no_observer>)
        )
        {
            // Multishot reads can cache payload beyond the current buffer.
            // A subsequent splice would bypass those bytes.
            if (!try_splice)
            {
                if (auto* source = relay_access::splice_socket(from, true))
                {
                    relay_prefetch(*source);
                }
            }
        }
#endif
        if (buffer.size() != capacity)
        {
            if (capacity == sizeof(relay_access::buffer) || (!grow_first && capacity < sizeof(relay_access::buffer)))
            {
                if (!pooled)
                {
                    owned.reset();
                    pooled.emplace(relay_access::buffers(state.io));
                }
                buffer = std::span(*pooled->data).first(capacity);
            }
            else
            {
                // No payload survives a write. Release the smaller allocation
                // before growing and never cache large buffers on the context.
                pooled.reset();
                owned.reset();
                owned = std::make_unique_for_overwrite<std::byte[]>(capacity);
                buffer = {owned.get(), capacity};
            }
        }
        const auto count = co_await from.read_some(buffer);
        if (!count)
        {
            state.eof();
            co_await to.shutdown_write();
            co_return;
        }
        if (count > buffer.size())
        {
            throw std::length_error("relay read exceeded its buffer");
        }
        state.progress();
        if constexpr (relay_observer<Observer>)
        {
            co_await observer.before_write(direction, count);
        }
        co_await to.write_all(buffer.first(count));
        if (count == capacity && capacity < sizing.maximum)
        {
            capacity += std::min(capacity, sizing.maximum - capacity);
        }
        transferred += count;
        state.progress();
        quantum += count;
        if (quantum >= std::size_t{256} * 1024)
        {
            quantum = 0;
            co_await state.io.yield();
        }
    }
}
} // namespace detail

/// Runs two pumps on the streams' common context. TLS streams acquire an exclusive duplex adapter.
/// Other streams must permit a simultaneous read and write.
/// EOF forwards FIN and waits for the reverse direction. Error, cancellation and timeout close both streams.
/// The optional observer is owned for the transfer; its before_write(direction, size) returns task<void>.
template <byte_stream A, byte_stream B, class Observer = relay_access::no_observer>
task<relay_result> relay(A& a, B& b, relay_options options = {}, Observer observer = {})
{
    constexpr bool observer_has_before_write =
        std::same_as<Observer, relay_access::no_observer> || relay_observer<Observer>;
    static_assert(
        observer_has_before_write,
        "relay observer: needs a member task<void> before_write(relay_direction, std::size_t bytes)"
    );
    auto& io = this_context();
    if (&a.context() != &io || &b.context() != &io)
    {
        throw std::logic_error("relay streams must belong to the running io_context");
    }
    if constexpr (std::same_as<A, B>)
    {
        if (std::addressof(a) == std::addressof(b))
        {
            throw std::invalid_argument("relay requires two distinct streams");
        }
    }
    if ((options.idle_timeout && options.idle_timeout->count() <= 0)
        || (options.linger && options.linger->count() <= 0))
    {
        throw std::invalid_argument("relay timeouts must be positive");
    }
    for (const auto& sizes : {options.a_to_b, options.b_to_a})
    {
        if (!sizes.initial || sizes.initial > sizes.maximum
            || sizes.maximum > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()))
        {
            throw std::invalid_argument("invalid relay copy buffer sizes");
        }
    }
    // An adapted endpoint holds its exclusive protocol session until both pumps have joined.
    decltype(auto) left = relay_access::endpoint(a);
    decltype(auto) right = relay_access::endpoint(b);
    relay_access::state state{io, options, cancellation_source{}, {}, {}, {}, false};
    relay_result result{};
    io_context::cancellation_handle close;
    try
    {
        if (options.idle_timeout)
        {
            state.progress();
            state.arm_idle();
        }
        co_await with_task_group(
            {.cancellation = state.timeout.token()},
            [&](task_group& group) -> task<void>
            {
                // Stream close also releases custom streams whose waits do not subscribe to the group's token.
                close = io.on_cancel(
                    group.token(),
                    [&](std::error_code)
                    {
                        a.close();
                        b.close();
                    }
                );
                (void)group.spawn(
                    detail::relay_direction_copy(left, right, relay_direction::a_to_b, result.a_to_b, state, observer)
                );
                (void)group.spawn(
                    detail::relay_direction_copy(right, left, relay_direction::b_to_a, result.b_to_a, state, observer)
                );
                co_await group.join();
            }
        );
    }
    catch (...)
    {
        a.close();
        b.close();
        if (auto reason = state.timeout.token().error())
        {
            throw std::system_error(reason);
        }
        throw;
    }
    co_return result;
}
} // namespace pace
