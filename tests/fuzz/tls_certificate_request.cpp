#include "tls/authentication.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (!size)
    {
        return 0;
    }
    try
    {
        pace::tls::wire::reader request({reinterpret_cast<const std::byte*>(data) + 1, size - 1});
        if (data[0] & 1)
        {
            (void)pace::tls::wire::read_certificate_request13(request);
        }
        else
        {
            (void)pace::tls::wire::read_certificate_request12(request);
        }
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
