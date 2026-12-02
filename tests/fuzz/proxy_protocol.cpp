#include <pace/net/proxy_protocol.hpp>

#include <cstddef>
#include <cstdint>
#include <stdexcept>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    try
    {
        const auto bytes = std::string_view(reinterpret_cast<const char*>(data), size);
        if (const auto result = pace::proxy_protocol::parse(bytes))
        {
            const auto wire = pace::proxy_protocol::encode(result->value);
            (void)pace::proxy_protocol::parse(wire);
        }
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
