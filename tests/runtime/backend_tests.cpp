#include <pace/net/tcp.hpp>
#include <pace/net/udp.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include "net/socket_result.hpp"
#include "runtime/poller.hpp"
#include "runtime/socket_io.hpp"
#include "runtime/socket_registry.hpp"
#include "runtime/uring_operations.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <new>
#include <set>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef PACE_TEST_WRAP_EPOLL
#include <sys/epoll.h>
#endif
#if defined(__linux__) && defined(PACE_HAS_IO_URING)
#include <liburing.h>
#include <sys/mman.h>
#endif
#endif
#if defined(__linux__) && defined(PACE_HAS_IO_URING)
namespace
{
thread_local bool fail_allocations = false;
thread_local bool lose_completion = false;
thread_local bool reject_multishot = false;
thread_local bool reject_fork_marker = false;
thread_local bool has_fork_marker = false;
thread_local unsigned pid_queries = 0;
thread_local unsigned wake_arms = 0;
thread_local bool reject_cooperative_ring = false;
thread_local bool tried_cooperative_ring = false;
thread_local bool deny_ring_enter = false;
} // namespace

extern "C" pid_t __real_getpid();

extern "C" pid_t __wrap_getpid()
{
    ++pid_queries;
    return __real_getpid();
}

extern "C" int __real_madvise(void*, std::size_t, int);

extern "C" int __wrap_madvise(void* address, std::size_t size, int advice)
{
#ifdef MADV_WIPEONFORK
    if (advice == MADV_WIPEONFORK)
    {
        if (reject_fork_marker)
        {
            errno = EINVAL;
            return -1;
        }
        const auto result = __real_madvise(address, size, advice);
        has_fork_marker = result == 0;
        return result;
    }
#endif
    return __real_madvise(address, size, advice);
}

extern "C" int __real_io_uring_queue_init_params(unsigned, io_uring*, io_uring_params*);

extern "C" int __wrap_io_uring_queue_init_params(unsigned entries, io_uring* ring, io_uring_params* params)
{
    if (params->flags & IORING_SETUP_COOP_TASKRUN)
    {
        tried_cooperative_ring = true;
        if (reject_cooperative_ring)
        {
            return -EINVAL;
        }
    }
    return __real_io_uring_queue_init_params(entries, ring, params);
}

extern "C" int __real_io_uring_get_events(io_uring*);

extern "C" int __wrap_io_uring_get_events(io_uring* ring)
{
    return deny_ring_enter ? -EPERM : __real_io_uring_get_events(ring);
}

extern "C" int __real_io_uring_submit(io_uring*);

extern "C" int __wrap_io_uring_submit(io_uring* ring)
{
    for (unsigned i = ring->sq.sqe_head; i != ring->sq.sqe_tail; ++i)
    {
        const auto& entry = ring->sq.sqes[i & ring->sq.ring_mask];
        if (entry.opcode == IORING_OP_POLL_ADD && entry.user_data == UINT64_MAX)
        {
            ++wake_arms;
        }
    }
    if (std::exchange(lose_completion, false))
    {
        // Simulate NODROP's overflow allocation failing without exhausting host memory.
        IO_URING_WRITE_ONCE(*ring->cq.koverflow, 1U);
    }
    if (reject_multishot)
    {
        for (unsigned i = ring->sq.sqe_head; i != ring->sq.sqe_tail; ++i)
        {
            auto& entry = ring->sq.sqes[i & ring->sq.ring_mask];
            if (entry.opcode == IORING_OP_ACCEPT && (entry.ioprio & IORING_ACCEPT_MULTISHOT))
            {
                entry.accept_flags |= 1U << 31; // An invalid socket flag yields EINVAL.
                reject_multishot = false;
                break;
            }
        }
    }
    return __real_io_uring_submit(ring);
} // namespace

void* operator new(std::size_t size)
{
    if (!fail_allocations)
    {
        if (auto* memory = std::malloc(size ? size : 1))
        {
            return memory;
        }
    }
    throw std::bad_alloc();
}

