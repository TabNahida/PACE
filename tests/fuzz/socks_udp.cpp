#include <pace/proxy/protocol.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    try
    {
        auto fragment = decode_udp(input);
        (void)encode_udp(fragment.target, fragment.data);
    }
    catch (const std::system_error&)
    {
    }
    catch (const std::length_error&)
    {
    }
    return 0;
}
