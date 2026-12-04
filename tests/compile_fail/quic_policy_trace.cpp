// The packet hook of a QUIC policy set under its old name.
// expect: QUIC policies: the member `trace` is now `tracer`
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct counting
{
    void packet(bool, std::size_t)
    {
    }
};

struct policies : quic::default_policies
{
#ifdef PACE_FIXED
    using tracer = counting;
#else
    using trace = counting;
#endif
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_connection<policies> connection(io, config);
}
