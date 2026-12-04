#include <pace/net/buffer.hpp>
#include <pace/proxy/protocol.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
    try
    {
        (void)frame_size(phase::response, input);
        auto req = decode_request(input);
        auto again = decode_request(encode_request(req.cmd, req.target));
        if (again.target != req.target || again.cmd != req.cmd)
        {
            std::abort();
        }
    }
    catch (const std::system_error&)
    {
    }
    catch (const std::length_error&)
    {
    }
    return 0;
}
