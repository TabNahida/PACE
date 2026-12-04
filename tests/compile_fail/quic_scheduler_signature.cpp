// A QUIC multipath scheduler with a named member instead of operator().
// expect: QUIC scheduler: needs an operator()(std::span<const sched::path_candidate>)
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct first_path
{
#ifdef PACE_FIXED
    std::uint32_t operator()(std::span<const quic::sched::path_candidate> paths) const
    {
        return paths.front().id;
    }
#else
    std::uint32_t pick(std::span<const quic::sched::path_candidate> paths) const
    {
        return paths.front().id;
    }
#endif
};

struct policies : quic::default_policies
{
    using scheduler = first_path;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_connection<policies> connection(io, config);
}
