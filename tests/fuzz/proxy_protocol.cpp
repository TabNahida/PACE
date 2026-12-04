#include <pace/net/proxy_protocol.hpp>
#include "net/edge_protocol.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    try
    {
        const auto bytes = std::string_view(reinterpret_cast<const char*>(data), size);
        if (const auto result = pace::proxy_protocol::parse(pace::as_bytes(bytes)))
        {
            const auto application = bytes.substr(result->consumed);
            using pace::net::classify_edge_protocol;
            using pace::net::edge_protocol;
            const auto full = classify_edge_protocol(application);
            const auto limit = std::min(application.size(), pace::http2::wire::client_preface.size());
            for (std::size_t size = 1; size <= limit; ++size)
            {
                const auto partial = classify_edge_protocol(application.substr(0, size));
                if (partial != edge_protocol::incomplete && partial != full)
                {
                    std::abort();
                }
            }
            const auto wire = pace::proxy_protocol::encode(result->value);
            (void)pace::proxy_protocol::parse(wire);
        }
    }
    catch (const std::system_error&)
    {
    }
    catch (const std::invalid_argument&)
    {
    }
    return 0;
}