void operator delete(void* memory) noexcept
{
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept
{
    std::free(memory);
}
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

TEST_CASE("reactor poll intervals retain fractional milliseconds across a second boundary")
{
    using namespace std::chrono_literals;
    using pace::poll_timeout;
    constexpr auto precise = poll_timeout::after(999875us);
    CHECK(precise.milliseconds == 1000);
    CHECK(precise.seconds() == 0);
    CHECK(precise.nanoseconds() == 999875000);
    constexpr auto longer = poll_timeout::after(1000125us);
    CHECK(longer.milliseconds == 1001);
    CHECK(longer.seconds() == 1);
    CHECK(longer.nanoseconds() == 125000);
    CHECK(poll_timeout::after(10us).nanoseconds() == 10000);
    CHECK(poll_timeout::after(1s).rounding_ns == 0);
    CHECK(poll_timeout::after(0ms).milliseconds == 0);
    CHECK(poll_timeout::after(-1ms).milliseconds == 0);
    const auto large = poll_timeout::after(std::chrono::steady_clock::duration::max());
    CHECK(large.milliseconds == std::numeric_limits<int>::max());
    CHECK(large.rounding_ns == 0);
    CHECK(large.nanoseconds() == 647000000);
    CHECK(poll_timeout{}.milliseconds < 0);
}

TEST_CASE("completion index preserves descriptor order across collisions, growth and idle shrink")
{
    using namespace pace;
    io_context io;
    detail::cache_maintenance worker{std::chrono::milliseconds{0}};
    detail::socket_registry live;
    constexpr native_socket_type target = 19;
    socket_io read_op{.context = io, .fd = target, .opcode = socket_opcode::receive};
    socket_io write_op{.context = io, .fd = target, .opcode = socket_opcode::send};
    CHECK(live.empty());
    CHECK_FALSE(live.contains(target));
    live.insert(read_op);
    live.insert(write_op);
    const auto initial = live.capacity();
    std::vector<std::unique_ptr<socket_io>> pending;
    for (unsigned i = 1; i <= 1024; ++i)
    {
        const auto fd = static_cast<native_socket_type>(i * 0x10000U + target);
        pending.push_back(std::make_unique<socket_io>(io, fd, socket_opcode::receive));
        live.insert(*pending.back());
    }
    REQUIRE(live.capacity() > initial);
    std::size_t total = 0;
    live.for_each([&](const socket_io&) { ++total; });
    CHECK(total == pending.size() + 2);
    for (const auto& current : pending)
    {
        std::size_t seen = 0;
        live.for_each(
            current->fd,
            [&](const socket_io& op)
            {
                REQUIRE(&op == current.get());
                ++seen;
            }
        );
        REQUIRE(seen == 1);
    }
    for (const auto& op : pending)
    {
        REQUIRE(live.contains(op->fd));
        live.erase(*op);
        REQUIRE_FALSE(live.contains(op->fd));
        REQUIRE(!op->next);
        REQUIRE(!op->descriptor_link);
    }

    (void)worker.poll_timeout(-1);
    CHECK(live.capacity() == initial);
    std::vector<socket_io*> cancelled;
    live.for_each(
        target,
        [&](socket_io& op)
        {
            cancelled.push_back(&op);
            live.erase(op);
            op.next = &read_op; // Immediately reused by the completion queue.
        }
    );
    REQUIRE(cancelled.size() == 2);
    CHECK(cancelled[0] == &write_op);
    CHECK(cancelled[1] == &read_op);
    CHECK(live.empty());
    CHECK_FALSE(live.contains(target));

    // A reused descriptor and operation must not see retired entries.
    live.insert(write_op);
    CHECK(live.contains(target));
    CHECK_FALSE(write_op.next);
    live.erase(write_op);
    CHECK(live.empty());
}

TEST_CASE("protocol writers flush behind ready siblings before the next poll")
{
    pace::io_context io;
    std::vector<unsigned> order;
    const auto flush = [&](unsigned id) -> pace::task<void>
    {
        co_await pace::socket_completion_access::after_ready{io.yield()};
        order.push_back(id);
        require(!pace::socket_completion_access::can_defer(io), "sealed batch accepted a second deferral");
    };
    const auto sibling = [&]() -> pace::task<void>
    {
        order.push_back(0);
        co_await io.yield();
        order.push_back(3);
        io.stop();
    };
    io.spawn(flush(1));
    io.spawn(flush(2));
    io.spawn(sibling());
    io.run();
    CHECK(order == std::vector<unsigned>{0, 1, 2, 3});
}

TEST_CASE("a full protocol output batch resumes overflow immediately and observes stop")
{
    pace::io_context io;
    std::size_t immediate = 0;
    std::size_t cancelled = 0;
    const auto flush = [&]() -> pace::task<void>
    {
        try
        {
            co_await pace::socket_completion_access::after_ready{io.yield()};
            ++immediate;
        }
        catch (const std::system_error& error)
        {
            require(error.code() == std::errc::operation_canceled, "wrong stop result for queued writer");
            ++cancelled;
        }
    };
    const auto stop = [&]() -> pace::task<void>
    {
        io.stop();
        co_return;
    };
    constexpr unsigned count = 96;
    for (unsigned i = 0; i < count; ++i)
    {
        io.spawn(flush());
    }
    io.spawn(stop());
    io.run();
    CHECK(immediate > 0);
    CHECK(cancelled > 0);
    CHECK(immediate + cancelled == count);
}

TEST_CASE("a protocol-owned read watch retires exactly once on cancellation and close")
{
    pace::io_context io;
    pace::udp::socket sender(io, {"127.0.0.1", 0});
    pace::udp::socket target(io, {"127.0.0.1", 0});
    const auto fd = target.native_handle();
    unsigned interrupted = 0;
    const auto reader = [&]() -> pace::task<void>
    {
        const auto error = co_await pace::socket_completion_access::watched_read{io, fd};
        require(error.code() == std::errc::operation_canceled, "watch did not observe cancellation");
        ++interrupted;
    };
    const auto exercise = [&]() -> pace::task<void>
    {
        pace::scheduler_access::start_inline(io, reader());
        io.cancel(fd);
        io.cancel(fd);
        co_await io.yield();
        require(interrupted == 1, "duplicate completion after cancellation");

        notify(sender.native_handle(), target);
        const auto error = co_await pace::socket_completion_access::watched_read{io, fd};
        require(!error, "re-armed watch lost incoming bytes");
        drain(fd);

        pace::scheduler_access::start_inline(io, reader());
        target.close();
        co_await io.yield();
        require(interrupted == 2, "close left a registered reader");
        io.stop();
    };
    io.spawn(exercise());
    io.run();
}

TEST_CASE("backend selection reports the backend actually in use")
{
    pace::io_context io;
    if (const auto* requested = std::getenv("PACE_IO_BACKEND"); requested && std::string_view(requested) != "automatic")
    {
        const auto backend = std::string_view(pace::to_string(io.backend()));
        const std::string_view selected(requested);
        require(
            backend == selected || (selected == "io_uring" && backend == "epoll"),
            "unexpected backend substitution"
        );
    }
}

#ifdef PACE_TEST_WRAP_EPOLL
namespace
{
struct epoll_counts
{
    int target = -1;
    unsigned adds = 0;
    unsigned deletes = 0;
};

thread_local epoll_counts watched;
} // namespace

// GNU ld's --wrap=epoll_ctl requires these exact symbol names.
extern "C" int real_epoll_ctl(int, int, int, epoll_event*) asm("__real_epoll_ctl");
extern "C" int wrap_epoll_ctl(int, int, int, epoll_event*) asm("__wrap_epoll_ctl");

extern "C" int wrap_epoll_ctl(int epoll, int op, int fd, epoll_event* event)
{
    if (fd == watched.target)
    {
        watched.adds += op == EPOLL_CTL_ADD;
        watched.deletes += op == EPOLL_CTL_DEL;
    }
    return real_epoll_ctl(epoll, op, fd, event);
}

TEST_CASE("epoll protocol wakes retain a read watch but idle readiness and explicit cancellation retire it")
{
    pace::io_context io(pace::io_backend::epoll);
    pace::udp::socket sender(io, {"127.0.0.1", 0});
    pace::udp::socket target(io, {"127.0.0.1", 0});
    pace::udp::socket gate(io, {"127.0.0.1", 0});
    const auto fd = target.native_handle();
    unsigned interrupted = 0;
    const auto reader = [&]() -> pace::task<void>
    {
        const auto error = co_await pace::net::socket_wait{io, fd, false};
        require(error.code() == std::errc::operation_canceled, "read interrupted");
        ++interrupted;
    };
    const auto exercise = [&]() -> pace::task<void>
    {
        watched = {fd};
        for (unsigned i = 0; i < 8; ++i)
        {
            pace::scheduler_access::start_inline(io, reader());
            pace::socket_completion_access::interrupt_reader(io, fd);
            // A second wake sees the first completion already queued.
            pace::socket_completion_access::interrupt_reader(io, fd);
            co_await io.yield();
            require(interrupted == i + 1, "one completion per wake");
        }
        require(watched.adds == 1 && !watched.deletes, "read registration survived the wakes");

        // Now leave the socket readable with nobody reading it. Independent
        // datagrams force real poll turns even when no other work is pending.
        notify(sender.native_handle(), target);
        for (unsigned i = 0; i < 8; ++i)
        {
            notify(sender.native_handle(), gate);
            co_await io.wait_readable(gate.native_handle());
            drain(gate.native_handle());
        }
        require(watched.deletes == 1, "parked readable socket cannot spin");
        const auto error = co_await pace::net::socket_wait{io, fd, false};
        require(!error && watched.adds == 2, "next owned read sees existing input");
        drain(fd);

        pace::scheduler_access::start_inline(io, reader());
        io.cancel(fd);
        co_await io.yield();
        require(watched.deletes == 2 && interrupted == 9, "explicit cancellation releases the registration");
        io.stop();
    };
    io.spawn(exercise());
    io.run();
    watched = {};
}
#endif

#if defined(__linux__)
TEST_CASE("persistent epoll shares a burst between dispatch turns")
{
    pace::io_context io;
    pace::poller poller(true, pace::io_backend::epoll);
    pace::udp::socket sender(io, {"127.0.0.1", 0});
    std::vector<pace::udp::socket> sockets;
    for (unsigned i = 0; i < 8; ++i)
    {
        sockets.emplace_back(io, pace::udp::endpoint{"127.0.0.1", 0});
        poller.update(sockets.back().native_handle(), true, false, i);
        notify(sender.native_handle(), sockets.back());
    }

    std::array<pace::poll_event, 16> events{};
    std::set<std::uint64_t> delivered;
    while (delivered.size() < sockets.size())
    {
        const auto count = poller.wait(events, 100);
        REQUIRE(count > 0);
        CHECK(count < sockets.size());
        for (const auto& event : std::span(events).first(count))
        {
            REQUIRE(event.token < sockets.size());
            REQUIRE(delivered.insert(event.token).second);
            drain(sockets[event.token].native_handle());
        }
    }
    for (auto& socket : sockets)
    {
        poller.forget(socket.native_handle());
    }
    CHECK(poller.wait(events, 0) == 0);
}

TEST_CASE("epoll repairs a registration its caller guessed wrong")
{
    pace::io_context io;
    pace::poller poller(true, pace::io_backend::epoll);
    pace::udp::socket sender(io, {"127.0.0.1", 0});
    pace::udp::socket socket(io, {"127.0.0.1", 0});
    std::array<pace::poll_event, 16> events{};
    // The caller believes a registration exists; the kernel has none.
    poller.update(socket.native_handle(), true, false, 1, pace::poll_registration::present);
    // The caller believes there is none; the kernel has one.
    poller.update(socket.native_handle(), true, false, 2, pace::poll_registration::absent);
    notify(sender.native_handle(), socket);
    REQUIRE(poller.wait(events, 1000) == 1);
    CHECK(events[0].token == 2);
    drain(socket.native_handle());
    poller.remove(socket.native_handle(), pace::poll_registration::present);
    CHECK(poller.wait(events, 0) == 0);
}

TEST_CASE("persistent epoll keeps its batch size when registered descriptors are closed")
{
    pace::io_context io;
    pace::poller poller(true, pace::io_backend::epoll);
    // The kernel drops each of these registrations at close. The caller's record of them reaches the poller on
    // removal, or when the number is registered again.
    for (unsigned round = 0; round < 64; ++round)
    {
        const int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        REQUIRE(fd >= 0);
        poller.update(fd, true, false, 1000 + round, pace::poll_registration::absent);
        REQUIRE(::close(fd) == 0);
        if (round % 2)
        {
            poller.remove(fd, pace::poll_registration::present);
            continue;
        }
        const int next = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        REQUIRE(next >= 0);
        if (next != fd)
        {
            REQUIRE(::dup2(next, fd) == fd);
            REQUIRE(::close(next) == 0);
        }
        poller.update(fd, true, false, 2000 + round, pace::poll_registration::present);
        poller.remove(fd, pace::poll_registration::present);
        REQUIRE(::close(fd) == 0);
    }

    pace::udp::socket sender(io, {"127.0.0.1", 0});
    std::vector<pace::udp::socket> sockets;
    for (unsigned i = 0; i < 4; ++i)
    {
        sockets.emplace_back(io, pace::udp::endpoint{"127.0.0.1", 0});
        poller.update(sockets.back().native_handle(), true, false, i, pace::poll_registration::absent);
        notify(sender.native_handle(), sockets.back());
    }
    // Four registrations remain, so a wait takes two of the four ready sockets.
    std::array<pace::poll_event, 16> events{};
    CHECK(poller.wait(events, 100) == 2);
    for (auto& socket : sockets)
    {
        poller.forget(socket.native_handle());
    }
    CHECK(poller.wait(events, 0) == 0);
}
#endif

TEST_CASE("poller survives queue pressure, cancellation and descriptor reuse")
{
    pace::io_context io;
    pace::poller poller(false);
    MESSAGE("backend=" << std::string(pace::to_string(poller.backend())));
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
            require(events[n].token >= 1001 && events[n].token < 1513, "stale cancelled subscription escaped");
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
TEST_CASE("io_uring arms an early wake on the serving thread with either ring setup")
{
    using namespace pace;
    bool ring_available = false;
    for (const bool reject : {false, true})
    {
        reject_cooperative_ring = reject;
        tried_cooperative_ring = false;
        wake_arms = 0;
        poller backend(false, io_backend::io_uring);
        reject_cooperative_ring = false;
        CHECK(tried_cooperative_ring);
        if (reject && ring_available)
        {
            REQUIRE(backend.backend() == io_backend::io_uring);
        }
        if (backend.backend() != io_backend::io_uring)
        {
            continue;
        }
        ring_available = true;
        CHECK(wake_arms == 0);
        backend.wake();
        unsigned worker_arms = 0;
        std::thread worker(
            [&]
            {
                std::array<poll_event, 1> events{};
                backend.wait(events, 1000);
                backend.wait(events, 0);
                worker_arms = wake_arms;
            }
        );
        worker.join();
        // The second arm proves the worker consumed the wake that preceded the first wait.
        CHECK(worker_arms == 2);
    }
}

TEST_CASE("io_uring setup falls back when the process cannot enter the ring")
{
    deny_ring_enter = true;
    pace::poller backend(false, pace::io_backend::io_uring);
    deny_ring_enter = false;
    CHECK(backend.backend() == pace::io_backend::epoll);
}

TEST_CASE("closing TCP before a queued send resumes reports cancellation")
{
    using namespace pace;
    using namespace std::chrono_literals;
    pace::run(
        [](io_context& io) -> task<void>
        {
            if (io.backend() != io_backend::io_uring || !socket_completion_access::enabled(io, false))
            {
                co_return;
            }
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto writer = co_await tcp::connect(listener.local_endpoint());
            auto reader = co_await listener.accept();
            std::error_code write_error;
            bool finished = false;
            const auto write = [&]() -> task<void>
            {
                auto result = co_await writer.write_all(as_result, as_bytes("x"));
                write_error = result.error();
                finished = true;
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(write());
                    const auto readable = [&]() -> task<void> { co_await io.wait_readable(reader.native_handle()); };
                    // Readiness continuations run ahead of socket completions from the same poll.
                    co_await with_deadline(deadline::after(2s), readable());
                    CHECK_FALSE(finished);
                    writer.close();
                }
            );
            CHECK(write_error == std::errc::operation_canceled);
        }
    );
}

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
            require(result.error == std::errc::operation_canceled, "pending receive was cancelled by close");
        }
    );
}
#endif

