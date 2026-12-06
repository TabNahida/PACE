#include "http2/hpack.hpp"

#include <cstdint>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http2::hpack decoder;
    const std::string_view block{reinterpret_cast<const char*>(data), size};
    pace::http2::hpack_field_block views;
    const bool borrowed = decoder.decode_views(block, 16384, 16384, 100, views);
    const auto decoded = decoder.decode(block, 16384, 16384, 100);
    if (borrowed)
    {
        if (decoded.error != pace::http2::hpack_error::none || views.list_size != decoded.list_size
            || views.count != decoded.fields.size())
        {
            std::abort();
        }
        for (std::size_t i = 0; i < views.count; ++i)
        {
            if (views.entries[i].name != decoded.fields[i].name || views.entries[i].value != decoded.fields[i].value
                || decoded.fields[i].never_index)
            {
                std::abort();
            }
        }
    }
    return 0;
}
