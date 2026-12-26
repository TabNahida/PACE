#pragma once

#include <pace/http/types.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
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

/// The final handler outcome. Zero status means no final head was observed.
/// Aborted indicates that the handler did not complete, not a downstream delivery receipt.
struct request_outcome
{
    unsigned status = 0;
    bool reused = false;
    bool cache_hit = false;
    bool aborted = false;
    /// The proxy looked up an eligible request and found no fresh entry. Both cache flags are false on bypass.
    bool cache_miss = false;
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

    /// Called once at handler exit, including exceptions, cancellation and tunnel completion.
    virtual void finish(request_outcome outcome) noexcept = 0;
};

/// Register with http::app::observe before serving. Workers may call start concurrently.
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
