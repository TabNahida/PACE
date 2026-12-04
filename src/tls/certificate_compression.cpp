#include "tls/certificate_compression.hpp"

#include <algorithm>
#include <atomic>
#include <list>
#include <mutex>
#include <optional>

namespace pace::tls::wire
{
namespace
{
// The most recent CompressedCertificate bodies, newest first. A server sends the same Certificate body for each
// handshake with an identity (and the same staple and extensions), so a few entries cover a typical deployment;
// the limits bound memory when callbacks choose among many identities.
class certificate_cache
{
public:
    static constexpr std::size_t max_entries = 32;
    static constexpr std::size_t max_bytes = std::size_t{4} * 1024 * 1024;

    std::optional<buffer> find(bytes key)
    {
        const std::scoped_lock lock(mutex_);
        for (auto entry = entries_.begin(); entry != entries_.end(); ++entry)
        {
            if (std::ranges::equal(entry->first, key))
            {
                entries_.splice(entries_.begin(), entries_, entry);
                return entry->second;
            }
        }
        return std::nullopt;
    }

    void insert(buffer key, const buffer& value)
    {
        if (value.size() > max_bytes)
        {
            return;
        }
        const std::scoped_lock lock(mutex_);
        if (std::ranges::any_of(entries_, [&](const auto& entry) { return entry.first == key; }))
        {
            return;
        }
        entries_.emplace_front(std::move(key), value);
        size_ += value.size();
        while (entries_.size() > max_entries || size_ > max_bytes)
        {
            size_ -= entries_.back().second.size();
            entries_.pop_back();
        }
    }

private:
    std::mutex mutex_;
    std::list<std::pair<buffer, buffer>> entries_;
    std::size_t size_ = 0;
};

certificate_cache& cache()
{
    static certificate_cache instance;
    return instance;
}

std::atomic<std::uint64_t> compressions{0};
} // namespace

buffer cached_compressed_certificate(std::uint16_t codec, bytes body)
{
    // The codec and the SHA-256 of the body identify the result; the encoders are deterministic.
    auto key = crypto::digest(crypto::hash::sha256, body);
    integer(key, 2, codec);
    if (auto found = cache().find(key))
    {
        return std::move(*found);
    }
    auto result = compressed_certificate(codec, body);
    compressions.fetch_add(1, std::memory_order_relaxed);
    cache().insert(std::move(key), result);
    return result;
}

std::uint64_t certificate_compression_count() noexcept
{
    return compressions.load(std::memory_order_relaxed);
}
} // namespace pace::tls::wire
