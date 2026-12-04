// A QUIC congestion controller without pacing_rate().
// expect: QUIC congestion_control: needs a member std::uint64_t pacing_rate() const
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct fixed_window
{
    void on_packet_sent(const quic::cc::sample&)
    {
    }

    void on_ack(const quic::cc::sample&)
    {
    }

    void on_loss(const quic::cc::sample&)
    {
    }

    void on_persistent_congestion(const quic::cc::sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return 64 * 1200;
    }
#ifdef PACE_FIXED
    std::uint64_t pacing_rate() const
    {
        return 0;
    }
#endif
};

struct policies : quic::default_policies
{
    using congestion_control = fixed_window;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_listener<policies> listener(io, {"127.0.0.1", 0}, config);
}
