// A QUIC datagram transform that cannot decode.
// expect: QUIC packet_transform: needs a member bool decode(std::vector<std::byte>&)
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct xor_mask
{
    bool encode(std::vector<std::byte>&)
    {
        return true;
    }
#ifdef PACE_FIXED
    bool decode(std::vector<std::byte>&)
    {
        return true;
    }
#endif
};

struct policies : quic::default_policies
{
    using packet_transform = xor_mask;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_connection<policies> connection(io, config);
}