TEST_CASE("io_uring matches full operation IDs across out-of-order completion and page reuse")
{
    using namespace pace;
    io_context io;
    uring_operations pending;
    const auto make = [&](std::uint64_t id)
    { return socket_io{.context = io, .fd = invalid_socket, .opcode = socket_opcode::receive, .native_id = id}; };
    constexpr auto base = (std::uint64_t{1} << 63) + 17;
    constexpr auto batch = uring_operations::batch_size;
    auto first = make(base);
    auto neighbor = make(base + 1);
    auto second = make(base + batch);
    auto peer = make(base + batch + 1);
    // A much later ID shares the low bits of the second operation.
    auto late = make(second.native_id + (std::uint64_t{1} << 32));
    for (auto* item : {&first, &neighbor, &second, &peer, &late})
    {
        pending.insert(*item);
    }
    pending.erase(second);
    CHECK_FALSE(pending.find(second.native_id));
    CHECK(pending.find(peer.native_id) == &peer);
    CHECK(pending.find(late.native_id) == &late);
    pending.erase(peer);

    auto replacement = make(base + std::uint64_t{2} * batch);
    pending.insert(replacement);
    pending.erase(first);
    CHECK_FALSE(pending.find(first.native_id));
    CHECK_FALSE(pending.find(peer.native_id));
    CHECK(pending.find(replacement.native_id) == &replacement);
    CHECK(pending.find(late.native_id) == &late);
    pending.erase(late);
    CHECK_FALSE(pending.find(late.native_id));
    CHECK(pending.find(replacement.native_id) == &replacement);
    pending.erase(replacement);
    pending.erase(neighbor);
    CHECK_FALSE(pending.find(replacement.native_id));
    CHECK_FALSE(pending.find(neighbor.native_id));
}

