#include <pace/net/buffer.hpp>
#include <pace/proxy/protocol.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
    try
    {
        (void)frame_size(phase::selection, input);
        (void)select_method(input, pace::as_bytes(std::string_view("\2\1\0", 3)));
    }
    catch (const std::system_error&)
    {
    }
    catch (const std::length_error&)
    {
    }
    return 0;
}
