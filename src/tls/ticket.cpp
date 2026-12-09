#include <pace/tls/ticket.hpp>
#include "crypto/bytes.hpp"
#include "tls/ticket_state.hpp"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace pace::tls
{
namespace
{
using namespace crypto;
using crypto::detail::buffer;
using crypto::detail::bytes;

struct generation
{
    aead encrypt, decrypt;
    std::array<std::byte, 4> prefix{};
    std::uint64_t counter{};
    std::chrono::steady_clock::time_point created = std::chrono::steady_clock::now();

    generation()
        : generation(new_key())
    {
    }

private:
    static secret_buffer new_key()
    {
        secret_buffer key(32);
        random_bytes(key);
        return key;
    }

    explicit generation(const secret_buffer& key)
        : encrypt(cipher::aes_256_gcm, direction::encrypt, key)
        , decrypt(cipher::aes_256_gcm, direction::decrypt, key)
    {
        random_bytes(prefix);
    }
};

using clock = std::chrono::steady_clock;

// Seals per key. Nonces are the key's random prefix and a 64-bit counter, so they never repeat; what bounds a key is
// AES-GCM's confidentiality advantage, about (blocks encrypted)^2 / 2^129. A ticket is under 128 bytes, 8 blocks
// with its tag, so 2^36 tickets keep it below 2^-50. RFC 8446 section 5.5 derives its 2^24.5 records from the same
// bound for 2^10-block records; applied to tickets that count rotated a busy server's key before its tickets
// expired. A ring reaches 2^36 only above 110,000 tickets per second sustained over the longest lifetime, 7 days.
constexpr auto ticket_seal_limit = std::uint64_t{1} << 36U;
} // namespace

session_ticket::session_ticket(std::unique_ptr<detail::ticket_state> state) noexcept
    : state_(std::move(state))
{
}

session_ticket::session_ticket(const session_ticket& other)
    : state_(other.state_ ? std::make_unique<detail::ticket_state>(*other.state_) : nullptr)
{
}

session_ticket::session_ticket(session_ticket&& other) noexcept = default;

session_ticket& session_ticket::operator=(const session_ticket& other)
{
    if (this != &other)
    {
        state_ = other.state_ ? std::make_unique<detail::ticket_state>(*other.state_) : nullptr;
    }
    return *this;
}

session_ticket& session_ticket::operator=(session_ticket&& other) noexcept = default;
session_ticket::~session_ticket() = default;

std::string_view session_ticket::peer_name() const noexcept
{
    return state_ ? std::string_view(state_->peer_name) : std::string_view{};
}

std::string_view session_ticket::alpn() const noexcept
{
    return state_ ? std::string_view(state_->alpn) : std::string_view{};
}

std::chrono::seconds session_ticket::lifetime() const noexcept
{
    return state_ ? state_->lifetime : std::chrono::seconds{};
}

std::uint32_t session_ticket::max_early_data() const noexcept
{
    return state_ ? state_->max_early_data : 0;
}

struct ticket_keys::implementation
{
    mutable std::mutex mutex;
    std::chrono::seconds lifetime;
    std::atomic<std::uint64_t> fixed_clock{0}; // Milliseconds; see ticket_keys_access::fix_clock.
    std::unique_ptr<generation> current = std::make_unique<generation>(), previous;

    // Tickets that carried accepted early data, each until a replay of its ClientHello would fail the age check
    // (at most 20 s). The expiry index keeps pruning proportional to the number of expired entries. When full,
    // early data is refused, which is always safe, until entries expire.
    std::map<buffer, clock::time_point> used;
    std::multimap<clock::time_point, buffer> expiry;

    explicit implementation(std::chrono::seconds ttl)
        : lifetime(ttl)
    {
        if (ttl.count() <= 0 || ttl > std::chrono::hours(24 * 7))
        {
            throw std::invalid_argument("invalid TLS ticket lifetime");
        }
    }

    void rotate()
    {
        auto next = std::make_unique<generation>();
        previous = std::move(current);
        current = std::move(next);
    }
};

ticket_keys::ticket_keys(std::chrono::seconds ttl)
    : impl_(std::make_unique<implementation>(ttl))
{
}

ticket_keys::~ticket_keys() = default;

void ticket_keys::rotate()
{
    std::scoped_lock lock(impl_->mutex);
    impl_->rotate();
}

std::chrono::seconds ticket_keys::lifetime() const noexcept
{
    return impl_->lifetime;
}

buffer ticket_keys::seal(bytes contents)
{
    if (contents.size() > 65535 - 28)
    {
        throw std::length_error("TLS ticket too large");
    }
    std::scoped_lock lock(impl_->mutex);
    // A key seals for one ticket lifetime, so that with the previous key every ticket opens for its whole life.
    // Rotating on a count as well ends that early for tickets two keys back, so the count is only a backstop.
    if (clock::now() - impl_->current->created >= impl_->lifetime || impl_->current->counter >= ticket_seal_limit)
    {
        impl_->rotate();
    }
    auto& g = *impl_->current;
    buffer ticket(12 + contents.size() + 16);
    std::ranges::copy(g.prefix, ticket.begin());
    auto n = g.counter++;
    for (int i = 11; i >= 4; --i)
    {
        ticket[i] = static_cast<std::byte>(n);
        n >>= 8;
    }
    std::ranges::copy(contents, ticket.begin() + 12);
    g.encrypt.seal(std::span(ticket).first<12>(), {}, std::span(ticket).subspan(12));
    return ticket;
}

std::optional<buffer> ticket_keys::open(bytes ticket) const
{
    if (ticket.size() < 28 || ticket.size() > 65535)
    {
        return {};
    }
    std::scoped_lock lock(impl_->mutex);
    for (auto* gen : {impl_->current.get(), impl_->previous.get()})
    {
        if (gen && std::ranges::equal(gen->prefix, ticket.first(4)))
        {
            buffer plain(ticket.begin() + 12, ticket.end());
            if (gen->decrypt.open(ticket.first<12>(), {}, plain))
            {
                plain.resize(plain.size() - 16);
                return plain;
            }
        }
    }
    return {};
}

bool detail::ticket_keys_access::unused(ticket_keys& keys, bytes ticket, std::chrono::steady_clock::time_point expires)
{
    const auto id = digest(hash::sha256, ticket);
    auto& impl = *keys.impl_;
    const std::scoped_lock lock(impl.mutex);
    const auto now = clock::now();
    while (!impl.expiry.empty() && impl.expiry.begin()->first <= now)
    {
        impl.used.erase(impl.expiry.begin()->second);
        impl.expiry.erase(impl.expiry.begin());
    }
    return expires > now && impl.used.size() < 65536 && !impl.used.contains(id);
}

void detail::ticket_keys_access::skip_seals(ticket_keys& keys, std::uint64_t seals)
{
    const std::scoped_lock lock(keys.impl_->mutex);
    keys.impl_->current->counter += seals;
}

std::uint64_t detail::ticket_keys_access::fixed_clock(const ticket_keys& keys) noexcept
{
    return keys.impl_->fixed_clock.load(std::memory_order_relaxed);
}

void detail::ticket_keys_access::fix_clock(ticket_keys& keys, std::chrono::milliseconds time) noexcept
{
    keys.impl_->fixed_clock.store(static_cast<std::uint64_t>(time.count()), std::memory_order_relaxed);
}

bool ticket_keys::use_once(bytes ticket, clock::time_point expires)
{
    auto id = digest(hash::sha256, ticket);
    std::scoped_lock lock(impl_->mutex);
    auto now = clock::now();
    while (!impl_->expiry.empty() && impl_->expiry.begin()->first <= now)
    {
        impl_->used.erase(impl_->expiry.begin()->second);
        impl_->expiry.erase(impl_->expiry.begin());
    }
    if (expires <= now || impl_->used.size() >= 65536 || impl_->used.contains(id))
    {
        return false;
    }
    auto slot = impl_->expiry.emplace(expires, id);
    try
    {
        impl_->used.emplace(std::move(id), expires);
    }
    catch (...)
    {
        impl_->expiry.erase(slot);
        throw;
    }
    return true;
}
} // namespace pace::tls
