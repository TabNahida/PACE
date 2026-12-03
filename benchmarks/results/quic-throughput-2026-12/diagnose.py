"""Add counters to a separate QUIC source tree for one diagnostic run."""

from pathlib import Path


def edit(name, old, new):
    path = Path("src/quic/transport") / name
    source = path.read_text()
    if source.count(old) != 1:
        raise ValueError(f"unexpected source for {path}: {old}")
    path.write_text(source.replace(old, new))


edit("state.hpp", "enum class packet_probe", """struct bulk_diagnostics
{
    std::uint64_t congestion_stops{}, pacer_stops{}, stream_credit_stops{}, connection_credit_stops{};
    std::uint64_t stream_buffer_stops{}, connection_buffer_stops{};
    std::uint64_t max_window{}, max_flight{}, app_ack_packets{}, delayed_ack_packets{};
    std::uint64_t max_stream_credit{}, max_connection_credit{};
    ~bulk_diagnostics();
};
inline bulk_diagnostics bulk_counters;

enum class packet_probe""")

edit("recovery.cpp", "#include <cmath>", """#include <cmath>
#include <iostream>""")
edit("recovery.cpp", "std::uint64_t loss_history::sent", """bulk_diagnostics::~bulk_diagnostics()
{
    std::cerr << "congestion_stops=" << congestion_stops << " pacer_stops=" << pacer_stops
              << " stream_credit_stops=" << stream_credit_stops << " connection_credit_stops=" << connection_credit_stops
              << " stream_buffer_stops=" << stream_buffer_stops << " connection_buffer_stops=" << connection_buffer_stops
              << " max_window=" << max_window << " max_flight=" << max_flight
              << " app_ack_only_packets=" << app_ack_packets << " delayed_ack_only_packets=" << delayed_ack_packets
              << " max_stream_credit=" << max_stream_credit << " max_connection_credit=" << max_connection_credit
              << '\\n';
}

std::uint64_t loss_history::sent""")
edit("recovery.cpp", """                if (!probe_budget
                    && (in_flight() + packet_budget(tx_level, sending) > path.window(path.controller)
                        || (paced && next_send > now)))""", """                const auto window = path.window(path.controller);
                const auto flight = in_flight();
                const bool cwnd_limited = flight + packet_budget(tx_level, sending) > window;
                const bool pace_limited = paced && next_send > now;
                if (tx_level == kind::application && !probe_budget)
                {
                    bulk_counters.max_window = std::max(bulk_counters.max_window, window);
                    bulk_counters.max_flight = std::max(bulk_counters.max_flight, flight);
                    bulk_counters.congestion_stops += cwnd_limited;
                    bulk_counters.pacer_stops += !cwnd_limited && pace_limited;
                }
                if (!probe_budget && (cwnd_limited || pace_limited))""")
edit("recovery.cpp", """                s.ack_at = never;
                s.eliciting = 0;""", """                if (level == kind::application)
                {
                    ++bulk_counters.app_ack_packets;
                    bulk_counters.delayed_ack_packets += s.eliciting == 1 && s.ack_at > s.largest_time;
                }
                s.ack_at = never;
                s.eliciting = 0;""")
edit("streams.cpp", """    else if (!in.empty())
    {""", """    else if (!in.empty())
    {
        auto& counters = quic::native::bulk_counters;
        counters.stream_credit_stops += s.send_limit == s.total;
        counters.connection_credit_stops += c.remote.max_data == c.total_sent;
        counters.stream_buffer_stops += s.total - s.acknowledged == stream_window;
        counters.connection_buffer_stops += connection_window == c.buffered_send;
        counters.max_stream_credit = std::max(counters.max_stream_credit, s.send_limit - s.total);
        counters.max_connection_credit = std::max(counters.max_connection_credit, c.remote.max_data - c.total_sent);""")