TEST_CASE("io_uring operation identities survive collisions and slot reuse")
{
    using namespace pace;
    io_context io;
    uring_operations pending;
    socket_io first{.context = io, .fd = invalid_socket, .opcode = socket_opcode::receive, .native_id = 17};
    socket_io second{
        .context = io,
        .fd = invalid_socket,
        .opcode = socket_opcode::receive,
        .native_id = first.native_id + uring_operations::batch_size
    };
    socket_io third{
        .context = io,
        .fd = invalid_socket,
        .opcode = socket_opcode::receive,
        .native_id = second.native_id + uring_operations::batch_size
    };

    pending.insert(first);
    pending.insert(second);
    CHECK(pending.find(first.native_id) == &first);
    pending.erase(first);
    pending.insert(third);
    CHECK(pending.find(first.native_id) == nullptr);
    CHECK(pending.find(second.native_id) == &second);
    CHECK(pending.find(third.native_id) == &third);
    pending.erase(second);
    CHECK(pending.find(second.native_id) == nullptr);
    CHECK(pending.find(third.native_id) == &third);
    pending.erase(third);
    CHECK(pending.find(third.native_id) == nullptr);
}

#if defined(__linux__) && defined(PACE_HAS_IO_URING)
TEST_CASE("io_uring submits a pending cancellation even when socket traffic fills the SQ")
{
    using namespace pace;
    io_context io(io_backend::io_uring);
    if (io.backend() != io_backend::io_uring)
    {
        return;
    }
    udp::socket receiver(io, {"127.0.0.1", 0});
    socket_io* first = nullptr;
    unsigned started = 0;
    unsigned finished = 0;
    auto receive = [&](bool track) -> task<void>
    {
        std::byte byte{};
        socket_io operation{
            .context = io,
            .fd = receiver.native_handle(),
            .opcode = socket_opcode::receive,
            .data = &byte,
            .size = 1
        };
        if (track)
        {
            first = &operation;
        }
        (void)co_await operation;
        if (track)
        {
            first = nullptr;
        }
        ++finished;
    };
    auto fill = [&]() -> task<void>
    {
        if (socket_completion_access::enabled(io, false))
        {
            // A busy worker can fill the entire SQ on every turn. Use one descriptor
            // so the test does not depend on process descriptor limits or peer timing.
            for (; started < uring_operations::batch_size; ++started)
            {
                scheduler_access::start_inline(io, receive(started == 0));
            }
            require(first && first->pending, "expected a pending receive");
            first->cancel(std::make_error_code(std::errc::operation_canceled));
            co_await io.yield();
            require(!first || first->cancel_submitted, "cancellation starved behind a full SQ");
        }
        io.stop();
    };
    io.spawn(fill());
    io.run();
    CHECK(finished == started);
}

