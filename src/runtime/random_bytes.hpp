#pragma once
#include <pace/runtime/platform.hpp>

#include <cerrno>
#include <span>
#include <stdexcept>
#if defined(_WIN32)
#include <bcrypt.h>
#elif defined(__linux__)
#include <sys/random.h>
#else
#include <cstdlib>
#endif

namespace pace
{
inline void random_bytes(std::span<unsigned char> bytes)
{
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        throw std::runtime_error("secure random generation failed");
    }
#elif defined(__linux__)
    while (!bytes.empty())
    {
        const auto count = ::getrandom(bytes.data(), bytes.size(), 0);
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            throw std::system_error(errno, std::generic_category(), "getrandom");
        }
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
#else
    ::arc4random_buf(bytes.data(), bytes.size());
#endif
}

} // namespace pace
