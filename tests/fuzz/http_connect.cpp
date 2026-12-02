#include "proxy/http_connect.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size > 16384)
    {
        return 0;
    }
    try
    {
        (void)pace::proxy::connect_status(std::string_view(reinterpret_cast<const char*>(data), size));
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
