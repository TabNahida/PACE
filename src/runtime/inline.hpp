#pragma once

// Internal: forces inlining of the few small checks on every socket operation. GCC otherwise keeps some of them out
// of line when they are called from large coroutine bodies.
#if defined(__GNUC__) || defined(__clang__)
#define PACE_ALWAYS_INLINE [[gnu::always_inline]] inline
#elif defined(_MSC_VER)
#define PACE_ALWAYS_INLINE __forceinline
#else
#define PACE_ALWAYS_INLINE inline
#endif
