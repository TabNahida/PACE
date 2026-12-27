#pragma once

#include <pace/net/tcp.hpp>

namespace pace::tcp
{
// Borrow both spans until the single, exclusive write operation completes.
struct gather_write
{
#ifndef _WIN32
    // Optional counter is borrowed with the spans. Count successful partial
    // completions even if a later write fails or the operation is cancelled.
    static task<void> send(
        stream& socket,
        std::span<const std::byte> first,
        std::span<const std::byte> second,
        std::size_t* progress = nullptr
    );
#endif
};
} // namespace pace::tcp
