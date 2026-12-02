#include <pace/proxy/protocol.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    try
    {
        for (std::size_t offset = 0; offset < input.size();)
        {
            auto remaining = input.substr(offset);
            auto size = frame_size(phase::gss, remaining);
            if (size > remaining.size())
            {
                break;
            }
            offset += size;
        }
    }
    catch (const std::system_error&)
    {
    }
    catch (const std::length_error&)
    {
    }
    return 0;
}
