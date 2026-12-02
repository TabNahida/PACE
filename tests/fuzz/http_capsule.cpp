#include "http/capsule.hpp"

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::http;
    std::string_view bytes(reinterpret_cast<const char*>(data), size);
    capsule_parser parser;
    try
    {
        while (!bytes.empty())
        {
            const auto count = std::min(bytes.size(), std::size_t{1} + (static_cast<unsigned char>(bytes[0]) & 31U));
            parser.feed(
                bytes.substr(0, count),
                [](std::uint64_t, std::string value)
                {
                    if (value.size() > capsule_payload_limit)
                    {
                        std::abort();
                    }
                }
            );
            bytes.remove_prefix(count);
        }
        parser.finish();
    }
    catch (const protocol_error&)
    {
        return 0;
    }
    return 0;
}