TEST_CASE("io_uring reuses a completed socket operation registration")
{
    using namespace pace;
    io_context io(io_backend::io_uring);
    if (io.backend() != io_backend::io_uring)
    {
        return;
    }
    udp::socket receiver(io, {"127.0.0.1", 0});
    udp::socket sender(io, {"127.0.0.1", 0});
    auto read = [&]() -> task<void>
    {
        if (socket_completion_access::enabled(io, false))
        {
            notify(sender.native_handle(), receiver);
            std::byte byte{};
            const auto result = co_await socket_io{
                .context = io,
                .fd = receiver.native_handle(),
                .opcode = socket_opcode::receive,
                .data = &byte,
                .size = 1
            };
            require(result.supported && !result.error && result.value == 1, "expected a native receive");
            // The ring declines connect synchronously, so the caller regains the registration immediately.
            socket_io next{.context = io, .fd = sender.native_handle(), .opcode = socket_opcode::connect};
            bool suspended = false;
            fail_allocations = true;
            try
            {
                suspended = next.submit(std::noop_coroutine());
            }
            catch (...)
            {
                fail_allocations = false;
                throw;
            }
            fail_allocations = false;
            require(!suspended && !next.result.supported, "expected readiness fallback");
        }
        io.stop();
    };
    io.spawn(read());
    io.run();
}

