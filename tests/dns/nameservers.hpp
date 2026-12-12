#pragma once

#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>

#include <cstdint>
#include <random>
#include <system_error>
#include <utility>

namespace pace::test
{
// A TCP ephemeral port can fall in a whole range excluded for UDP on Windows.
// After a collision, sample independent unprivileged ports for the pair.
inline std::pair<pace::tcp::listener, pace::udp::socket> bind_nameservers(pace::io_context& io)
{
    std::uint16_t port = 0;
    for (unsigned attempt = 0;; ++attempt)
    {
        try
        {
            pace::tcp::listener tcp(io, {"127.0.0.1", port});
            pace::udp::socket udp(io, {"127.0.0.1", tcp.local_endpoint().port});
            return {std::move(tcp), std::move(udp)};
        }
        catch (const std::system_error& error)
        {
            bool collision = error.code() == std::errc::address_in_use;
#ifdef _WIN32
            collision = collision
                        || (error.code().category() == std::system_category()
                            && (error.code().value() == WSAEADDRINUSE || error.code().value() == WSAEACCES));
#endif
            if (!collision || attempt == 63)
            {
                throw;
            }
            std::random_device random;
            port = static_cast<std::uint16_t>(std::uniform_int_distribution<unsigned>(1024, 65535)(random));
        }
    }
}
} // namespace pace::test
