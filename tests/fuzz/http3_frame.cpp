#include "http3/frame.hpp"

#include <cstddef>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::http3::wire;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    frame_header header;
    while (read_frame_header(input, header))
    {
        if (header.length > input.size())
        {
            break;
        }
        const auto payload = input.substr(0, static_cast<std::size_t>(header.length));
        std::string framed;
        append_frame(framed, header.type, payload);
        auto check = std::string_view(framed);
        frame_header roundtrip;
        if (!read_frame_header(check, roundtrip) || roundtrip.type != header.type || check != payload)
        {
            std::abort();
        }
        input.remove_prefix(payload.size());
    }
    return 0;
}
