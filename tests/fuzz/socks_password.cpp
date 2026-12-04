#include <pace/net/buffer.hpp>
#include <pace/proxy/protocol.hpp>

#include <algorithm>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    using namespace pace::proxy::socks5::wire;
    std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
    try
    {
        auto login = decode_credentials(input);
        if (!std::ranges::equal(encode_credentials(login), input))
        {
            std::abort();
        }
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
