#pragma once

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(memory_sanitizer) || __has_feature(undefined_behavior_sanitizer)
#define PACE_RUNTIME_COMPILER_SANITIZED
#endif
#endif

namespace pace
{
#if defined(PACE_SANITIZED) || defined(__SANITIZE_ADDRESS__) || defined(PACE_RUNTIME_COMPILER_SANITIZED)
constexpr bool frame_pool_enabled = false;
#else
constexpr bool frame_pool_enabled = true;
#endif
} // namespace pace

#undef PACE_RUNTIME_COMPILER_SANITIZED
