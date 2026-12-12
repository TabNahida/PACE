// Count blocking polls between small responses on one otherwise idle HTTP/1 keep-alive connection.
#include <pace/http1/protocol.hpp>
#include "profile_probe.hpp"
#include "runtime/profiling.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace
{
using namespace std::chrono_literals;
using profile = pace::resource_profile;
using stage = pace::profiling::stage;

constexpr unsigned rounds = 8;
constexpr unsigned burst = 768;
constexpr auto send_timeout = 120ms;
constexpr auto idle = 70ms; // Longer than the send timeout's 30 ms sampling period.

pace::task<void> measure(pace::io_context& io)
{
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    pace::http1::connection client(co_await pace::tcp::connect(listener.local_endpoint()));
    auto server = co_await listener.accept();
    listener.close();
    const pace::http1::server_options options{
        .header_timeout = std::nullopt,
        .request_timeout = std::nullopt,
        .send_timeout = send_timeout
    };
    const auto handle = pace::http::make_handler([] { return pace::http::response{.body = "ok"}; });
    io.spawn(pace::http1::serve_connection(std::move(server), handle, options));

    auto exchange = [&]() -> pace::task<void>
    {
        pace::http::request request{.method = "GET", .target = "/"};
        request.headers.push_back({"Host", "localhost"});
        const auto response = co_await client.request(std::move(request));
        if (response.status != 200 || response.body != "ok" || !client.is_open())
        {
            throw std::runtime_error("HTTP/1 keep-alive response failed");
        }
    };
    std::uint64_t blocking = 0;
    std::uint64_t nonblocking = 0;
    std::uint64_t extra = 0;
    for (unsigned i = 0; i < rounds; ++i)
    {
        co_await exchange();
        if constexpr (!pace::profiling::enabled)
        {
            continue;
        }
        // Drain late socket completions before the observation window. A quiet reactor normally needs one
        // blocking poll for the sleep itself. Signals or other OS activity can cause additional returns.
        co_await io.sleep_for(3ms);
        const auto before = pace::profiling::snapshot();
        co_await io.sleep_for(idle);
        const auto after = pace::profiling::snapshot();
        const auto calls = [&](stage entry)
        {
            const auto index = static_cast<std::size_t>(entry);
            return after[index].calls - before[index].calls;
        };
        const auto count = calls(stage::poll_blocking);
        blocking += count;
        nonblocking += calls(stage::poll_nonblocking);
        if (count > 1)
        {
            extra += count - 1;
        }
    }
    // Measure the cost of cancelling and rearming the ticker on back-to-back requests.
    profile_probe::latency_samples latency;
    latency.samples.reserve(burst);
    const auto cpu = profile_probe::cost::sample();
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < burst; ++i)
    {
        const auto sent = std::chrono::steady_clock::now();
        co_await exchange();
        latency.record(sent);
    }
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto cost = cpu.elapsed();
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << '"';
    if constexpr (pace::profiling::enabled)
    {
        std::cout << R"(,"rounds":)" << rounds << R"(,"send_timeout_ms":)" << send_timeout.count() << R"(,"idle_ms":)"
                  << idle.count() << R"(,"idle_blocking_polls":)" << blocking << R"(,"idle_nonblocking_polls":)"
                  << nonblocking << R"(,"extra_blocking_polls":)" << extra;
    }
    else
    {
        std::cout << cost;
        latency.report(burst);
    }
    std::cout << R"(,"burst_requests":)" << burst << R"(,"burst_requests_per_second":)" << burst / seconds << "}\n";
    client.close();
    io.stop();
}
} // namespace

int main(int argc, char** argv)
{
    return profile_probe::run(
        argc,
        argv,
        [](profile selected)
        {
            pace::io_context io(pace::io_backend::automatic, selected);
            auto watchdog = io.call_after(15s, [] { throw std::runtime_error("HTTP idle probe timed out"); });
            io.spawn(measure(io));
            io.run();
        }
    );
}
