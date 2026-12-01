#pragma once
#ifdef PACE_QUIC_NATIVE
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

struct sample
{
    clock::time_point now{}, sent{};
    std::uint64_t bytes{}, in_flight{}, delivered{}, delivered_at_send{}, delivery_rate{};
    std::chrono::microseconds rtt{333000}, latest_rtt{333000};
    /// Validated ECT(0), ECT(1), and CE counts relative to the active path baseline.
    std::array<std::uint64_t, 3> ecn{};
    bool application_limited{};
};

template <class Controller>
concept controller = requires(Controller c, const Controller view, const sample& event) {
    c.on_packet_sent(event);
    c.on_ack(event);
    c.on_loss(event);
    c.on_persistent_congestion(event);
    { view.congestion_window() } -> std::convertible_to<std::uint64_t>;
    { view.pacing_rate() } -> std::convertible_to<std::uint64_t>;
};

class window_controller
{
public:
    static constexpr std::uint64_t mss = 1200;

    void on_packet_sent(const sample&)
    {
    }

    std::uint64_t congestion_window() const
    {
        return static_cast<std::uint64_t>(window_);
    }

    std::string_view state_name(clock::time_point sent) const
    {
        if (recovery_ != clock::time_point{} && sent <= recovery_)
        {
            return "recovery";
        }
        return window_ < threshold_ ? "slow_start" : "congestion_avoidance";
    }

    // Bytes per second.
    std::uint64_t pacing_rate() const;

protected:
    void collapse_window();
    double window_ = 10 * mss, threshold_ = std::numeric_limits<double>::max();
    clock::time_point recovery_{};
    std::chrono::microseconds rtt_{333000};
};

class new_reno : public window_controller
{
public:
    void on_persistent_congestion(const sample&)
    {
        collapse_window();
    }

    void on_ack(const sample&);
    void on_loss(const sample&);
};

class cubic : public window_controller
{
public:
    void on_ack(const sample&);
    void on_loss(const sample&);
    void on_persistent_congestion(const sample&);

private:
    double maximum_{}, origin_{}, reno_window_{}, k_{};
    clock::time_point epoch_{}, last_ack_{};
};

class bbr_v1
{
public:
    void on_packet_sent(const sample&);
    void on_ack(const sample&);
    void on_loss(const sample&);
    void on_persistent_congestion(const sample&);

    std::uint64_t congestion_window() const
    {
        return window_;
    }

    std::uint64_t pacing_rate() const;

    std::string_view state_name(clock::time_point) const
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
    std::array<std::uint64_t, 10> bandwidth_{};
    std::size_t round_{}, cycle_{};
    std::uint64_t next_round_{}, full_bandwidth_{}, window_ = 12000, prior_window_{}, recovery_window_{};
    unsigned stagnant_{};
    std::chrono::microseconds min_rtt_{333000};
    clock::time_point min_stamp_{}, phase_start_{}, probe_end_{}, recovery_end_{}, last_sent_{};
    bool probe_round_{}, conservation_{}, cycle_loss_{};
    double gain() const;
};

template <controller... Algorithms>
class select
{
public:
    std::string_view state_name(clock::time_point sent) const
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

    std::uint64_t congestion_window() const
    {
        return std::visit([](const auto& a) -> std::uint64_t { return a.congestion_window(); }, algorithm_);
    }

    std::uint64_t pacing_rate() const
    {
        return std::visit([](const auto& a) -> std::uint64_t { return a.pacing_rate(); }, algorithm_);
    }

private:
    std::variant<Algorithms...> algorithm_;
};
} // namespace pace::quic::cc
#endif
