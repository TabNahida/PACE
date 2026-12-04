// A QUIC policy set written from scratch that leaves out a member type.
// expect: QUIC policies: missing member type `tracer`
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct policies
{
    using congestion_control = quic::cc::new_reno;
    using packet_transform = quic::transform::identity;
    using packet_io = quic::io::udp_socket;
    using connection_id = quic::cid::random;
    using path_control = quic::path::standard;
    using scheduler = quic::sched::min_rtt;
#ifdef PACE_FIXED
    using tracer = quic::trace::none;
#endif
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_connection<policies> connection(io, config);
}
