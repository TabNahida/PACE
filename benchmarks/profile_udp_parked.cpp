// Compare resident memory with all sockets bound, then with one pending owned receive on each socket.
#include <pace/net/udp.hpp>
#include <pace/runtime/task_group.hpp>
#include "profile_probe.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace
{
using namespace std::chrono_literals;
#if defined(__linux__)
constexpr auto backend = pace::io_backend::epoll;
#elif defined(__APPLE__)
constexpr auto backend = pace::io_backend::kqueue;
#endif
constexpr std::size_t sockets = 128;
using payload = std::array<std::byte, 64>;

payload message(std::size_t index)
{
    payload bytes{};
    bytes.fill(static_cast<std::byte>(index + 1));
    return bytes;
}

pace::task<void> measure(pace::io_context& io)
{
    auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
    const auto source = sender.local_endpoint();
    std::vector<pace::udp::socket> receivers;
    receivers.reserve(sockets);
    for (std::size_t i = 0; i < sockets; ++i)
    {
        receivers.push_back(pace::udp::bind(io, {"127.0.0.1", 0}));
    }
    std::vector<pace::udp::packet> packets(sockets);
    std::size_t waiting = 0;
    auto receive = [&](std::size_t index) -> pace::task<void>
    {
        ++waiting;
        packets[index] = co_await receivers[index].receive();
        --waiting;
    };
    std::uint64_t parked = 0;
    const auto before = profile_probe::resident_bytes(false);
    co_await pace::with_task_group(
        {.deadline = pace::deadline::after(10s)},
        [&](pace::task_group& group) -> pace::task<void>
        {
            for (std::size_t i = 0; i < sockets; ++i)
            {
                (void)group.spawn(receive(i));
            }
            // Run behind all children. Each has to suspend in receive() before this coroutine can resume.
            co_await io.yield();
            if (waiting != sockets)
            {
                throw std::runtime_error("not all UDP receives are waiting");
            }
            parked = profile_probe::resident_bytes(false);
            for (std::size_t i = sockets; i-- > 0;)
            {
                const auto bytes = message(i);
                if (co_await sender.send_to(bytes, receivers[i].local_endpoint()) != bytes.size())
                {
                    throw std::runtime_error("incomplete UDP loopback send");
                }
            }
        }
    );
    // Check after every receive has finished, so a later write through aliased storage cannot go unnoticed.
    std::size_t capacity = 0;
    for (std::size_t i = 0; i < sockets; ++i)
    {
        const auto& packet = packets[i];
        if (packet.truncated || packet.sender.address != source.address || packet.sender.port != source.port
            || !std::ranges::equal(packet.data, message(i)))
        {
            throw std::runtime_error("retained UDP packet mismatch");
        }
        capacity += packet.data.capacity();
    }
    std::cout << R"({"profile":")" << pace::to_string(io.profile()) << R"(","backend":")"
              << pace::to_string(io.backend()) << R"(","sockets":)" << sockets << R"(,"payload_bytes":)"
              << payload{}.size() << R"(,"resident_before_bytes":)" << before << R"(,"resident_bytes":)" << parked
              << R"(,"retained_capacity_bytes":)" << capacity << R"(,"verified":true})" << '\n';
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
            pace::io_context io(backend, selected);
            io.spawn(measure(io));
            io.run();
        }
    );
}
