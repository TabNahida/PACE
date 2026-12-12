// Keep both endpoints open while sampling storage after copied TLS reads.
#include <pace/runtime/task_group.hpp>
#include <pace/tls/stream.hpp>
#include "profile_probe.hpp"
#include "tls/protocol_driver.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace
{
using timer = std::chrono::steady_clock;
constexpr std::size_t connections = 64;
constexpr std::size_t requests = connections * 32;
constexpr std::size_t payload_bytes = 1024;

struct endpoints
{
    pace::tls::stream client;
    pace::tls::stream server;
};

pace::task<void> measure(pace::io_context& io)
{
    pace::tls::config server_config;
    pace::tls::use_certificate_chain(server_config, "tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    pace::tls::config client_config{
        .trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)
    };
    pace::tls::load_verify_file(client_config, "tests/certs/ca.pem");
    client_config.version = server_config.version = pace::tls::protocol_version::tls13;
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    std::vector<endpoints> pairs;
    pairs.reserve(connections);
    for (std::size_t i = 0; i < connections; ++i)
    {
        auto socket = co_await pace::tcp::connect(listener.local_endpoint());
        auto accepted = co_await listener.accept();
        socket.set_no_delay();
        accepted.set_no_delay();
        pairs.push_back(
            {pace::tls::stream(std::move(socket), client_config, pace::tls::role::client),
             pace::tls::stream(std::move(accepted), server_config)}
        );
        auto& pair = pairs.back();
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(pair.client.handshake("localhost"));
                co_await pair.server.handshake();
            }
        );
    }
    listener.close();
    std::array<std::byte, payload_bytes> sent{};
    std::array<std::byte, payload_bytes> received{};
    std::array<std::byte, payload_bytes> echoed{};
    std::vector<std::int64_t> latencies(requests);
    profile_probe::cost before;
    auto start = timer::now();
    for (std::size_t i = 0; i < connections + requests; ++i)
    {
        if (i == connections)
        {
            before = profile_probe::cost::sample();
            start = timer::now();
        }
        auto& pair = pairs[i % connections];
        sent.fill(static_cast<std::byte>(i % 251));
        const auto begin = timer::now();
        co_await pair.client.write_all(sent);
        co_await pace::read_exact(pair.server, received);
        co_await pair.server.write_all(received);
        co_await pace::read_exact(pair.client, echoed);
        if (i >= connections)
        {
            latencies[i - connections] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(timer::now() - begin).count();
        }
        if (sent != received || sent != echoed)
        {
            throw std::runtime_error("TLS loopback payload mismatch");
        }
    }
    const auto seconds = std::chrono::duration<double>(timer::now() - start).count();
    const auto cost = before.elapsed();
    std::size_t retained = 0;
    for (const auto& pair : pairs)
    {
        retained += pace::tls::detail::driver::record_buffer_bytes(pair.client);
        retained += pace::tls::detail::driver::record_buffer_bytes(pair.server);
    }
    const auto resident = profile_probe::resident_bytes(false);
    std::sort(latencies.begin(), latencies.end());
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << R"(","connections":)" << connections << R"(,"requests":)" << requests
              << R"(,"payload_bytes":)" << payload_bytes << R"(,"resident_bytes":)" << resident
              << R"(,"retained_capacity_bytes":)" << retained << R"(,"requests_per_second":)" << requests / seconds
              << R"(,"p50_ns":)" << latencies[(requests - 1) / 2] << R"(,"p99_ns":)"
              << latencies[(requests * 99 + 99) / 100 - 1] << cost << R"(,"verified":true})" << '\n';
    io.stop();
}
} // namespace

int main(int argc, char** argv)
{
    return profile_probe::run(
        argc,
        argv,
        [](pace::resource_profile selected)
        {
            pace::io_context io(pace::io_backend::automatic, selected);
            auto watchdog =
                io.call_after(std::chrono::seconds(20), [] { throw std::runtime_error("TLS probe timed out"); });
            io.spawn(measure(io));
            io.run();
        }
    );
}