TEST_CASE("io_uring drains pending receives when inbox promotion runs out of memory")
{
    using namespace pace;
    using namespace std::chrono_literals;
    io_context io(io_backend::io_uring);
    if (io.backend() != io_backend::io_uring)
    {
        return;
    }
    udp::socket receiver(io, {"127.0.0.1", 0});
    socket_io* pending = nullptr;
    bool resumed = false;
    auto read = [&]() -> task<void>
    {
        std::byte byte{};
        socket_io operation{
            .context = io,
            .fd = receiver.native_handle(),
            .opcode = socket_opcode::receive,
            .data = &byte,
            .size = 1
        };
        pending = &operation;
        (void)co_await operation;
        pending = nullptr;
        resumed = true;
    };
    const auto flood_inbox = [&]() -> task<void>
    {
        co_await io.sleep_for(2ms);
        require(pending && pending->pending, "test requires a pending kernel receive");
        std::thread producer(
            [&]
            {
                for (int i = 0; i < 1024; ++i)
                {
                    io.post([] {});
                }
            }
        );
        producer.join();
        fail_allocations = true;
    };
    bool supports_completion = false;
    const auto start = [&]() -> task<void>
    {
        supports_completion = socket_completion_access::enabled(io, false);
        if (supports_completion)
        {
            io.spawn(read());
            io.spawn(flood_inbox());
        }
        else
        {
            io.stop();
        }
        co_return;
    };
    io.spawn(start());
    bool failed = false;
    try
    {
        io.run();
    }
    catch (const std::bad_alloc&)
    {
        failed = true;
    }
    catch (...)
    {
        fail_allocations = false;
        throw;
    }
    fail_allocations = false;
    if (!supports_completion)
    {
        return;
    }
    REQUIRE(failed);
    REQUIRE(pending);
    CHECK_FALSE(pending->pending);
    CHECK_FALSE(resumed);
}

