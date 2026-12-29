#pragma once

#include <pace/gateway/observer.hpp>
#include <pace/http/router.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <utility>

namespace pace::http::detail
{
struct proxy_observation
{
    std::unique_ptr<gateway::request_observer> record;
    std::shared_ptr<gateway::pool_counts> pool;
    gateway::request_outcome outcome;
    gateway::http1_transfer transfer;
    // Only the current segment may be partially written on abort. Earlier
    // segments have already been accounted for, including chunk separators.
    std::size_t body_start = 0, body_size = 0;

    void settle_body() noexcept
    {
        if (transfer.bytes_sent > body_start)
        {
            transfer.body_bytes_sent += std::min(transfer.bytes_sent - body_start, body_size);
        }
    }

    std::size_t* segment(std::size_t prefix, std::size_t payload) noexcept
    {
        settle_body();
        body_start = transfer.bytes_sent + prefix;
        body_size = payload;
        return &transfer.bytes_sent;
    }

    void selected(std::string_view prefix, std::size_t index) noexcept
    {
        if (record)
        {
            pool = record->selected(prefix, index);
        }
    }
};

// The application can keep a request copy. Only the transport owner decides when this record is complete.
struct delivery_state final : proxy_observation
{
    using clock = std::chrono::steady_clock;
    clock::time_point started = clock::now(), head_sent{};
    std::uint64_t received = 0, bytes = 0, payload = 0;
    std::size_t head_size = 0, pending_informational = 0;
    bool in_write = false, counted_tcp = false, direct_http1 = false;
    bool tunnel = false, unframed = false;

    explicit delivery_state(std::unique_ptr<gateway::request_observer> observer, std::uint64_t input)
        : received(input)
    {
        record = std::move(observer);
    }

    void sent_head() noexcept
    {
        head_sent = clock::now();
    }

    void accepted(std::size_t total, std::size_t body) noexcept
    {
        in_write = false;
        bytes += total;
        payload += body;
    }

    void finish(bool aborted) noexcept
    {
        if (auto sink = std::move(record))
        {
            if (direct_http1 || counted_tcp)
            {
                settle_body();
                bytes = transfer.bytes_sent;
                payload = transfer.body_bytes_sent;
                if (head_size && bytes >= head_size && head_sent == clock::time_point{})
                {
                    sent_head();
                }
            }
            gateway::request_report report;
            report.outcome = outcome;
            report.outcome.aborted = aborted;
            report.started = started;
            report.head_sent = head_sent;
            report.finished = clock::now();
            report.direct_http1 = direct_http1;
            report.relayed = transfer.relayed;
            report.request_body_bytes = received;
            // After an all-or-error write fails the accepted prefix is unknown.
            if (!in_write && !unframed)
            {
                report.response_bytes = bytes;
                if (!tunnel)
                {
                    report.response_body_bytes = payload;
                }
            }
            sink->complete(report);
        }
    }
};

class request_delivery
{
    std::shared_ptr<delivery_state> state_;

public:
    request_delivery() = default;
    request_delivery(const request_delivery&) = delete;
    request_delivery& operator=(const request_delivery&) = delete;
    request_delivery(request_delivery&&) noexcept = default;

    request_delivery& operator=(request_delivery&& other) noexcept
    {
        state_.swap(other.state_);
        return *this;
    }

    ~request_delivery()
    {
        finish(true);
    }

    const handler* begin(const handler_base& source, request& message, std::uint64_t received)
    {
        const handler* resolved = nullptr;
        std::unique_ptr<gateway::request_observer> record;
        try
        {
            record = source.observe_request(source, message, resolved);
        }
        catch (...)
        {
            // A logging failure must not fail the request or other streams on this connection.
            return resolved;
        }
        if (record)
        {
            state_ = std::make_shared<delivery_state>(std::move(record), received);
            message.observation = state_;
        }
        return resolved;
    }

    [[nodiscard]] delivery_state* get() const noexcept
    {
        return state_.get();
    }

    void finish(bool aborted) noexcept
    {
        if (state_)
        {
            state_->finish(aborted);
            state_.reset();
        }
    }
};

inline const handler_base* report_source(const handler& handle) noexcept
{
    const auto* root = handler_access::get(handle);
    return root && root->observe_request ? root : nullptr;
}
} // namespace pace::http::detail
