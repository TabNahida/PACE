#pragma once

// Internal: readiness waits on sockets PACE closes itself.
#include <pace/runtime/io_context.hpp>

namespace pace
{
// Marks a wait from io_context::wait_* as one on a descriptor that PACE releases (release_socket) before closing.
// The reactor then reuses the registration it recorded instead of asking the backend on every wait. Never use it
// for a descriptor someone else may close.
[[nodiscard]] inline io_context::io_awaiter owned_wait(io_context::io_awaiter wait) noexcept
{
    wait.owned = true;
    return wait;
}
} // namespace pace
