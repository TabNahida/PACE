#include "dns/wire.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <system_error>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::dns;
    const std::string_view input(reinterpret_cast<const char*>(data), size);
    try
    {
        (void)wire::encode(input, record_type::a, false);
    }
    catch (const std::invalid_argument&)
    {
    }
    try
    {
        const auto message = wire::decode(input);
        (void)wire::encode(message.name, message.type, false);
        for (const auto& record : message.records)
        {
            if (const auto* binding = record.as_service_binding())
            {
                (void)binding->alpn();
                (void)binding->port();
                (void)binding->ipv4hint();
                (void)binding->ipv6hint();
                (void)binding->ech();
            }
        }
    }
    catch (const std::system_error&)
    {
    }
    return 0;
}
