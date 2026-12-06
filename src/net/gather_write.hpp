#pragma once

#include <pace/net/tcp.hpp>

namespace pace::tcp
{
// Borrow both spans until the single, exclusive write operation completes.
struct gather_write
{
#ifndef _WIN32
    static task<void> send(stream& socket, std::span<const std::byte> first, std::span<const std::byte> second);
#endif
};
} // namespace pace::tcp
