#pragma once

#include "quic/core/send_allocator.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

namespace pace::quic::detail
{
// Only the connection reactor owns pending frames, retransmissions and ACK
// processing. A slice never enters a socket queue. Keep a single shared_ptr
// to the application allocation, independent of the number of packets.
class body_slice
{
    struct lease
    {
        std::shared_ptr<const std::string> body;
        lease** slot;
        std::size_t references;
    };

    lease* pin_{};
    const std::byte* data_{};

    explicit body_slice(lease* pin) noexcept
        : pin_(pin)
        , data_(reinterpret_cast<const std::byte*>(pin->body->data()))
    {
        ++pin_->references;
    }

public:
    class pins
    {
        std::array<lease*, 32> entries_{};

    public:
        pins() = default;
        pins(const pins&) = delete;
        pins& operator=(const pins&) = delete;

        ~pins()
        {
            // A retained frame can outlive the connection and its index.
            for (auto* entry : entries_)
            {
                if (entry)
                {
                    entry->slot = nullptr;
                }
            }
        }

        body_slice acquire(const std::shared_ptr<const std::string>& body, std::size_t budget);
    };

    body_slice() = default;

    body_slice(const body_slice& other) noexcept
        : pin_(other.pin_)
        , data_(other.data_)
    {
        if (pin_)
        {
            ++pin_->references;
        }
    }

    body_slice(body_slice&& other) noexcept
        : pin_(std::exchange(other.pin_, nullptr))
        , data_(std::exchange(other.data_, nullptr))
    {
    }

    body_slice& operator=(const body_slice& other) noexcept
    {
        return *this = body_slice(other);
    }

    body_slice& operator=(body_slice&& value) noexcept
    {
        body_slice other(std::move(value));
        std::swap(pin_, other.pin_);
        std::swap(data_, other.data_);
        return *this;
    }

    ~body_slice()
    {
        if (pin_ && !--pin_->references)
        {
            if (pin_->slot)
            {
                *pin_->slot = nullptr;
            }
            std::destroy_at(pin_);
            send_allocator<lease>{}.deallocate(pin_, 1);
        }
    }

    void reset() noexcept
    {
        *this = {};
    }

    explicit operator bool() const noexcept
    {
        return pin_ != nullptr;
    }

    const std::byte* get() const noexcept
    {
        return data_;
    }

    bool shares(const body_slice& other) const noexcept
    {
        return pin_ && pin_ == other.pin_;
    }

    void advance(std::size_t bytes) noexcept
    {
        data_ += bytes;
    }

    body_slice at(const std::byte* bytes) const noexcept
    {
        auto result = *this;
        result.data_ = bytes;
        return result;
    }
};
} // namespace pace::quic::detail
