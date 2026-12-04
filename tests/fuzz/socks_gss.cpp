#include <pace/net/buffer.hpp>
#include <pace/proxy/protocol.hpp>
#include "proxy/gss_token.hpp"

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    using namespace pace::proxy::socks5::wire;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    try
    {
        for (std::size_t offset = 0; offset < input.size();)
        {
            auto remaining = input.substr(offset);
            auto size = frame_size(phase::gss, pace::as_bytes(remaining));
            if (size > remaining.size())
            {
                break;
            }
            if (size >= 4 && remaining[1] == 3)
            {
                (void)gss_token_sequence(remaining.substr(4, size - 4));
            }
            offset += size;
        }
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
