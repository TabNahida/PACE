#pragma once
#ifdef PACE_HAS_QUIC
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>
#include <variant>

namespace pace::quic::cc
{
using clock = std::chrono::steady_clock;

/// One congestion event on a path. Every event sets `now`, `sent`, `bytes` and `in_flight`; only acknowledgments
/// (on_ack) set the delivery and RTT fields, which otherwise keep their defaults.
struct sample
{
    /// When the event happened.
    clock::time_point now{};
    /// When the packet concerned was sent; for an ECN or persistent-congestion event, the newest such packet.
    clock::time_point sent{};
    /// The packet's size in bytes; 0 for ECN and persistent-congestion events.
    std::uint64_t bytes{};
    /// Bytes in flight on the path after the event.
    std::uint64_t in_flight{};
    /// Acknowledgments: total bytes the path has delivered, including this packet.
    std::uint64_t delivered{};
    /// Acknowledgments: `delivered` when this packet was sent.
    std::uint64_t delivered_at_send{};
    /// Acknowledgments: bytes per second delivered while this packet was in flight.
    std::uint64_t delivery_rate{};
    /// Acknowledgments: the smoothed and the latest RTT. Other events carry 333 ms, the RFC 9002 initial RTT.
    std::chrono::microseconds rtt{333000}, latest_rtt{333000};
    /// Acknowledgments and on_ecn_ce: validated ECT(0), ECT(1) and CE counts relative to the path's baseline.
    std::array<std::uint64_t, 3> ecn{};
    /// Acknowledgments: whether the sender was application-limited when this packet was sent.
    bool application_limited{};
    /// On ACK, only the packet that supplied a new RTT measurement sets this.
    /// Defaults to true for controllers driven by individual samples.
    bool fresh_rtt = true;
};

/// A congestion controller, as Policies::congestion_control. One controller is default-constructed per path, and all
/// calls run on the connection's context. congestion_window() is in bytes and pacing_rate() in bytes per second.
/// Optional members, checked when present:
/// - `void on_ecn_ce(const sample&)`: an ECN congestion signal; without it, on_loss is called instead.
/// - `void reset_path()`: the path's peer address changed; without it, the controller is replaced by a fresh one.
/// - `std::string_view state_name(clock::time_point sent) const`: the state name qlog records for a packet.
template <class Controller>
concept controller =
    std::default_initializable<Controller> && requires(Controller c, const Controller view, const sample& event) {
        c.on_packet_sent(event);
        c.on_ack(event);
        c.on_loss(event);
        c.on_persistent_congestion(event);
        { view.congestion_window() } -> std::convertible_to<std::uint64_t>;
        { view.pacing_rate() } -> std::convertible_to<std::uint64_t>;
    };

namespace detail
{
// The shared window logic of new_reno and cubic.
class window_controller
{
public:
    static constexpr std::uint64_t mss = 1200;

    [[nodiscard]] std::uint64_t congestion_window() const
    {
        return static_cast<std::uint64_t>(window_);
    }

    [[nodiscard]] std::string_view state_name(clock::time_point sent) const
    {
        if (recovery_ != clock::time_point{} && sent <= recovery_)
        {
            return "recovery";
        }
        return window_ < threshold_ ? "slow_start" : "congestion_avoidance";
    }

    // Bytes per second.
    [[nodiscard]] std::uint64_t pacing_rate() const;

protected:
    void collapse_window();
    double window_ = 10 * mss, threshold_ = std::numeric_limits<double>::max();
    clock::time_point recovery_{};
    std::chrono::microseconds rtt_{333000};
};

} // namespace detail

/// NewReno (RFC 9002 section 7).
class new_reno : public detail::window_controller
{
public:
    void on_packet_sent(const sample&)
    {
    }

    void on_persistent_congestion(const sample&)
    {
        collapse_window();
    }

    void on_ack(const sample&);
    void on_loss(const sample&);
};

/// CUBIC (RFC 9438).
class cubic : public detail::window_controller
{
public:
    void on_packet_sent(const sample&);
    void on_ack(const sample&);
    void on_loss(const sample&);
    void on_persistent_congestion(const sample&);

private:
    // Track minimum RTT over packet-timed rounds during slow start.
    struct startup
    {
        std::uint64_t delivered{};
        std::chrono::microseconds minimum = std::chrono::microseconds::max();
        std::chrono::microseconds previous = std::chrono::microseconds::max();
        std::chrono::microseconds baseline{};
        unsigned samples{};
    } start_;

