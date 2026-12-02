#include "dns_encrypted/framing.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <system_error>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::dns;
    const std::string_view input(reinterpret_cast<const char*>(data), size);
    const auto query = wire::encrypted_question(wire::encode("pace.test.", record_type::a, false));
    try
    {
        (void)encrypted_reply(input, query, false);
    }
    catch (const std::system_error&)
    {
    }
    try
    {
        const auto length = doq_size(input.substr(0, 2));
        if (input.size() == length + 2)
        {
            (void)doq_reply(input.substr(2), query, false);
        }
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
