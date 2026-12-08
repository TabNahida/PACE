#include <pace/quic/load_balancer.hpp>
#include "quic/native/frames.hpp"

#include <cstdlib>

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
            // Each typed frame encodes to bytes that decode to the same frame.
            const auto encoded = encode(read_frame(r, kind::application));
            reader again{encoded};
            if (encode(read_frame(again, kind::application)) != encoded || !again.rest.empty())
            {
                std::abort();
            }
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
        pace::quic::cid::lb_config({.rotation = 0, .server_id_size = 3, .nonce_size = 4}),
        pace::quic::cid::lb_config(
            {.rotation = 1, .server_id_size = 3, .nonce_size = 4, .key = buffer(16), .encode_length = false}
        ),
        pace::quic::cid::lb_config(
            {.rotation = 2, .server_id_size = 8, .nonce_size = 8, .key = buffer(16), .encode_length = false}
        )
    };
    for (const auto& config : routing)
    {
        (void)config.decode(data);
    }
    return 0;
}
