// A QUIC path policy written from scratch that leaves out one hook of path::standard.
// expect: QUIC path_control: needs a member bool abandon_after_pto(std::uint32_t path_id, unsigned consecutive)
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;
namespace udp = pace::udp;

struct loopback_only
{
    bool accept(const udp::endpoint&, const udp::endpoint& remote) const
    {
        return remote.address == "127.0.0.1";
    }

    bool initially_backup(std::uint32_t, const udp::endpoint&, const udp::endpoint&) const
    {
        return false;
    }
#ifdef PACE_FIXED
    bool abandon_after_pto(std::uint32_t, unsigned consecutive) const
    {
        return consecutive >= 3;
    }
#endif
};

struct policies : quic::default_policies
{
    using path_control = loopback_only;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_connection<policies> connection(io, config);
}
