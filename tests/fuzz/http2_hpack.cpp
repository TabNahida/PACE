#include "http2/hpack.hpp"

#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http2::hpack decoder;
    (void)decoder.decode({reinterpret_cast<const char*>(data), size}, 16384, 16384, 100);
    return 0;
}
