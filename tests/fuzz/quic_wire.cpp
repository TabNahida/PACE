#include <pace/quic/load_balancer.hpp>
#include "quic/native/wire.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* input, std::size_t size)
{
    using namespace pace::quic::wire;
    const bytes data(reinterpret_cast<const std::byte*>(input), size);
    try
    {
        (void)inspect(data, 8);
    }
    catch (const error&)
    {
    }
    try
    {
        reader r{data};
        while (!r.rest.empty())
        {
            (void)read_frame(r, kind::application);
        }
    }
    catch (const error&)
    {
    }
    try
    {
        (void)parameters::decode(data, true);
    }
    catch (const error&)
    {
    }
    static const std::array<pace::quic::cid::lb_config, 3> routing{
        pace::quic::cid::lb_config(0, 3, 4),
        pace::quic::cid::lb_config(1, 3, 4, buffer(16), false),
        pace::quic::cid::lb_config(2, 8, 8, buffer(16), false)
    };
    for (const auto& config : routing)
    {
        (void)config.decode(data);
    }
    return 0;
}
