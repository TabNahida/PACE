#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace
{
using namespace pace;
using namespace std::chrono_literals;

void require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

constexpr std::size_t packet_size = 1200;
constexpr std::size_t packets_per_batch = 8;
constexpr std::size_t relay_chunk = 256 * 1024;

task<void> receive_udp(udp::socket& receiver, std::string_view mode)
{
    std::array<std::byte, packet_size * packets_per_batch> storage;
    std::array<udp::incoming_datagram, packets_per_batch> packets{};
    for (std::size_t i = 0; i < packets.size(); ++i)
    {
        packets[i].buffer = std::span(storage).subspan(i * packet_size, packet_size);
    }
    std::size_t received = 0;
    while (received < packets_per_batch)
    {
        if (mode == "udp-mmsg")
        {
            auto remaining = std::span(packets).first(packets_per_batch - received);
            const auto count = co_await receiver.receive_batch(remaining);
            for (const auto& packet : remaining.first(count))
            {
                require(packet.result.size == packet_size && !packet.result.truncated, "invalid batched datagram");
            }
            received += count;
        }
        else
        {
            udp::packet_info info;
            const auto packet = co_await receiver.receive_from(storage, info);
            const auto segment = info.segment_size ? info.segment_size : packet.size;
            require(
                !packet.truncated && segment == packet_size && packet.size % packet_size == 0,
                "invalid UDP datagram or segment size"
            );
            received += packet.size / packet_size;
        }
    }
    require(received == packets_per_batch, "invalid datagram count");
}

task<double> udp_throughput(io_context& io, std::string_view mode, std::size_t iterations)
{
    auto sender = udp::open({.context = &io});
    auto receiver = udp::bind(io, {"127.0.0.1", 0}, {.coalesce = mode == "udp-offload"});
    const auto peer = receiver.local_endpoint();
    std::array<std::byte, packet_size * packets_per_batch> payload{};
    std::array<udp::outgoing_datagram, packets_per_batch> batch{};
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
        batch[i] = {std::span(payload).subspan(i * packet_size, packet_size), peer};
    }
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < iterations; ++i)
    {
        if (mode == "udp-offload")
        {
            udp::packet_info info{};
            info.segment_size = packet_size;
            const auto size = co_await sender.send_to(payload, peer, std::move(info));
            require(size == payload.size(), "short segmented datagram");
        }
        else if (mode == "udp-mmsg")
        {
            std::span<const udp::outgoing_datagram> remaining(batch);
            while (!remaining.empty())
            {
                remaining = remaining.subspan(co_await sender.send_batch(remaining));
            }
        }
        else
        {
            for (const auto& packet : batch)
            {
                co_await sender.send_to(packet.bytes, peer);
            }
        }
        co_await receive_udp(receiver, mode);
    }
    co_return static_cast<double>(payload.size() * iterations)
        / std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

task<void> write_payload(tcp::stream& from, std::size_t iterations)
{
    const std::string payload(relay_chunk, 'x');
    for (std::size_t i = 0; i < iterations; ++i)
    {
        co_await from.write_all(as_bytes(payload));
    }
    co_await from.shutdown_write();
}

task<double> relay_throughput(io_context& io, bool splice, std::size_t iterations)
{
    auto listener = tcp::listen(io, {"127.0.0.1", 0});
    auto source = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
    auto left = co_await listener.accept();
    auto right = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
    auto sink = co_await listener.accept();
    std::vector<std::byte> data(relay_chunk);
    const auto start = std::chrono::steady_clock::now();
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            auto forwarding = group.spawn(relay(left, right, {.splice = splice}));
            auto writing = group.spawn(write_payload(source, iterations));
            std::size_t received = 0;
            while (const auto count = co_await sink.read_some(data))
            {
                require(
                    std::ranges::all_of(
                        std::span(data).first(count),
                        [](auto octet) { return octet == std::byte{'x'}; }
                    ),
                    "invalid relay data"
                );
                received += count;
            }
            require(received == iterations * relay_chunk, "invalid relay byte count");
            co_await sink.shutdown_write();
            co_await std::move(writing);
            const auto totals = co_await std::move(forwarding);
            require(totals.a_to_b == received && totals.b_to_a == 0, "invalid relay accounting");
        }
    );
    co_return static_cast<double>(relay_chunk * iterations)
        / std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        require(
            argc == 3,
            "usage: pace_socket_throughput udp-single|udp-mmsg|udp-offload|relay-copy|relay-splice iterations"
        );
        const std::string_view mode(argv[1]);
        const auto iterations = std::stoul(argv[2]);
        require(iterations > 0 && iterations <= 100000, "out-of-range iterations");
        std::string_view backend;
        auto rate = pace::run(
            [&](pace::io_context& io) -> pace::task<double>
            {
                backend = pace::backend_name(io.backend());
                if (mode == "relay-copy" || mode == "relay-splice")
                {
                    co_return co_await pace::with_deadline(
                        pace::deadline::after(45s),
                        relay_throughput(io, mode == "relay-splice", iterations)
                    );
                }
                require(mode == "udp-single" || mode == "udp-mmsg" || mode == "udp-offload", "unknown workload");
                co_return co_await pace::with_deadline(
                    pace::deadline::after(45s),
                    udp_throughput(io, mode, iterations)
                );
            }
        );
        std::cout << "{\"backend\":\"" << backend << "\",\"workload\":\"" << mode << "\",\"iterations\":" << iterations
                  << ",\"mib_per_s\":" << rate / (1024 * 1024) << ",\"validated\":true}\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
