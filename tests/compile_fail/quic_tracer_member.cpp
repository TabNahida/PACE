// A QUIC packet tracer whose hook has the wrong name.
// expect: QUIC tracer: needs a member packet(bool outgoing, std::size_t size)
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct counter
{
    std::size_t bytes = 0;
#ifdef PACE_FIXED
    void packet(bool, std::size_t size)
    {
        bytes += size;
    }
#else
    void datagram(bool, std::size_t size)
    {
        bytes += size;
    }
#endif
};

struct policies : quic::default_policies
{
    using tracer = counter;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_connection<policies> connection(io, config);
}
