#include "dns/wire.hpp"

#include <system_error>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    try
    {
        (void)pace::dns::wire::decode({reinterpret_cast<const char*>(data), size});
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
