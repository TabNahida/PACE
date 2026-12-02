#include "http3/qpack.hpp"

#include <algorithm>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (!size)
    {
        return 0;
    }
    pace::http3::qpack codec(4096);
    const auto length = std::min<std::size_t>(data[0], size - 1);
    std::string_view instructions(reinterpret_cast<const char*>(data + 1), length);
    std::string_view fields(reinterpret_cast<const char*>(data + length + 1), size - length - 1);
    try
    {
        while (codec.read_encoder(instructions))
        {
        }
        const auto prefix = codec.read_prefix(fields);
        if (prefix.required <= codec.insert_count())
        {
            (void)codec.decode(fields, prefix, 16384, 100);
        }
    }
    catch (const pace::http3::qpack::error&)
    {
    }
    return 0;
}
