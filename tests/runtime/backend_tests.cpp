#include <pace/net/udp.hpp>
#include <pace/runtime/run.hpp>
#include "runtime/poller.hpp"
#include "runtime/socket_io.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <cstdlib>
#include <set>
#include <vector>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif
namespace
{
using pace::test::require;

void notify(pace::native_socket_type sender, const pace::udp::socket& target)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(target.local_endpoint().port);
    require(
        ::sendto(sender, "x", 1, 0, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 1,
        "send readiness marker"
    );

    // Let loopback deliver each datagram before sending the next. FreeBSD can drop
    // packets from a full IP input queue even when sendto succeeds. An independent
    // poll leaves the marker unread and all PACE subscriptions pending.
    pollfd queued{target.native_handle(), POLLIN, 0};
#ifdef _WIN32
    const auto ready = ::WSAPoll(&queued, 1, 5000);
#else
    const auto ready = ::poll(&queued, 1, 5000);
#endif
    require(ready == 1 && (queued.revents & POLLIN) != 0, "loopback readiness marker did not arrive");
}

void drain(pace::native_socket_type fd)
{
    char byte;
    require(::recv(fd, &byte, 1, 0) == 1, "read readiness marker");
}
} // namespace

TEST_CASE("backend selection reports the backend actually in use")
{
    pace::io_context io;
    if (const auto* requested = std::getenv("PACE_IO_BACKEND"); requested && std::string_view(requested) != "automatic")
    {
        const auto backend = std::string_view(pace::backend_name(io.backend()));
        const std::string_view selected(requested);
        require(
            backend == selected || (selected == "io_uring" && backend == "epoll"),
            "unexpected backend substitution"
        );
    }
}

TEST_CASE("poller survives queue pressure, cancellation and descriptor reuse")
{
    pace::io_context io;
    pace::poller poller(false);
    MESSAGE("backend=" << std::string(pace::backend_name(poller.backend())));
    pace::udp::socket sender(io, {"127.0.0.1", 0});
    std::array<pace::poll_event, 256> events{};
    // More subscriptions/cancellations than the 256-entry io_uring SQ.
    std::vector<pace::udp::socket> sockets;
    sockets.reserve(512);
    for (unsigned n = 0; n < 512; ++n)
    {
        CAPTURE(n);
        sockets.emplace_back(io, pace::udp::endpoint{"127.0.0.1", 0});
        const auto fd = sockets.back().native_handle();
        poller.update(fd, true, false, n + 1);
        poller.remove(fd);
        poller.update(fd, true, false, n + 1001);
        notify(sender.native_handle(), sockets.back());
    }
    std::set<std::uint64_t> seen;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (seen.size() != sockets.size() && std::chrono::steady_clock::now() < end)
    {
        const auto count = poller.wait(events, 100);
        for (std::size_t n = 0; n < count; ++n)
        {
            require(events[n].token >= 1001 && events[n].token < 1513, "stale canceled subscription escaped");
            if (seen.insert(events[n].token).second)
            {
                drain(sockets[events[n].token - 1001].native_handle());
            }
        }
    }
    require(seen.size() == sockets.size(), "queue pressure lost a readiness notification");
    for (auto& socket : sockets)
    {
        poller.forget(socket.native_handle());
    }
    sockets.clear();
    // Native handles may be recycled; late packets must not target a new wait.
    for (unsigned n = 0; n < 128; ++n)
    {
        CAPTURE(n);
        pace::udp::socket socket(io, {"127.0.0.1", 0});
        const auto token = 10000 + n;
        poller.update(socket.native_handle(), true, false, token);
        notify(sender.native_handle(), socket);
        bool ready = false;
        for (unsigned tries = 0; tries < 50 && !ready; ++tries)
        {
            const auto count = poller.wait(events, 100);
            for (std::size_t i = 0; i < count; ++i)
            {
                require(events[i].token == token, "recycled socket received an obsolete token");
                ready = true;
            }
        }
        require(ready, "recycled socket lost notification");
        drain(socket.native_handle());
        poller.forget(socket.native_handle());
    }
}

#if defined(__linux__) && defined(PACE_HAS_IO_URING)
TEST_CASE(
    "provided UDP receive buffers preserve order and remain valid during cancellation"
    * doctest::skip(std::getenv("PACE_TEST_URING_MULTISHOT") == nullptr)
)
{
    using namespace pace;
    using namespace std::chrono_literals;
    pace::run(
        [](io_context& io) -> task<void>
        {
            require(io.backend() == io_backend::io_uring, "test requires an io_uring ring");
            auto receiver = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            for (auto byte : {"a", "b", "c", "d"})
            {
                co_await sender.send_to(as_bytes(std::string_view(byte)), receiver.local_endpoint());
            }
            for (char ch : std::string_view("abcd"))
            {
                char byte = 0;
                iovec vector{&byte, 1};
                sockaddr_storage peer{};
                alignas(cmsghdr) std::array<std::byte, 256> control{};
                msghdr header{
                    .msg_name = &peer,
                    .msg_namelen = sizeof(peer),
                    .msg_iov = &vector,
                    .msg_iovlen = 1,
                    .msg_control = control.data(),
                    .msg_controllen = control.size(),
                    .msg_flags = 0
                };
                socket_io operation{
                    .context = io,
                    .fd = receiver.native_handle(),
                    .opcode = socket_opcode::receive_message,
                    .data = &header,
                    .prefetch = true
                };
                auto result = co_await operation;
                require(
                    result.supported && !result.error && result.value == 1 && byte == ch,
                    "provided-buffer datagram order"
                );
                require(
                    header.msg_namelen == sizeof(sockaddr_in) && header.msg_controllen != 0,
                    "provided-buffer metadata"
                );
                if (ch == 'a')
                {
                    require(operation.multishot_receive, "provided buffer receive was submitted");
                }
            }
            auto closing = io.call_after(2ms, [&] { receiver.close(); });
            char byte = 0;
            iovec vector{&byte, 1};
            sockaddr_storage peer{};
            alignas(cmsghdr) std::array<std::byte, 256> control{};
            msghdr header{
                .msg_name = &peer,
                .msg_namelen = sizeof(peer),
                .msg_iov = &vector,
                .msg_iovlen = 1,
                .msg_control = control.data(),
                .msg_controllen = control.size(),
                .msg_flags = 0
            };
            socket_io operation{
                .context = io,
                .fd = receiver.native_handle(),
                .opcode = socket_opcode::receive_message,
                .data = &header,
                .prefetch = true
            };
            auto result = co_await operation;
            require(result.error == std::errc::operation_canceled, "pending receive was canceled by close");
        }
    );
}
#endif
