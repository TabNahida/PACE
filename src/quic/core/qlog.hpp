#pragma once
#include <pace/net/udp.hpp>
#include <pace/quic/qlog.hpp>
#include "quic/core/packet_counts.hpp"
#include "quic/native/wire.hpp"

#include <chrono>
#include <map>
#include <tuple>

namespace pace::quic::detail
{
struct connection_state;
class core_host;

class qlog_trace
{
public:
    static std::unique_ptr<qlog_trace> start(const connection_state&);
    void packet(
        std::string_view name,
        wire::kind,
        std::optional<std::uint64_t> number,
        std::size_t size,
        wire::bytes payload = {},
        std::string_view trigger = {},
        std::optional<std::size_t> tuple = {},
        bool mtu_probe = false,
        std::uint32_t path_id = 0
    );
    std::size_t assign_tuple(const udp::endpoint& local, const udp::endpoint& peer);
    std::optional<std::size_t> known_tuple(const udp::endpoint& local, const udp::endpoint& peer) const;
    // Records a packet dropped before it was authenticated. Anyone who knows a CID can send those, from any address,
    // so they assign no tuple, and their events draw on a budget of 64 that each packet received tops up by one:
    // junk cannot outgrow the connection's own traffic in the trace.
    void unauthenticated_drop(
        wire::kind,
        std::size_t size,
        std::string_view trigger,
        std::optional<std::size_t> tuple,
        std::uint32_t path_id = 0
    );
    void multipath(std::uint32_t id, std::string_view state, std::optional<std::size_t> tuple);
    void selection(
        std::uint32_t id,
        std::uint64_t pn,
        std::chrono::microseconds rtt,
        std::string_view policy,
        std::size_t tuple
    );
    void switched(
        std::uint32_t old,
        std::uint32_t id,
        std::string_view reason,
        std::string_view policy,
        std::optional<std::size_t> tuple
    );
    void migration(const udp::endpoint& local, const udp::endpoint& peer, std::string_view state);
    void ecn_updated(
        std::size_t tuple,
        std::uint32_t id,
        std::string_view old,
        std::string_view state,
        std::string_view trigger
    );
    void mtu_updated(std::size_t tuple, std::uint32_t id, std::optional<std::size_t> old, std::size_t value, bool done);
    void parameters(const wire::parameters&, bool local);
    void key(wire::kind, bool server_secret, std::string_view trigger);
    void metrics(const connection_state&, std::uint32_t id, std::chrono::steady_clock::time_point sent = {});
    void flush_counters(const connection_state&);
    void closed(
        std::string_view initiator,
        std::string_view trigger,
        std::optional<std::uint64_t> code = {},
        bool application = false
    );

private:
    void record(std::string);
    void event(std::string_view name, std::string_view data, std::optional<std::size_t> tuple = {});
    bool multipath_negotiated_{};
    bool multipath_schema_{}, ack_frequency_schema_{};
    trace::qlog::writer write_;
    // The connection's host tells the time of each event.
    const core_host* host_{};
    std::chrono::steady_clock::time_point epoch_{};
    using endpoint_key = std::tuple<std::string, std::uint16_t, std::uint32_t>;
    std::map<std::pair<endpoint_key, endpoint_key>, std::size_t> tuples_;
    static constexpr unsigned max_drop_budget = 64;
    unsigned drop_budget_ = max_drop_budget;

    struct path_history
    {
        std::chrono::steady_clock::time_point latest_processed_send{};
        std::string state;
        packet_counts last_counts;
    };

    std::map<std::uint32_t, path_history> path_history_;
    std::array<std::uint64_t, 2> generation_{};
};
} // namespace pace::quic::detail