TEST_CASE("io_uring reports lost completions without retiring the pending buffers")
{
    using namespace pace;
    using namespace std::chrono_literals;
    io_context probe(io_backend::io_uring);
    if (probe.backend() != io_backend::io_uring)
    {
        return;
    }
    // The child intentionally retains the context and its request storage.
    const auto child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0)
    {
        ::alarm(5);
        bool destroyed = false, reported = false, completed_io = false;
        {
            io_context io(io_backend::io_uring);
            auto receive = [&]() -> task<void>
            {
                completed_io = socket_completion_access::enabled(io, false);
                if (!completed_io)
                {
                    io.stop();
                    co_return;
                }
                struct lifetime
                {
                    bool& destroyed;
                    ~lifetime()
                    {
                        destroyed = true;
                    }
                } guard{destroyed};
                auto receiver = udp::bind(io, {"127.0.0.1", 0});
                std::byte byte{};
                auto fault = io.call_after(2ms, [] { lose_completion = true; });
                (void)co_await socket_io{
                    .context = io,
                    .fd = receiver.native_handle(),
                    .opcode = socket_opcode::receive,
                    .data = &byte,
                    .size = 1
                };
            };
            io.spawn(receive());
            try
            {
                io.run();
            }
            catch (const std::system_error& error)
            {
                reported = error.code().value() == EBADR
                           && std::string_view(error.what()).find("lost completion") != std::string_view::npos;
            }
        }
        ::_exit(!completed_io || (reported && !destroyed) ? 0 : 1);
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE(
    "io_uring falls back to single-shot accept when the kernel rejects multishot"
    * doctest::skip(std::getenv("PACE_TEST_URING_MULTISHOT") == nullptr)
)
{
    using namespace pace;
    using namespace std::chrono_literals;
    const auto exercise = [](io_context& io) -> task<void>
    {
        require(io.backend() == io_backend::io_uring, "test requires an io_uring ring");
        auto listener = tcp::listen(io, {"127.0.0.1", 0});
        auto client = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
        reject_multishot = true;
        auto connection = co_await listener.accept();
        CHECK_FALSE(std::exchange(reject_multishot, false));
        REQUIRE(connection.is_open());
    };
    pace::run([&](io_context& io) { return with_deadline(deadline::after(2s), exercise(io)); });
}

TEST_CASE(
    "io_uring TCP sends leave socket-global zero-copy disabled"
    * doctest::skip(std::getenv("PACE_TCP_ZEROCOPY") == nullptr)
)
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            if (io.backend() != io_backend::io_uring || !socket_completion_access::enabled(io, false))
            {
                co_return;
            }
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto sender = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
            auto receiver = co_await listener.accept();
            std::string payload(64 * 1024, 'z');
            socket_io operation{
                .context = io,
                .fd = sender.native_handle(),
                .opcode = socket_opcode::send,
                .data = payload.data(),
                .size = static_cast<unsigned>(payload.size()),
                .flags = MSG_NOSIGNAL,
                .allow_zero_copy = true
            };
            const auto outcome = co_await operation;
            REQUIRE(outcome.supported);
            REQUIRE_FALSE(outcome.error);
            REQUIRE(outcome.value > 0);
            const std::string_view mode = std::getenv("PACE_TCP_ZEROCOPY");
            if (mode == "uring" && std::getenv("PACE_TEST_URING_MULTISHOT"))
            {
                CHECK(operation.zero_copy);
            }
            int enabled = 0;
            socklen_t length = sizeof(enabled);
            REQUIRE(::getsockopt(sender.native_handle(), SOL_SOCKET, SO_ZEROCOPY, &enabled, &length) == 0);
            CHECK(enabled == 0);
            const auto echoed = co_await receiver.read_exact(static_cast<std::size_t>(outcome.value));
            CHECK(std::ranges::equal(echoed, as_bytes(std::string_view(payload).substr(0, echoed.size()))));
        }
    );
}

TEST_CASE("io_uring checks ownership in memory with a PID fallback")
{
    bool available = false;
#ifdef MADV_WIPEONFORK
    void* page = ::mmap(nullptr, 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    REQUIRE(page != MAP_FAILED);
    available = ::madvise(page, 1, MADV_WIPEONFORK) == 0;
    REQUIRE(::munmap(page, 1) == 0);
#endif
    for (const bool reject : {false, true})
    {
        reject_fork_marker = reject;
        has_fork_marker = false;
        pace::poller poller(false, pace::io_backend::io_uring);
        reject_fork_marker = false;
        if (poller.backend() != pace::io_backend::io_uring)
        {
            return;
        }
        CHECK(has_fork_marker == (available && !reject));
        pid_queries = 0;
        poller.check_process();
        poller.check_process();
        CHECK(pid_queries == (has_fork_marker ? 0U : 2U));
    }
}

TEST_CASE("a child cannot drive its parent's io_uring context")
{
    using namespace pace;
    io_context io(io_backend::io_uring);
    if (io.backend() != io_backend::io_uring)
    {
        return;
    }
    const auto child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0)
    {
        io.stop();
        try
        {
            io.run();
        }
        catch (const std::system_error& error)
        {
            ::_exit(error.code() == std::errc::operation_not_permitted ? 0 : 1);
        }
        ::_exit(2);
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    bool ran = false;
    const auto work = [&]() -> task<void>
    {
        ran = true;
        io.stop();
        co_return;
    };
    io.spawn(work());
    io.run();
    CHECK(ran);
}
#endif

#ifndef _WIN32
TEST_CASE("a fork child that releases a socket leaves the parent's registration alone")
{
    using namespace pace;
    io_context io;
    std::array<int, 2> ends{-1, -1};
    REQUIRE(::pipe(ends.data()) == 0);
    REQUIRE(::fcntl(ends[0], F_SETFL, ::fcntl(ends[0], F_GETFL) | O_NONBLOCK) == 0);
    bool resumed = false;
    int child_status = -1;
    const auto reader = [&]() -> task<void>
    {
        co_await io.wait_readable(ends[0]);
        resumed = true;
        io.stop();
    };
    const auto parent = [&]() -> task<void>
    {
        // The reader is parked by now: it was spawned first.
        const auto child = ::fork();
        if (child == 0)
        {
            // What a child does on its way to exec or exit: sockets close, the context is told to stop.
            io.release_socket(ends[0]);
            io.stop();
            ::_exit(0);
        }
        require(child > 0, "fork");
        require(::waitpid(child, &child_status, 0) == child, "waitpid");
        require(::write(ends[1], "x", 1) == 1, "pipe write");
        co_return;
    };
    io.spawn(reader());
    io.spawn(parent());
    auto timeout = io.call_after(std::chrono::seconds(5), [&] { io.stop(); });
    io.run();
    io.release_socket(ends[0]);
    ::close(ends[0]);
    ::close(ends[1]);
    CHECK(WIFEXITED(child_status));
    CHECK(WEXITSTATUS(child_status) == 0);
    CHECK(resumed);
}

TEST_CASE("a fork child can neither run nor damage its parent's context")
{
    using namespace pace;
    // The descriptors the context opens are the numbers that were free before and are in use after.
    constexpr int scanned = 256;
    const auto open_numbers = []
    {
        std::set<int> numbers;
        for (int fd = 0; fd < scanned; ++fd)
        {
            if (::fcntl(fd, F_GETFD) != -1)
            {
                numbers.insert(fd);
            }
        }
        return numbers;
    };
    const auto before = open_numbers();
    auto io = std::make_unique<io_context>();
    if (io->backend() == io_backend::io_uring)
    {
        return; // Covered by the io_uring tests.
    }
    std::vector<int> owned;
    for (const int fd : open_numbers())
    {
        if (!before.contains(fd))
        {
            owned.push_back(fd);
        }
    }
    REQUIRE_FALSE(owned.empty());
    const auto child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0)
    {
        try
        {
            io->run();
            ::_exit(2);
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::operation_not_permitted)
            {
                ::_exit(1);
            }
        }
        catch (...)
        {
            ::_exit(1);
        }
        // A kqueue is not inherited, so its number is free here. Whatever takes it must survive the context.
        const int null = ::open("/dev/null", O_RDONLY);
        std::vector<int> reused;
        for (const int fd : owned)
        {
            if (fd != null && ::fcntl(fd, F_GETFD) == -1)
            {
                if (::dup2(null, fd) != fd)
                {
                    ::_exit(3);
                }
                reused.push_back(fd);
            }
        }
        io->stop();
        io.reset();
        for (const int fd : reused)
        {
            if (::fcntl(fd, F_GETFD) == -1)
            {
                ::_exit(4);
            }
        }
        ::_exit(0);
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    bool ran = false;
    const auto work = [&]() -> task<void>
    {
        ran = true;
        io->stop();
        co_return;
    };
    io->spawn(work());
    io->run();
    CHECK(ran);
}
#endif

