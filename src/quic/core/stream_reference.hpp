#pragma once

#include "quic/core/send_allocator.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace pace::quic::detail
{
struct stream_buffer;

// A connection processes its sent packets, backlog and incoming ACKs on
// one reactor. Keep one small record for the frames of a sending stream,
// without retaining its buffer (which can itself own queued frames).
class stream_reference
{
    friend struct stream_buffer;

    struct record
    {
        stream_buffer* stream;
        std::size_t references;
        std::uint64_t id;
    };

    record* slot_ = nullptr;

public:
    stream_reference() = default;

    stream_reference(const stream_reference& other) noexcept
        : slot_(other.slot_)
    {
        if (slot_)
        {
            ++slot_->references;
        }
    }

    stream_reference(stream_reference&& other) noexcept
        : slot_(std::exchange(other.slot_, nullptr))
    {
    }

    stream_reference& operator=(const stream_reference& other) noexcept
    {
        stream_reference copy(other);
        std::swap(slot_, copy.slot_);
        return *this;
    }

    stream_reference& operator=(stream_reference&& other) noexcept
    {
        stream_reference moved(std::move(other));
        std::swap(slot_, moved.slot_);
        return *this;
    }

    ~stream_reference()
    {
        if (slot_ && !--slot_->references)
        {
            std::destroy_at(slot_);
            send_allocator<record>{}.deallocate(slot_, 1);
        }
    }

    stream_buffer* get() const noexcept
    {
        return slot_ ? slot_->stream : nullptr;
    }

    // The immutable wire ID outlives its stream buffer, just like this record.
    // Only a bound STREAM frame needs it, including one kept by a probe.
    std::uint64_t id() const noexcept
    {
        return slot_ ? slot_->id : 0;
    }

    bool expired() const noexcept
    {
        return slot_ && !slot_->stream;
    }
};
} // namespace pace::quic::detail
