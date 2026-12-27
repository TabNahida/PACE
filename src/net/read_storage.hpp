#pragma once

#include <pace/net/tcp.hpp>

#include <algorithm>

namespace pace::tcp
{
// Backing for an interruptible nonblocking receive. The caller supplies one worker spare for this exact size.
// Claim it only for the syscall and its result. A task waiting for readiness needs no storage.
struct stream::read_storage
{
    std::size_t size = 0;
    std::unique_ptr<std::byte[]>& spare;
    std::unique_ptr<std::byte[]>& data;

    // A final read may use only a prefix of the fixed-size allocation.
    std::size_t minimum_capacity = 0;

    std::span<std::byte> acquire()
    {
        if (!data)
        {
            data = spare ? std::move(spare)
                         : std::make_unique_for_overwrite<std::byte[]>(std::max(size, minimum_capacity));
        }
        return {data.get(), size};
    }

    void release() noexcept
    {
        if (data)
        {
            spare = std::move(data);
        }
    }
};
} // namespace pace::tcp
