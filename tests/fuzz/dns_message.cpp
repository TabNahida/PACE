#include "dns/wire.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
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
            // An empty opaque value still needs a non-null accessor.
            const bool typed = record.as_address() || record.as_name() || record.as_txt() || record.as_mx()
                               || record.as_srv() || record.as_service_binding() || record.as_ns() || record.as_soa()
                               || record.as_caa() || record.as_tlsa();
            if (typed == (record.as_raw() != nullptr))
            {
                std::abort();
            }
            if (const auto* ns = record.as_ns())
            {
                wire::validate_name(ns->target);
            }
            if (const auto* soa = record.as_soa())
            {
                wire::validate_name(soa->mname);
                wire::validate_name(soa->rname);
            }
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
