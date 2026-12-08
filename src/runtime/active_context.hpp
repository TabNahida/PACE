#pragma once

// Internal: the context running on this thread, for the runtime and the socket layers built on it.
#include <pace/runtime/io_context.hpp>

namespace pace
{
// The context running on this thread. constinit lets other translation units read it without a
// thread_local initialization wrapper on every access.
extern constinit thread_local io_context* active_context;
} // namespace pace
