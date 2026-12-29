#pragma once

#include <pace/http/types.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace pace::gateway
{
/// Listener gauges and cumulative counters across workers. Each atomic is independent.
struct connection_counts
{
    std::atomic<std::uint64_t> active{}, accepted{}, rejected{};
    std::atomic<std::uint64_t> quic_active{}, quic_accepted{}, quic_accept_errors{};
    std::atomic<std::uint64_t> http1_errors{}, http2_errors{}, http3_errors{}, tls_failures{};
};

/// HTTP/1 upstream connections. Idle connections count as open until evicted or closed.
struct pool_counts
{
    std::atomic<std::uint64_t> open{}, idle{}, created{};
};

/// The final request outcome. Zero status means no final head was observed.
/// Aborted indicates an incomplete operation. Successful writes do not guarantee peer receipt.
struct request_outcome
{
    unsigned status = 0;
    bool reused = false;
    bool cache_hit = false;
    bool aborted = false;
    /// The proxy looked up an eligible request and found no fresh entry. Both cache flags are false on bypass.
    bool cache_miss = false;
};

/// Bytes accepted by downstream TCP for the final response, including partial writes.
/// Excludes informational responses. Body bytes exclude headers, chunk framing and trailers.
struct http1_transfer
{
    std::size_t bytes_sent = 0;
    std::size_t body_bytes_sent = 0;
    bool relayed = false;
};

/// Measurements from app::observe_writes. A missing count is unknown. Byte counts exclude TLS,
/// transport overhead and informational responses. HEAD and bodyless statuses send zero body bytes.
/// A zero head_sent means no complete final response head was handed off.
struct request_report
{
    request_outcome outcome{};
    std::optional<std::uint64_t> request_body_bytes{};
    std::optional<std::uint64_t> response_body_bytes{};
    std::optional<std::uint64_t> response_bytes{};
    std::chrono::steady_clock::time_point started{}, head_sent{}, finished{};
    bool relayed = false;
    bool direct_http1 = false;
};

/// One request on its worker. Callbacks must not block. Copy any borrowed fields you retain.
class request_observer
{
public:
    virtual ~request_observer() = default;

    /// May repeat on upstream reselection. Return stable counters for this route and zero-based
    /// upstream, or null to skip pool accounting. Open sockets retain the counters across requests.
    virtual std::shared_ptr<pool_counts> selected(std::string_view, std::size_t) noexcept
    {
        return {};
    }

    /// Called once at handler exit, or by the default finish_http1 after the direct proxy write.
    virtual void finish(request_outcome) noexcept
    {
    }

    /// Replaces finish on the direct HTTP/1.1 proxy path. Called once after writing or aborting.
    virtual void finish_http1(request_outcome outcome, http1_transfer) noexcept
    {
        finish(outcome);
    }

    /// Called once with observe_writes, on completion or abandonment. HTTP/1 waits for the transport
    /// write, HTTP/2 for its output queue and HTTP/3 for QUIC. None implies peer receipt.
    virtual void complete(const request_report& report) noexcept
    {
        if (report.direct_http1 && report.response_bytes && report.response_body_bytes)
        {
            finish_http1(
                report.outcome,
                {static_cast<std::size_t>(*report.response_bytes),
                 static_cast<std::size_t>(*report.response_body_bytes),
                 report.relayed}
            );
            return;
        }
        finish(report.outcome);
    }
};

/// Register with http::app::observe or http::app::observe_writes before serving. Workers may call start concurrently.
/// Invalid requests rejected before dispatch only contribute to connection counters.
class observer
{
public:
    virtual ~observer() = default;
    connection_counts connections;

    /// Site 0 is the default, followed by named sites in registration order. The request
    /// is borrowed only for this call. Return null to skip this request. Do not block.
    virtual std::unique_ptr<request_observer> start(std::size_t, const http::request&)
    {
        return {};
    }
};
} // namespace pace::gateway