    void grow_startup(const sample&);
    double maximum_{}, origin_{}, reno_window_{}, k_{}, segment_ = mss;
    clock::time_point epoch_{}, last_ack_{}, last_busy_{};
};

/// BBR version 1.
class bbr_v1
{
public:
    void on_packet_sent(const sample&);
    void on_ack(const sample&);
    void on_loss(const sample&);
    void on_persistent_congestion(const sample&);

    [[nodiscard]] std::uint64_t congestion_window() const
    {
        return window_;
    }

    [[nodiscard]] std::uint64_t pacing_rate() const;

    [[nodiscard]] std::string_view state_name(clock::time_point) const
    {
        constexpr std::array names{"startup", "drain", "probe_bw", "probe_rtt"};
        return names[static_cast<unsigned>(mode_)];
    }

private:
    enum class mode
    {
        startup,
        drain,
        probe_bw,
        probe_rtt
    };
    mode mode_ = mode::startup;
    std::uint8_t peak_round_{};
    std::array<std::uint64_t, 10> bandwidth_{};
    std::size_t round_{}, cycle_{};
    std::uint64_t next_round_{}, full_bandwidth_{}, window_ = 12000, prior_window_{}, recovery_window_{};
    unsigned stagnant_{};
    std::chrono::microseconds min_rtt_{333000};
    clock::time_point min_stamp_{}, phase_start_{}, probe_end_{}, recovery_end_{}, last_sent_{};
    bool probe_round_{}, conservation_{}, cycle_loss_{}, bandwidth_round_pending_{};
    [[nodiscard]] double gain() const;
};

/// Holds one of `Algorithms`, the first by default; use<>() switches. Forwards every hook to the current algorithm.
template <controller... Algorithms>
class select
{
public:
    /// The current algorithm's state name, or empty if it has none.
    [[nodiscard]] std::string_view state_name(clock::time_point sent) const
    {
        return std::visit(
            [&](const auto& cc) -> std::string_view
            {
                if constexpr (requires { cc.state_name(sent); })
                {
                    return cc.state_name(sent);
                }
                return {};
            },
            algorithm_
        );
    }

    /// Resets the current algorithm, keeping the choice.
    void reset_path()
    {
        std::visit(
            [this](auto& cc)
            {
                if constexpr (requires { cc.reset_path(); })
                {
                    cc.reset_path();
                }
                else
                {
                    algorithm_.template emplace<std::decay_t<decltype(cc)>>();
                }
            },
            algorithm_
        );
    }

    /// Replaces the current algorithm with a new `Algorithm` built from `args`.
    template <class Algorithm, class... Args>
    Algorithm& use(Args&&... args)
    {
        return algorithm_.template emplace<Algorithm>(std::forward<Args>(args)...);
    }

    void on_packet_sent(const sample& e)
    {
        std::visit([&](auto& a) { a.on_packet_sent(e); }, algorithm_);
    }

    void on_ack(const sample& e)
    {
        std::visit([&](auto& a) { a.on_ack(e); }, algorithm_);
    }

    void on_loss(const sample& e)
    {
        std::visit([&](auto& a) { a.on_loss(e); }, algorithm_);
    }

    void on_ecn_ce(const sample& e)
    {
        std::visit(
            [&](auto& c)
            {
                if constexpr (requires { c.on_ecn_ce(e); })
                {
                    c.on_ecn_ce(e);
                }
                else
                {
                    c.on_loss(e);
                }
            },
            algorithm_
        );
    }

    void on_persistent_congestion(const sample& e)
    {
        std::visit([&](auto& a) { a.on_persistent_congestion(e); }, algorithm_);
    }

    [[nodiscard]] std::uint64_t congestion_window() const
    {
        return std::visit([](const auto& a) -> std::uint64_t { return a.congestion_window(); }, algorithm_);
    }

    [[nodiscard]] std::uint64_t pacing_rate() const
    {
        return std::visit([](const auto& a) -> std::uint64_t { return a.pacing_rate(); }, algorithm_);
    }

private:
    std::variant<Algorithms...> algorithm_;
};
} // namespace pace::quic::cc
#endif
