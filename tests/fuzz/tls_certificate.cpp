#include "tls/authentication.hpp"

#include <stdexcept>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::crypto;
    try
    {
        pace::tls::wire::reader input({data, size});
        certificate_chain chain;
        buffer staple;
        pace::tls::wire::read_certificate_message(input, {true, true, true, true}, chain, staple);
        if (!chain.empty())
        {
            trust_store roots(false);
            roots.verify_server(chain, "localhost", staple);
        }
    }
    catch (const std::runtime_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
    try
    {
        trust_store trust(false);
        trust.verify_server({buffer(data, data + size)}, "localhost");
    }
    catch (const std::runtime_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
