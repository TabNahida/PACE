#include <pace/net/buffer.hpp>
#include <pace/proxy/protocol.hpp>

#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::proxy;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    try
    {
        reassembler queue(2048);
        auto now = reassembler::clock::time_point{};
        while (input.size() >= 3)
        {
            auto seq = static_cast<std::uint8_t>(input[0]);
            now += std::chrono::seconds(static_cast<unsigned char>(input[1]) % 7);
            auto len = static_cast<unsigned char>(input[2]);
            input.remove_prefix(3);
            if (len > input.size())
            {
                break;
            }
            auto complete = queue.push({{"127.0.0.1", 53}, seq, pace::as_bytes(input.substr(0, len))}, now);
            if (complete && complete->data.size() > 2048)
            {
                std::abort();
            }
            input.remove_prefix(len);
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
