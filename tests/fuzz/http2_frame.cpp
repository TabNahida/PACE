#include "http2/frame.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    std::string_view bytes(reinterpret_cast<const char*>(data), size);
    while (const auto head = pace::http2::wire::read_frame_header(bytes))
    {
        const auto frame_size = pace::http2::wire::frame_header_size + head->length;
        if (frame_size > bytes.size())
        {
            break;
        }
        bytes.remove_prefix(frame_size);
    }
    return 0;
}
