#include <pace/quic/congestion.hpp>

namespace pace::quic::cc
{
void new_reno::on_ack(const sample& e)
{
    rtt_ = e.rtt;
    if (e.sent <= recovery_ || e.application_limited)
    {
        return;
    }
    window_ += window_ < threshold_ ? static_cast<double>(e.bytes) : mss * static_cast<double>(e.bytes) / window_;
}

void new_reno::on_loss(const sample& e)
{
    if (e.sent > recovery_)
    {
        recovery_ = e.now;
        window_ = std::max<double>(2 * mss, window_ / 2);
        threshold_ = window_;
    }
}

void detail::window_controller::collapse_window()
{
    window_ = 2 * mss;
}

std::uint64_t detail::window_controller::pacing_rate() const
{
    const auto rate = window_ * 1.25e6 / static_cast<double>(std::max<std::int64_t>(1, rtt_.count()));
    return rate >= static_cast<double>(UINT64_MAX) ? UINT64_MAX : static_cast<std::uint64_t>(rate);
}

void cubic::on_packet_sent(const sample& e)
{
    // Small replies can keep a connection alive without validating its
    // previous bulk window. Give transient request gaps the same ten-second
    // freshness horizon as the BBR path estimate. Restart only on a drained path.
    using namespace std::chrono_literals;
    constexpr auto initial = 10 * mss;
    if (e.in_flight == e.bytes && window_ > initial && last_busy_ != clock::time_point{}
        && e.now - last_busy_ >= std::max<std::chrono::microseconds>(10s, 3 * rtt_))
    {
        threshold_ = std::max<double>(initial, window_ / 2);
        window_ = initial;
        maximum_ = 0;
        epoch_ = {};
        start_ = {};
        last_busy_ = e.now;
    }
    if (static_cast<double>(e.in_flight) >= window_ / 2)
    {
        last_busy_ = e.now;
    }
}

void cubic::on_loss(const sample& e)
{
    if (e.sent <= recovery_)
    {
        return;
    }
    recovery_ = e.now;
    maximum_ = window_ < maximum_ ? 0.85 * window_ : window_;
    // The sender checks packet sizes against byte credit. Two base MTUs
    // can fit only one full packet after path MTU discovery.
    window_ = std::min(window_, std::max(2 * segment_, 0.7 * window_));
    threshold_ = window_;
    epoch_ = {};
}

void cubic::on_persistent_congestion(const sample&)
{
    collapse_window();
    epoch_ = {};
    maximum_ = 0;
    start_ = {};
    last_busy_ = {};
    segment_ = mss;
}

// A rising round minimum is a much stronger queue signal than one delayed
// ACK. Probe at a quarter of normal growth first, so transient jitter can
// return to slow start without a loss or a reduction of the current window.
void cubic::grow_startup(const sample& e)
{
    using namespace std::chrono_literals;
    auto& s = start_;
    if (e.delivered_at_send >= s.delivered)
    {
        if (s.baseline != 0us)
        {
            threshold_ = window_;
            return;
        }
        s.previous = s.minimum;
        s.minimum = std::chrono::microseconds::max();
        s.delivered = e.delivered;
        s.samples = 0;
    }
    // One compressed ACK can settle an entire flight. Reusing its RTT for
    // every packet could end slow start on a single delayed observation.
    if (e.fresh_rtt)
    {
        s.minimum = std::min(s.minimum, e.latest_rtt);
        ++s.samples;
    }
    if (e.fresh_rtt && s.samples >= 8)
    {
        if (s.baseline != 0us)
        {
            if (s.minimum < s.baseline)
            {
                s.baseline = {};
            }
        }
        else if (s.minimum > s.previous && s.minimum - s.previous >= std::clamp(s.previous / 8, 4000us, 16000us))
        {
            s.baseline = s.minimum;
        }
    }
    window_ += static_cast<double>(e.bytes) / (s.baseline != 0us ? 4 : 1);
}

void cubic::on_ack(const sample& e)
{
    rtt_ = e.rtt;
    if (e.sent <= recovery_)
    {
        return;
    }
    // Once a sustained queue ended slow start, don't let elapsed time
    // accelerate CUBIC while the smoothed RTT is more than twice the
    // pre-queue minimum. Keep Reno growth and recovery to the old peak.
    const bool queued = start_.baseline != std::chrono::microseconds{} && window_ >= maximum_
                        && e.rtt - start_.previous > std::max(start_.previous, std::chrono::microseconds{50000});
    const bool limited =
        e.application_limited || (window_ >= threshold_ && static_cast<double>(e.in_flight + e.bytes) < window_ / 2);
    if (limited || queued)
    {
        if (epoch_ != clock::time_point{} && last_ack_ != clock::time_point{})
        {
            epoch_ += e.now - last_ack_;
        }
        if (limited)
        {
            last_ack_ = e.now;
            return;
        }
    }
    last_ack_ = e.now;
    if (window_ < threshold_)
    {
        grow_startup(e);
        return;
    }
    // Use the size of an acknowledged datagram for the epoch. Small
    // control frames and jumbo probes must not change the growth scale.
    if (epoch_ == clock::time_point{})
    {
        segment_ = static_cast<double>(std::clamp<std::uint64_t>(e.bytes, mss, 1472));
        epoch_ = e.now;
        reno_window_ = window_;
        origin_ = std::max(window_, maximum_);
        k_ = std::cbrt((origin_ - window_) / (0.4 * segment_));
    }
    const auto t = std::chrono::duration<double>(e.now - epoch_ + e.rtt).count() - k_;
    const auto target = std::clamp(origin_ + 0.4 * segment_ * t * t * t, window_, 1.5 * window_);
    reno_window_ +=
        (reno_window_ < maximum_ ? 3.0 * 0.3 / 1.7 : 1.0) * segment_ * static_cast<double>(e.bytes) / window_;
    window_ = std::max(reno_window_, window_ + (target - window_) * static_cast<double>(e.bytes) / window_);
}

namespace
{
constexpr double high_gain = 2.885;
constexpr std::array<double, 8> cycle_gain{1.25, 0.75, 1, 1, 1, 1, 1, 1};
} // namespace

double bbr_v1::gain() const
{
    switch (mode_)
    {
        case mode::startup:
            return high_gain;
        case mode::drain:
            return 1 / high_gain;
        case mode::probe_bw:
            return cycle_gain[cycle_];
        default:
            return 1;
    }
}

std::uint64_t bbr_v1::pacing_rate() const
{
    auto rate = bandwidth_[peak_round_];
    if (mode_ == mode::startup)
    {
        // Sparse control traffic must not pace the next flight below the initial
        // window per RTT. The actual congestion window still bounds that flight.
        const auto initial = std::min<std::uint64_t>(window_, 12000);
        rate = std::max(rate, initial * 1'000'000 / static_cast<std::uint64_t>(min_rtt_.count()));
    }
    return static_cast<std::uint64_t>(gain() * static_cast<double>(rate ? rate : 36036));
}

void bbr_v1::on_packet_sent(const sample& e)
{
    last_sent_ = e.now;
}

void bbr_v1::on_loss(const sample& e)
{
    cycle_loss_ = true;
    if (!conservation_)
    {
        // Bound packet conservation to the flight that entered recovery.
        // A later loss cannot move that boundary ahead of every ACK.
        recovery_end_ = std::max(last_sent_, e.sent);
        recovery_window_ = window_;
        // The core already removed this packet from bytes in flight.
        window_ = std::max<std::uint64_t>(4800, e.in_flight);
        conservation_ = true;
    }
    else
    {
        window_ = std::max<std::uint64_t>(4800, window_ - std::min(window_, e.bytes));
    }
}

void bbr_v1::on_persistent_congestion(const sample&)
{
    // Also the window that leaving probe_rtt restores, so that the collapse outlasts a probe_rtt in progress.
    prior_window_ = recovery_window_ = window_ = 4800;
}

void bbr_v1::on_ack(const sample& e)
{
    const bool new_round = e.delivered_at_send >= next_round_;
    if (new_round)
    {
        next_round_ = e.delivered;
        bandwidth_round_pending_ = true;
    }
    const auto previous = bandwidth_[peak_round_];
    if (!e.application_limited || e.delivery_rate >= previous)
    {
        // A lower application-limited sample says nothing about path capacity.
        // Age the filter once on the first usable ACK, even if it arrives mid-round.
        if (bandwidth_round_pending_)
        {
            round_ = (round_ + 1) % bandwidth_.size();
            bandwidth_[round_] = e.delivery_rate;
            bandwidth_round_pending_ = false;
            // Only overwriting the winning round with a lower sample
            // can invalidate the maximum. Later ACKs can only raise it.
            if (round_ == peak_round_ && e.delivery_rate < previous)
            {
                const auto peak = std::max_element(bandwidth_.begin(), bandwidth_.end()) - bandwidth_.begin();
                peak_round_ = static_cast<std::uint8_t>(peak);
            }
        }
        else
        {
            auto& current = bandwidth_[round_];
            current = std::max(current, e.delivery_rate);
        }
        if (e.delivery_rate >= previous)
        {
            peak_round_ = static_cast<std::uint8_t>(round_);
        }
    }
    const auto rate = bandwidth_[peak_round_];
    const bool expired = min_stamp_ != clock::time_point{} && e.now - min_stamp_ > std::chrono::seconds(10);
    if (expired || min_stamp_ == clock::time_point{} || e.latest_rtt <= min_rtt_)
    {
        min_rtt_ = std::max(std::chrono::microseconds(1), e.latest_rtt);
        min_stamp_ = e.now;
    }
    const auto bdp =
        static_cast<std::uint64_t>(static_cast<double>(rate) * std::chrono::duration<double>(min_rtt_).count());
    // Several small packets can be queued even when the application has not
    // offered enough data to probe a minimum window. Still learn their rates.
    const bool probing = e.in_flight + e.bytes >= 4800 || e.delivered - e.delivered_at_send >= 4800;
    if (mode_ == mode::startup && new_round && !e.application_limited && probing)
    {
        if (static_cast<double>(rate) >= 1.25 * static_cast<double>(full_bandwidth_))
        {
            full_bandwidth_ = rate;
            stagnant_ = 0;
        }
        else if (++stagnant_ >= 3)
        {
            mode_ = mode::drain;
        }
    }
    if (mode_ == mode::drain && e.in_flight <= std::max<std::uint64_t>(bdp, 4800))
    {
        mode_ = mode::probe_bw;
        phase_start_ = e.now;
    }
    const bool full_phase = e.now - phase_start_ >= min_rtt_;
    const bool advance = cycle_ == 0   ? full_phase && (cycle_loss_ || e.in_flight + e.bytes >= bdp + bdp / 4)
                         : cycle_ == 1 ? full_phase || e.in_flight <= bdp
                                       : full_phase;
    if (mode_ == mode::probe_bw && advance)
    {
        cycle_ = (cycle_ + 1) % cycle_gain.size();
        cycle_loss_ = false;
        phase_start_ = e.now;
    }
    if (expired && mode_ != mode::probe_rtt)
    {
        prior_window_ = window_;
        mode_ = mode::probe_rtt;
        probe_end_ = {};
    }
    if (mode_ == mode::probe_rtt)
    {
        window_ = 4800;
        if (e.in_flight <= 4800 && probe_end_ == clock::time_point{})
        {
            probe_end_ = e.now + std::chrono::milliseconds(200);
            probe_round_ = false;
        }
        else if (probe_end_ != clock::time_point{})
        {
            probe_round_ |= new_round;
            if (e.now >= probe_end_ && probe_round_)
            {
                mode_ = stagnant_ >= 3 ? mode::probe_bw : mode::startup;
                window_ = prior_window_;
                min_stamp_ = e.now;
            }
        }
        return;
    }
    if (conservation_)
    {
        if (e.sent <= recovery_end_)
        {
            window_ = std::max(window_, e.in_flight + e.bytes);
            return;
        }
        window_ = std::max(window_, recovery_window_);
        conservation_ = false;
    }
    window_ = mode_ == mode::startup
                  ? window_ + e.bytes
                  : std::clamp<std::uint64_t>(window_ + e.bytes, 4800, std::max<std::uint64_t>(4800, 2 * bdp + 3600));
}
} // namespace pace::quic::cc
