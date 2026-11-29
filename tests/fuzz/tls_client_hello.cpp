#include <pace/tls/client_hello.hpp>

#include <stdexcept>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    try
    {
        auto input = std::string_view(reinterpret_cast<const char*>(data), size);
        (void)pace::tls::parse_client_hello(input);
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
