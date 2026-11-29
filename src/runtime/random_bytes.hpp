#pragma once
#include <pace/runtime/platform.hpp>

#include <cerrno>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <system_error>
#if defined(_WIN32)
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#else
#include <cstdlib>
#endif
#endif

namespace pace
{
#ifndef _WIN32
namespace random_detail
{
template <class Read>
int read_fully(std::span<unsigned char>& bytes, Read read)
{
    while (!bytes.empty())
    {
        const auto count = read(bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            return count == 0 ? EIO : errno;
        }
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
    return 0;
}

template <class GetRandom>
void system_bytes(std::span<unsigned char> bytes, GetRandom get_random)
{
    const auto error = read_fully(bytes, [&](auto* output, auto size) { return get_random(output, size, 0); });
    if (!error)
    {
        return;
    }
    if (error != ENOSYS && error != EPERM)
    {
        throw std::system_error(error, std::generic_category(), "getrandom");
    }
    int fd;
    do
    {
        fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0)
    {
        throw std::system_error(errno, std::generic_category(), "open /dev/urandom");
    }
    const auto read_error = read_fully(bytes, [fd](auto* output, auto size) { return ::read(fd, output, size); });
    ::close(fd);
    if (read_error)
    {
        throw std::system_error(read_error, std::generic_category(), "read /dev/urandom");
    }
}
} // namespace random_detail
#endif

inline void random_bytes(std::span<unsigned char> bytes)
{
#if defined(_WIN32)
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    {
        throw std::runtime_error("secure random generation failed");
    }
#elif defined(__linux__)
    random_detail::system_bytes(bytes, ::getrandom);
#else
    ::arc4random_buf(bytes.data(), bytes.size());
#endif
}

} // namespace pace
