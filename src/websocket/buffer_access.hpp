#pragma once

#include <pace/websocket/stream.hpp>

namespace pace::websocket::detail
{
// Inspect a live TCP stream on its owning context between operations.
struct buffer_access
{
    static std::size_t input_capacity(const stream& socket) noexcept;
    static std::size_t output_capacity(const stream& socket) noexcept;
};
} // namespace pace::websocket::detail
