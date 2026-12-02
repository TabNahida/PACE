#include <pace/proxy/protocol.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    try
    {
        (void)frame_size(phase::selection, input);
        (void)select_method(input, std::string{2, 1, 0});
    }
    catch (const std::system_error&)
    {
    }
    catch (const std::length_error&)
    {
    }
    return 0;
}