#ifdef _WIN64
TEST_CASE("IOCP keeps UDP payload and ancillary truncation flags distinct")
{
    using namespace pace;
    pace::run(
        [](io_context& io) -> task<void>
        {
            if (io.backend() != io_backend::iocp || !socket_completion_access::enabled(io, false))
            {
                co_return;
            }
            auto receiver = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            GUID extension = WSAID_WSARECVMSG;
            LPFN_WSARECVMSG receive = nullptr;
            DWORD returned = 0;
            REQUIRE(
                ::WSAIoctl(
                    receiver.native_handle(),
                    SIO_GET_EXTENSION_FUNCTION_POINTER,
                    &extension,
                    sizeof(extension),
                    &receive,
                    sizeof(receive),
                    &returned,
                    nullptr,
                    nullptr
                )
                == 0
            );

            for (const bool control_truncated : {false, true})
            {
                sockaddr_storage peer{};
                alignas(WSACMSGHDR) std::array<char, 128> control{};
                std::array<char, 8> data{};
                const ULONG capacity = control_truncated ? 8 : 1;
                WSABUF buffer{capacity, data.data()};
                WSAMSG message{};
                message.name = reinterpret_cast<sockaddr*>(&peer);
                message.namelen = sizeof(peer);
                message.lpBuffers = &buffer;
                message.dwBufferCount = 1;
                message.Control = {control_truncated ? 1UL : static_cast<ULONG>(control.size()), control.data()};

                socket_io operation{
                    .context = io,
                    .fd = receiver.native_handle(),
                    .opcode = socket_opcode::receive_message,
                    .data = &message,
                    .size = capacity,
                    .receive_message = receive
                };
                sockaddr_in destination{};
                destination.sin_family = AF_INET;
                destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                destination.sin_port = htons(receiver.local_endpoint().port);
                auto send = io.call_after(
                    std::chrono::milliseconds(2),
                    [&]
                    {
                        require(
                            ::sendto(
                                sender.native_handle(),
                                "xy",
                                2,
                                0,
                                reinterpret_cast<const sockaddr*>(&destination),
                                sizeof(destination)
                            ) == 2,
                            "send UDP truncation marker"
                        );
                    }
                );
                auto outcome = co_await operation;
                REQUIRE(outcome.supported);
                REQUIRE_FALSE(outcome.error);
                CHECK(((message.dwFlags & MSG_CTRUNC) != 0) == control_truncated);
                CHECK(((message.dwFlags & MSG_TRUNC) != 0) == !control_truncated);
                if (!control_truncated)
                {
                    CHECK(outcome.value == 1);
                }
            }
        }
    );
}
#endif
