#include <pace/tls/client_hello.hpp>

#include <stdexcept>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    try
    {
        const std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
        (void)pace::tls::parse_client_hello(input);
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
