#include <pace/net/udp.hpp>
#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include "net/socket_address.hpp"
#if defined(__linux__)
#include "net/udp_batch.hpp"

#include <net/if.h>
#include <sys/ioctl.h>
#endif
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using namespace std::chrono_literals;

using pace::test::require;

void check_small_reply(const pace::udp::packet& packet, pace::resource_profile profile)
{
    require(pace::as_string_view(packet.data) == "reply" && !packet.truncated, "owned UDP reply");
    const bool compact = profile != pace::resource_profile::throughput;
    require(compact ? packet.data.capacity() < 4096 : packet.data.capacity() >= 65536, "owned UDP reply capacity");
}

pace::task<void> owned_packets(pace::io_context& io)
{
    auto receiver = pace::udp::bind({"127.0.0.1", 0});
    auto sender = pace::udp::open(io);
    auto pending = sender.send(pace::as_bytes(std::string("a\0b", 3)), receiver.local_endpoint());
    co_await io.yield();
    require((co_await std::move(pending)) == 3, "owned UDP lazy send");
    auto packet = co_await receiver.receive(3);
    require(
        pace::as_string_view(packet.data) == std::string_view("a\0b", 3) && !packet.truncated
            && packet.sender.port == sender.local_endpoint().port,
        "owned UDP packet/source"
    );
    co_await receiver.send(pace::as_bytes("reply"), packet.sender);
    check_small_reply(co_await sender.receive(), io.profile());
    co_await sender.send(pace::as_bytes(""), receiver.local_endpoint());
    auto empty = co_await receiver.receive();
    require(empty.data.empty() && !empty.truncated, "empty UDP packet is not EOF");
    if (io.profile() != pace::resource_profile::throughput)
    {
        require(empty.data.capacity() < 4096, "empty UDP packet retained a full receive window");
    }
    const std::array<std::byte, 3072> payload{};
    // Low CPU reuses only the default window. A custom 4 KiB window still follows its own compaction policy.
    for (const std::size_t size : {256, 257, 1024, 1025})
    {
        const auto bytes = std::span(payload).first(size);
        co_await sender.send_to(bytes, receiver.local_endpoint());
        const auto datagram = co_await receiver.receive(4096);
        const bool compact = (io.profile() == pace::resource_profile::low_memory && size <= 1024)
                             || (io.profile() == pace::resource_profile::balanced && size <= 256);
        require(std::ranges::equal(datagram.data, bytes) && !datagram.truncated, "UDP compaction boundary payload");
        require((datagram.data.capacity() < 4096) == compact, "UDP compaction boundary");
    }
    co_await sender.send_to(payload, receiver.local_endpoint());
    auto large = co_await receiver.receive(4096);
    require(
        std::ranges::equal(large.data, payload) && !large.truncated && large.data.capacity() >= 4096,
        "owned UDP packet that fills most of the receive window should keep its allocation"
    );
    co_await sender.send(pace::as_bytes("123456"), receiver.local_endpoint());
    auto cut = co_await receiver.receive(3);
    require(pace::as_string_view(cut.data) == "123" && cut.truncated, "owned UDP truncation flag");
    for (auto capacity : {std::size_t{0}, std::size_t{65537}})
    {
        bool rejected = false;
        try
        {
            (void)co_await receiver.receive(capacity);
        }
        catch (const std::logic_error&)
        {
            rejected = true;
        }
        require(rejected, "owned receive invalid allocation bound");
    }
    auto timeout = io.call_after(1ms, [&] { receiver.close(); });
    bool cancelled = false;
    try
    {
        (void)co_await receiver.receive();
    }
    catch (const std::system_error& error)
    {
        cancelled = error.code() == std::errc::operation_canceled;
    }
    require(cancelled, "owned receive lost cancellation");
    io.stop();
}

pace::task<void> interleaved_owned_receives(pace::io_context& io)
{
    auto sender = pace::udp::bind(io, {"127.0.0.1", 0});
    auto first = pace::udp::bind(io, {"127.0.0.1", 0});
    auto middle = pace::udp::bind(io, {"127.0.0.1", 0});
    auto last = pace::udp::bind(io, {"127.0.0.1", 0});
    // Some loopback UDP send buffers are smaller than the 16 KiB compaction boundary.
    const int window = 65536;
    const auto* size = reinterpret_cast<const char*>(&window);
    require(::setsockopt(sender.native_handle(), SOL_SOCKET, SO_SNDBUF, size, sizeof(window)) == 0, "UDP send buffer");
    require(::setsockopt(last.native_handle(), SOL_SOCKET, SO_RCVBUF, size, sizeof(window)) == 0, "UDP receive buffer");
    pace::cancellation_source stop;
    auto cancelled = [&]() -> pace::task<void>
    {
        try
        {
            (void)co_await pace::with_cancellation(stop.token(), middle.receive());
            throw std::runtime_error("cancelled UDP receive completed");
        }
        catch (const std::system_error& error)
        {
            require(error.code() == std::errc::operation_canceled, "wrong UDP cancellation error");
        }
    };
    co_await pace::with_task_group(
        [&](pace::task_group& group) -> pace::task<void>
        {
            auto left = group.spawn(first.receive());
            auto pending = group.spawn(cancelled());
            auto right = group.spawn(last.receive());
            co_await io.yield(); // All three receives have started, with no packets sent yet.
            co_await sender.send_to(pace::as_bytes("first"), first.local_endpoint());
            const auto small = co_await std::move(left);
            stop.request_cancellation();
            co_await std::move(pending);

            // Reuse the cancelled socket while the last receive still waits on its own port.
            auto retry = group.spawn(middle.receive());
            co_await io.yield();
            const std::string above(16385, 'a');
            co_await sender.send_to(pace::as_bytes(above), last.local_endpoint());
            const auto large = co_await std::move(right);
            require(large.data.capacity() >= 65536, "large owned packet lost its receive window");
            co_await sender.send_to(pace::as_bytes("retry"), middle.local_endpoint());
            const auto resumed = co_await std::move(retry);
            const std::string at_limit(16384, 'b');
            co_await sender.send_to(pace::as_bytes(at_limit), last.local_endpoint());
            const auto compact = co_await last.receive();
            require(compact.data.capacity() < 65536, "16 KiB owned packet kept its receive window");
            co_await sender.send_to(pace::as_bytes("reply"), first.local_endpoint());
            check_small_reply(co_await first.receive(), io.profile());

            // Test all retained values after the worker has reused the spare again.
            const auto source = sender.local_endpoint();
            auto check = [&](const pace::udp::packet& value, std::string_view expected)
            {
                require(
                    !value.truncated && value.sender.port == source.port && value.sender.address == source.address
                        && pace::as_string_view(value.data) == expected,
                    "reusing an owned UDP window changed a retained packet or its source"
                );
            };
            check(small, "first");
            check(resumed, "retry");
            check(large, above);
            check(compact, at_limit);
        }
    );
    io.stop();
}

pace::task<void> exchange_replies(std::shared_ptr<pace::udp::socket> peer)
{
    auto other = pace::udp::bind(peer->context(), {"127.0.0.1", 0});
    for (unsigned i = 0; i < 2; ++i)
    {
        auto request = co_await peer->receive(16);
        require(pace::as_string_view(request.data) == "request", "UDP exchange request");
        co_await other.send_to(pace::as_bytes("unrelated"), request.sender);
        co_await peer->send_to(pace::as_bytes("reply"), request.sender);
    }
}

pace::task<void> exchange_filtered(pace::io_context& io)
{
    auto peer = std::make_shared<pace::udp::socket>(io, pace::udp::endpoint{"127.0.0.1", 0});
    const auto endpoint = peer->local_endpoint();
    io.spawn(exchange_replies(peer));
    auto reply =
        co_await pace::udp::async_exchange(endpoint, pace::as_bytes("request"), {.context = &io, .max_reply_size = 3});
    require(
        pace::as_string_view(reply.data) == "rep" && reply.truncated && reply.sender.port == endpoint.port,
        "UDP exchange must preserve source filtering and truncation"
    );
    auto full = co_await pace::udp::async_exchange(endpoint, pace::as_bytes("request"), {.context = &io});
    require(full.sender.port == endpoint.port, "owned UDP exchange reply source");
    check_small_reply(full, io.profile());
    io.stop();
}

pace::task<void> roundtrip(pace::io_context& io)
{
    pace::udp::socket receiver(io, {"127.0.0.1", 0}), sender(io, {"127.0.0.1", 0});
    auto destination = receiver.local_endpoint();
    const auto source = sender.local_endpoint();
    sender.set_broadcast();
    sender.set_broadcast(false);
    std::string data("a\0b\xff", 4);
    require(co_await sender.send_to(pace::as_bytes(data), destination) == data.size(), "send length");
    std::array<char, 16> buffer{};
    auto packet = co_await receiver.receive_from(pace::as_writable_bytes(buffer));
    require(
        packet.size == data.size() && !packet.truncated && std::string_view(buffer.data(), packet.size) == data,
        "binary datagram mismatch"
    );
    require(packet.sender.address == source.address && packet.sender.port == source.port, "sender endpoint");
    co_await receiver.send_to(pace::as_bytes("reply"), packet.sender);
    require((co_await sender.receive_from(pace::as_writable_bytes(buffer))).size == 5, "reply");
    co_await sender.send_to(pace::as_bytes(std::string_view{}), destination);
    require(
        (co_await receiver.receive_from(pace::as_writable_bytes(buffer))).size == 0,
        "zero datagram must not mean EOF"
    );
    co_await sender.send_to(pace::as_bytes("123456789"), destination);
    auto cut = co_await receiver.receive_from(pace::as_writable_bytes(std::span<char>(buffer.data(), 3)));
    require(cut.size == 3 && cut.truncated && std::string_view(buffer.data(), 3) == "123", "truncated datagram");
    co_await sender.send_to(pace::as_bytes("next"), destination);
    packet = co_await receiver.receive_from(pace::as_writable_bytes(buffer));
    require(packet.size == 4 && !packet.truncated && std::string_view(buffer.data(), 4) == "next", "datagram boundary");
    std::string oversized(65508, 'x');
    bool rejected = false;
    try
    {
        co_await sender.send_to(pace::as_bytes(oversized), destination);
    }
    catch (const std::system_error& e)
    {
        rejected = e.code() == std::errc::message_size;
    }
    require(rejected, "oversize send");
    rejected = false;
    try
    {
        co_await receiver.receive_from(pace::as_writable_bytes(std::span<char>{}));
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "empty receive buffer");
    pace::udp::socket moved(std::move(sender));
    require(moved.is_open() && !sender.is_open(), "move transfers ownership");
    moved.close();
    moved.close();
    rejected = false;
    try
    {
        co_await moved.send_to(pace::as_bytes("x"), destination);
    }
    catch (const std::system_error& e)
    {
        rejected = e.code() == std::errc::bad_file_descriptor;
    }
    require(rejected, "closed socket");
    io.stop();
}

pace::task<void> packet_information(pace::io_context& io, bool ipv6)
{
    const std::string address = ipv6 ? "::1" : "127.0.0.1";
    pace::udp::socket listener(io, {ipv6 ? "::" : "0.0.0.0", 0}, {.packet_info = true});
    pace::udp::socket client(io, {address, 0}, {.packet_info = true});
    pace::udp::endpoint destination{address, listener.local_endpoint().port};
    pace::udp::packet_info sent;
#if !defined(_WIN32) || (defined(IP_ECN) && defined(IPV6_ECN))
    sent.ecn = 2;
#endif
    co_await client.send_to(pace::as_bytes("request"), destination, sent);
    pace::udp::packet_info received;
    std::array<std::byte, 16> bytes{};
    const auto request = co_await listener.receive_from(bytes, received);
    require(received.local_address == address, "UDP wildcard destination address");
    require(received.ecn == sent.ecn, "UDP ECN round trip");
    // Reply from the address the client contacted.
    co_await listener.send_to(std::span(bytes).first(request.size), request.sender, received);
    auto reply = co_await client.receive_from(bytes, received);
    require(reply.sender.address == address && reply.size == 7 && received.ecn == sent.ecn, "UDP reply metadata");
    io.stop();
}

pace::task<void> batched_datagrams(pace::io_context& io)
{
    pace::udp::socket receiver(io, {"::1", 0}), sender(io);
    const auto addr = receiver.local_endpoint();
    const std::array<pace::udp::outgoing_datagram, 3> outgoing{
        {{pace::as_bytes("first"), addr}, {{}, addr}, {pace::as_bytes("last"), addr}}
    };
    std::size_t sent = 0;
    while (sent < outgoing.size())
    {
        sent += co_await sender.send_batch(std::span(outgoing).subspan(sent));
    }
    std::array<std::array<std::byte, 4>, 3> storage{};
    std::array<pace::udp::incoming_datagram, 3> slots{{{storage[0]}, {storage[1]}, {storage[2]}}};
    std::size_t read = 0;
    while (read < slots.size())
    {
        read += co_await receiver.receive_batch(std::span(slots).subspan(read));
    }
    require(
        slots[0].received.size == 4 && slots[0].received.truncated && pace::as_string_view(storage[0]) == "firs",
        "batch truncation"
    );
    require(slots[1].received.size == 0 && !slots[1].received.truncated, "empty batch datagram");
    require(
        slots[2].received.sender.port == sender.local_endpoint().port && pace::as_string_view(storage[2]) == "last",
        "batch order"
    );
    io.stop();
}

#if defined(__linux__)                                                                                                 \
    || (defined(UDP_SEND_MSG_SIZE) && defined(UDP_RECV_MAX_COALESCED_SIZE) && defined(UDP_COALESCED_INFO))
pace::task<void> segmented_datagrams(pace::io_context& io)
{
    pace::udp::socket receiver(io, {"127.0.0.1", 0}, {.coalesce = true});
    pace::udp::socket sender(io);
    const auto bytes = pace::as_bytes("aaaabbbbcc");
    pace::udp::packet_info segments;
    segments.segment_size = 4;
    co_await sender.send_to(bytes, receiver.local_endpoint(), segments);
    std::array<std::byte, 32> storage{};
    pace::udp::packet_info received;
    std::string payload;
    unsigned datagrams = 0;
    while (payload.size() < bytes.size())
    {
        const auto result = co_await receiver.receive_from(storage, received);
        require(!result.truncated && result.size > 0, "segmented UDP receive");
        if (received.segment_size)
        {
            require(received.segment_size == 4, "GRO segment size");
            datagrams += static_cast<unsigned>((result.size + 3) / 4);
        }
        else
        {
            require(result.size <= 4, "unsplit GSO payload");
            ++datagrams;
        }
        payload += pace::as_string_view(std::span(storage).first(result.size));
    }
    require(datagrams == 3 && payload == pace::as_string_view(bytes), "UDP segment boundaries and payload");
    io.stop();
}
#endif

pace::task<void> ipv6_roundtrip(pace::io_context& io)
{
    using pace::address_family;
    pace::udp::socket receiver(io, {"::1", 0}), sender(io);
    const auto destination = receiver.local_endpoint();
    require(
        destination.family == address_family::ipv6 && destination.address == "::1" && destination.port != 0
            && destination.scope_id == 0,
        "IPv6 bound UDP endpoint"
    );
    const std::string payload("IPv6\0UDP", 8);
    co_await sender.send_to(pace::as_bytes(payload), destination); // First send chooses IPv6.
    const auto source = sender.local_endpoint();
    require(source.family == address_family::ipv6 && source.port != 0, "IPv6 UDP automatic bind");
    std::array<char, 32> bytes{};
    auto packet = co_await receiver.receive_from(pace::as_writable_bytes(bytes));
    require(
        packet.sender.family == address_family::ipv6 && packet.sender.address == "::1"
            && packet.sender.port == source.port && packet.sender.scope_id == 0 && packet.size == payload.size()
            && std::string_view(bytes.data(), packet.size) == payload,
        "IPv6 UDP payload and source inspection"
    );
    co_await receiver.send_to(pace::as_bytes("reply"), packet.sender);
    require((co_await sender.receive_from(pace::as_writable_bytes(bytes))).size == 5, "IPv6 UDP reply");
    co_await sender.send_to(pace::as_bytes(std::string_view{}), destination);
    require((co_await receiver.receive_from(pace::as_writable_bytes(bytes))).size == 0, "IPv6 empty datagram");
    co_await sender.send_to(pace::as_bytes("truncated"), destination);
    packet = co_await receiver.receive_from(pace::as_writable_bytes(std::span<char>(bytes).first(3)));
    require(
        packet.truncated && packet.size == 3 && packet.sender.family == address_family::ipv6,
        "IPv6 datagram truncation"
    );
    bool rejected = false;
    try
    {
        co_await sender.send_to(pace::as_bytes("wrong family"), {"127.0.0.1", destination.port});
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::address_family_not_supported;
    }
    require(rejected, "selected UDP socket family must not change");
    rejected = false;
    try
    {
        receiver.set_broadcast();
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::operation_not_supported;
    }
    require(rejected, "IPv6 UDP broadcast must be rejected");
    pace::udp::socket moved(std::move(sender));
    pace::udp::socket assigned(io);
    assigned = std::move(moved);
    require(
        assigned.local_endpoint().family == address_family::ipv6 && assigned.local_endpoint().port == source.port,
        "IPv6 UDP move ownership"
    );
    co_await assigned.send_to(pace::as_bytes("moved"), destination);
    require((co_await receiver.receive_from(pace::as_writable_bytes(bytes))).size == 5, "IPv6 UDP send after move");
    pace::udp::socket fixed(io, address_family::ipv6);
    const auto handle = fixed.native_handle();
    fixed.bind({"::1", 0});
    require(fixed.native_handle() == handle, "explicit UDP family changed native handle");
    co_await fixed.send_to(pace::as_bytes("fixed"), destination);
    require((co_await receiver.receive_from(pace::as_writable_bytes(bytes))).size == 5, "explicit IPv6 UDP socket");
    io.stop();
}

pace::task<void> ipv6_wildcards(pace::io_context& io)
{
    using pace::address_family;
    // The port is free on IPv6 but may be in use on IPv4: try another one until both families can own it.
    std::optional<pace::udp::socket> v6_socket, v4_socket;
    for (int attempt = 0; attempt < 16 && !v4_socket; ++attempt)
    {
        v6_socket.emplace(io, pace::udp::endpoint{"::", 0});
        try
        {
            v4_socket.emplace(io, pace::udp::endpoint{"0.0.0.0", v6_socket->local_endpoint().port});
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::address_in_use && error.code() != std::errc::permission_denied)
            {
                throw;
            }
        }
    }
    require(v4_socket.has_value(), "no UDP port free on both IPv4 and IPv6");
    auto& only_v6 = *v6_socket;
    auto& v4 = *v4_socket;
    const auto local = only_v6.local_endpoint();
    require(local.address == "::" && local.family == address_family::ipv6, "IPv6 UDP wildcard");
    int only = 0;
    pace::net::socket_address_length length = sizeof(only);
    require(
        ::getsockopt(only_v6.native_handle(), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&only), &length) == 0
            && only == 1,
        "UDP IPv6-only default"
    );
    pace::udp::socket sender6(io, {"::1", 0}), sender4(io, {"127.0.0.1", 0});
    co_await sender6.send_to(pace::as_bytes("v6"), {"::1", local.port});
    co_await sender4.send_to(pace::as_bytes("v4"), {"127.0.0.1", local.port});
    std::array<char, 16> bytes{};
    require(
        (co_await only_v6.receive_from(pace::as_writable_bytes(bytes))).sender.family == address_family::ipv6,
        "IPv6-only UDP receives IPv6"
    );
    require(
        (co_await v4.receive_from(pace::as_writable_bytes(bytes))).sender.family == address_family::ipv4,
        "separate IPv4 UDP port receives IPv4"
    );

    pace::udp::socket dual(io, {"::", 0}, {.ipv6_only = false});
    const auto port = dual.local_endpoint().port;
    co_await sender6.send_to(pace::as_bytes("ipv6"), {"::1", port});
    require(
        (co_await dual.receive_from(pace::as_writable_bytes(bytes))).sender.address == "::1",
        "dual-stack UDP receives IPv6"
    );
    co_await sender4.send_to(pace::as_bytes("ipv4"), {"127.0.0.1", port});
    auto packet = co_await dual.receive_from(pace::as_writable_bytes(bytes));
    require(
        packet.sender.family == address_family::ipv6 && packet.sender.address == "::ffff:127.0.0.1",
        "dual-stack UDP preserves mapped peer"
    );
    co_await dual.send_to(pace::as_bytes("reply"), packet.sender);
    require(
        (co_await sender4.receive_from(pace::as_writable_bytes(bytes))).sender.family == address_family::ipv4,
        "dual-stack UDP mapped reply"
    );
    co_await dual.send_to(pace::as_bytes("mapped"), sender4.local_endpoint());
    require(
        (co_await sender4.receive_from(pace::as_writable_bytes(bytes))).size == 6,
        "dual-stack UDP converts IPv4 destination"
    );
    io.stop();
}

pace::task<void> ipv6_validation(pace::io_context& io)
{
    using pace::address_family;
    for (const pace::udp::endpoint& endpoint :
         {pace::udp::endpoint{"::1", 1, address_family::ipv4},
          pace::udp::endpoint{"127.0.0.1", 1, address_family::ipv6},
          pace::udp::endpoint{"127.0.0.1", 1, address_family::unspecified, 1},
          pace::udp::endpoint{"::1%1", 1},
          pace::udp::endpoint{"fe80::1%lo", 1},
          pace::udp::endpoint{"[::1]", 1},
          pace::udp::endpoint{"::gg", 1},
          pace::udp::endpoint{"::1", 1, static_cast<address_family>(99)}})
    {
        bool rejected = false;
        try
        {
            pace::udp::socket invalid(io, endpoint);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "invalid UDP bind endpoint accepted");
        pace::udp::socket sender(io);
        rejected = false;
        try
        {
            co_await sender.send_to(pace::as_bytes("invalid"), endpoint);
        }
        catch (const std::invalid_argument&)
        {
            rejected = true;
        }
        require(rejected, "invalid UDP destination accepted");
    }
    pace::udp::socket fixed(io, address_family::ipv4);
    bool rejected = false;
    try
    {
        co_await fixed.send_to(pace::as_bytes("wrong family"), {"::1", 1});
    }
    catch (const std::system_error& error)
    {
        rejected = error.code() == std::errc::address_family_not_supported;
    }
    require(rejected, "explicit IPv4 UDP socket accepted IPv6 destination");
    rejected = false;
    try
    {
        pace::udp::socket invalid(io, {"127.0.0.1", 0}, {.ipv6_only = false});
    }
    catch (const std::invalid_argument&)
    {
        rejected = true;
    }
    require(rejected, "dual-stack UDP option on IPv4 accepted");
    io.stop();
}

pace::task<void> receive_wait(pace::udp::socket& socket, bool& cancelled)
{
    std::array<char, 1> buffer{};
    try
    {
        co_await socket.receive_from(pace::as_writable_bytes(buffer));
    }
    catch (const std::system_error& e)
    {
        cancelled = e.code() == std::errc::operation_canceled;
    }
}

pace::task<void> cancel_wait(pace::udp::socket& socket, bool close, bool& duplicate)
{
    auto& io = socket.context();
    co_await io.yield();
    std::array<char, 1> buffer{};
    try
    {
        co_await socket.receive_from(pace::as_writable_bytes(buffer));
    }
    catch (const std::logic_error&)
    {
        duplicate = true;
    }
    if (close)
    {
        socket.close();
    }
    else
    {
        io.stop();
    }
    co_await io.yield();
    io.stop();
}

void run(pace::io_context& io)
{
    std::atomic<bool> done{false}, timed_out{false};
    std::thread watchdog(
        [&]
        {
            for (unsigned i = 0; i < 500 && !done; ++i)
            {
                std::this_thread::sleep_for(10ms);
            }
            if (!done)
            {
                timed_out = true;
                io.stop();
            }
        }
    );
    try
    {
        io.run();
    }
    catch (...)
    {
        done = true;
        watchdog.join();
        throw;
    }
    done = true;
    watchdog.join();
    require(!timed_out, "UDP test watchdog timed out");
}
} // namespace

TEST_CASE("owned UDP sockets send, receive, truncate and cancel")
{
    using profile = pace::resource_profile;
    for (const auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io({}, selected);
        io.spawn(owned_packets(io));
        run(io);
    }
}

TEST_CASE("owned UDP receive windows survive interleaved waits, cancellation and reuse")
{
#if defined(_WIN32)
    constexpr auto readiness = pace::io_backend::wsapoll;
#elif defined(__linux__)
    constexpr auto readiness = pace::io_backend::epoll;
#else
    constexpr auto readiness = pace::io_backend::kqueue;
#endif
    using profile = pace::resource_profile;
    for (auto selected : {profile::low_memory, profile::low_cpu})
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io(pace::io_backend::automatic, selected);
        io.spawn(interleaved_owned_receives(io));
        run(io);
        if (io.backend() != readiness)
        {
            pace::io_context fallback(readiness, selected);
            fallback.spawn(interleaved_owned_receives(fallback));
            run(fallback);
        }
    }
}

TEST_CASE("UDP exchange ignores packets from other peers")
{
    using profile = pace::resource_profile;
    for (const auto selected : {profile::throughput, profile::low_memory, profile::low_cpu, profile::balanced})
    {
        CAPTURE(pace::to_string(selected));
        pace::io_context io({}, selected);
        io.spawn(exchange_filtered(io));
        run(io);
    }
}

TEST_CASE("UDP IPv4 round trip")
{
    pace::io_context io;
    io.spawn(roundtrip(io));
    run(io);
}

TEST_CASE("UDP IPv6 round trip")
{
    pace::io_context io;
    io.spawn(ipv6_roundtrip(io));
    run(io);
}

TEST_CASE("UDP IPv6 wildcard endpoints")
{
    pace::io_context io;
    io.spawn(ipv6_wildcards(io));
    run(io);
}

TEST_CASE("UDP IPv6 endpoint validation")
{
    pace::io_context io;
    io.spawn(ipv6_validation(io));
    run(io);
}

TEST_CASE("UDP receive cancellation and duplicate receive")
{
    for (const auto* address : {"127.0.0.1", "::1"})
    {
        for (const bool close : {false, true})
        {
            CAPTURE(address);
            CAPTURE(close);
            pace::io_context io;
            pace::udp::socket socket(io, {address, 0});
            bool cancelled = false, duplicate = false;
            io.spawn(receive_wait(socket, cancelled));
            io.spawn(cancel_wait(socket, close, duplicate));
            run(io);
            CHECK(cancelled);
            CHECK(duplicate);
        }
    }
}

TEST_CASE("UDP rejects non-numeric and NUL-embedded addresses")
{
    pace::io_context io;
    CHECK_THROWS_AS(pace::udp::socket(io, {"invalid", 0}), std::invalid_argument);
    CHECK_THROWS_AS(pace::udp::socket(io, {std::string("127.0.0.1\0suffix", 16), 0}), std::invalid_argument);
}

TEST_CASE("UDP wildcard listeners receive destination address and ECN and select the reply source")
{
    for (bool ipv6 : {false, true})
    {
        CAPTURE(ipv6);
        pace::io_context io;
        io.spawn(packet_information(io, ipv6));
        run(io);
    }
}

TEST_CASE("UDP batches preserve datagram boundaries, sender and truncation")
{
    pace::io_context io;
    io.spawn(batched_datagrams(io));
    run(io);
}

#if defined(__linux__)                                                                                                 \
    || (defined(UDP_SEND_MSG_SIZE) && defined(UDP_RECV_MAX_COALESCED_SIZE) && defined(UDP_COALESCED_INFO))
TEST_CASE("UDP segmentation and coalescing preserve datagrams")
{
    pace::io_context io;
    io.spawn(segmented_datagrams(io));
#ifdef _WIN32
    try
    {
        run(io);
    }
    catch (const std::system_error& error)
    {
        if (error.code().category() != std::system_category()
            || (error.code().value() != WSAENOPROTOOPT && error.code().value() != WSAEOPNOTSUPP))
        {
            throw;
        }
        MESSAGE("UDP segmentation unavailable from this Winsock provider: " << error.what());
    }
#else
    run(io);
#endif
}
#endif

static_assert(std::same_as<decltype(std::declval<pace::udp::socket&>().send_to({}, {}, {})), pace::task<std::size_t>>);

TEST_CASE("UDP result overloads distinguish empty and truncated datagrams from errors")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using pace::as_result;
            auto receiver = pace::udp::bind(io, {"127.0.0.1", 0});
            auto sender = pace::udp::open(io);
            auto address = receiver.local_endpoint();
            std::array<std::byte, 1> byte{};
            auto sent = co_await sender.send_to(as_result, {}, address);
            require(sent && sent.value() == 0, "successful zero-byte UDP send");
            auto empty = co_await receiver.receive_from(as_result, byte);
            require(empty && !empty.value().truncated && empty.value().size == 0, "successful empty datagram");
            require(empty.value().sender.port == sender.local_endpoint().port, "empty datagram sender");

            auto invalid = co_await receiver.receive_from(as_result, {});
            require(!invalid && invalid.error() == std::errc::invalid_argument, "empty receive buffer result");
            std::string oversized(65508, 'x');
            auto too_large = co_await sender.send_to(as_result, pace::as_bytes(oversized), address);
            require(!too_large && too_large.error() == std::errc::message_size, "oversized UDP send result");

            auto longer = co_await sender.send_to(as_result, pace::as_bytes("ab"), address, {});
            require(longer && longer.value() == 2, "metadata UDP send result");
            pace::udp::packet_info info;
            auto cut = co_await receiver.receive_from(as_result, byte, info);
            require(
                cut && cut.value().truncated && cut.value().size == 1 && byte[0] == std::byte{'a'},
                "UDP truncation result"
            );
            auto closer = io.call_after(5ms, [&] { receiver.close(); });
            auto cancelled = co_await receiver.receive_from(as_result, byte);
            require(!cancelled && cancelled.error() == std::errc::operation_canceled, "suspended UDP receive result");
            auto closed = co_await receiver.receive_from(as_result, byte);
            require(!closed && closed.error() == std::errc::bad_file_descriptor, "closed UDP receive result");
        }
    );
}

#if defined(__linux__)
TEST_CASE("Linux UDP looks up the egress MTU for a bound and a wildcard source")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::bind(io, {"0.0.0.0", 0});
            const auto target = receiver.local_endpoint();
            ifreq loopback{};
            REQUIRE(::if_indextoname(::if_nametoindex("lo"), loopback.ifr_name));
            REQUIRE(::ioctl(receiver.native_handle(), SIOCGIFMTU, &loopback) == 0);
            CHECK(
                udp::batch_access::interface_mtu(receiver, target, nullptr) == static_cast<unsigned>(loopback.ifr_mtu)
            );
            const udp::packet_info info{.local_address = "127.0.0.1", .interface_index = ::if_nametoindex("lo")};
            CHECK(udp::batch_access::interface_mtu(sender, target, &info) == static_cast<unsigned>(loopback.ifr_mtu));
            co_return;
        }
    );
}

TEST_CASE("UDP batch readiness can be cancelled, reused and closed without consuming a datagram")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::open(io);
            cancellation_source stop;
            const auto wait = [&](bool closing) -> task<void>
            {
                try
                {
                    auto pending = udp::batch_access::wait_readable(receiver);
                    if (closing)
                    {
                        co_await std::move(pending);
                    }
                    else
                    {
                        co_await with_cancellation(stop.token(), std::move(pending));
                    }
                    throw std::runtime_error("readable without a packet");
                }
                catch (const std::system_error& error)
                {
                    require(error.code() == std::errc::operation_canceled, "wrong read cancellation error");
                }
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto first = group.spawn(wait(false));
                    co_await io.yield();
                    stop.request_cancellation();
                    co_await std::move(first);

                    auto next = group.spawn(udp::batch_access::wait_readable(receiver));
                    co_await io.yield();
                    co_await sender.send_to(as_bytes("ready"), receiver.local_endpoint());
                    co_await std::move(next);
                    std::array<std::byte, 16> buffer{};
                    std::array<udp::batch_input, 1> slots{};
                    slots[0].storage = buffer;
                    udp::receive_batch batch(slots);
                    require(udp::batch_access::try_receive(receiver, batch) == 1, "wait consumed the packet");
                    require(as_string_view(std::span(buffer).first(slots[0].received.size)) == "ready", "batch bytes");

                    auto closing = group.spawn(wait(true));
                    co_await io.yield();
                    receiver.close();
                    co_await std::move(closing);
                }
            );
        }
    );
}

TEST_CASE("UDP batches preserve ECN, destination and datagram boundaries")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            const std::array payloads{as_bytes("one"), as_bytes("two")};
            const std::array batch{
                udp::batch_output{payloads[0], &target, nullptr, true},
                udp::batch_output{payloads[1], &target, nullptr, false}
            };
            require(udp::batch_access::try_send(sender, batch, false) == batch.size(), "sendmmsg prefix");
            std::array<std::array<std::byte, 32>, 2> buffers{};
            std::array slots{udp::batch_input{buffers[0]}, udp::batch_input{buffers[1]}};
            udp::receive_batch input(slots);
            require(udp::batch_access::try_receive(receiver, input) == slots.size(), "recvmmsg count");
            for (std::size_t i = 0; i < slots.size(); ++i)
            {
                const auto& slot = slots[i];
                require(slot.received.size == payloads[i].size() && !slot.received.truncated, "batch datagram size");
                require(
                    std::ranges::equal(slot.storage.first(slot.received.size), payloads[i]),
                    "batch datagram payload"
                );
                require(slot.received.sender.port == sender.local_endpoint().port, "batch remote port");
                require(slot.info.local_address == target.address, "batch local address");
                require(slot.info.ecn == (i == 0 ? 2 : 0), "batch ECN");
            }
            const auto single = std::span(batch).first(1);
            REQUIRE(udp::batch_access::try_send(sender, single, false) == 1);
            REQUIRE(udp::batch_access::try_receive(receiver, input) == 1);
            CHECK(slots.front().info.ecn == 2);
            CHECK(slots.front().received.sender.port == sender.local_endpoint().port);
            co_return;
        }
    );
}

TEST_CASE("UDP batches can omit destination text while retaining ECN and interface metadata")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            auto other = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            const std::array packet{udp::batch_output{as_bytes("one"), &target, nullptr, true}};
            std::array<std::byte, 3> data{};
            std::array slots{udp::batch_input{data}};
            udp::receive_batch input(slots);
            for (const auto want_address : {true, false, true})
            {
                auto& from = want_address ? sender : other;
                REQUIRE(udp::batch_access::try_send(from, packet, false) == 1);
                REQUIRE(udp::batch_access::try_receive(receiver, input, want_address) == 1);
                CHECK(slots.front().info.local_address == (want_address ? target.address : ""));
                CHECK(slots.front().info.interface_index == ::if_nametoindex("lo"));
                CHECK(slots.front().info.ecn == 2);
                CHECK(slots.front().received.sender.port == from.local_endpoint().port);
            }
            co_return;
        }
    );
}

TEST_CASE("single native UDP sends follow endpoint changes on the same worker")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            auto first = udp::bind(io, {"127.0.0.1", 0});
            auto second = udp::bind(io, {"127.0.0.1", 0});
            auto target = first.local_endpoint();
            const std::array packet{udp::batch_output{as_bytes("one"), &target, nullptr, false}};
            for (auto* receiver : {&first, &second, &first})
            {
                target = receiver->local_endpoint();
                REQUIRE(udp::batch_access::try_send(sender, packet, false) == 1);
                const auto message = co_await receiver->receive(3);
                CHECK(std::ranges::equal(message.data, as_bytes("one")));
            }
            target.scope_id = 1;
            CHECK_THROWS_AS(udp::batch_access::try_send(sender, packet, false), std::invalid_argument);
        }
    );
}

TEST_CASE("Linux UDP native batches retain per-message ports, sources, ECN and GSO sizes")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto sender = udp::bind(io, {"0.0.0.0", 0});
            auto first = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            auto second = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            const auto a = first.local_endpoint();
            const auto b = second.local_endpoint();
            udp::packet_info source;
            source.local_address = a.address;
            const std::array packets{
                udp::batch_output{as_bytes("abc"), &a, &source, true, true},
                udp::batch_output{as_bytes("def"), &a, &source, true, true},
                udp::batch_output{as_bytes("g"), &a, &source, true, true},
                udp::batch_output{as_bytes("hi"), &b, &source, false, true},
                udp::batch_output{as_bytes("jk"), &b, &source, false, true},
                udp::batch_output{as_bytes("l"), &a, nullptr, false},
                udp::batch_output{{}, &b, &source, true}
            };
            for (int pass = 0; pass < 2; ++pass)
            {
                REQUIRE(udp::batch_access::try_send(sender, packets, true) == packets.size());
                for (const auto& expected : packets)
                {
                    auto& receiver = expected.peer == &a ? first : second;
                    std::array<std::byte, 8> bytes{};
                    udp::packet_info info;
                    const auto packet = co_await receiver.receive_from(bytes, info);
                    REQUIRE_FALSE(packet.truncated);
                    CHECK(std::ranges::equal(std::span(bytes).first(packet.size), expected.bytes));
                    CHECK(packet.sender.address == source.local_address);
                    CHECK(info.ecn == (expected.ect0 ? 2 : 0));
                }
                // The same object can be reused with new text, including a
                // rejected source. Never retain a partial encoding on failure.
                source.local_address.push_back('\0');
                for (int attempt = 0; attempt < 2; ++attempt)
                {
                    CHECK_THROWS_AS(udp::batch_access::try_send(sender, packets, true), std::invalid_argument);
                }
                source.local_address.pop_back();
            }
        }
    );
}

TEST_CASE("Linux UDP submits a full GSO segment vector in one batch")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            std::array<std::byte, 65> payload{};
            std::array<udp::batch_output, 65> packets{};
            for (std::size_t i = 0; i < packets.size(); ++i)
            {
                payload[i] = static_cast<std::byte>(i);
                packets[i] = {std::span(payload).subspan(i, 1), &target, nullptr, false, true};
            }
            CHECK(udp::batch_access::segment_count(packets) == 64);
            REQUIRE(udp::batch_access::try_send(sender, packets, true) == 64);
            for (const auto expected : std::span(payload).first(64))
            {
                std::array<std::byte, 1> received{};
                const auto packet = co_await receiver.receive_from(received);
                REQUIRE(packet.size == 1);
                CHECK(received.front() == expected);
            }
        }
    );
}

TEST_CASE("Linux UDP counts the datagram prefix across complete GSO messages")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            auto invalid = target;
            invalid.port = 0;
            // The first message reaches the segment limit. The next ends in
            // a short datagram. Only the third destination rejects the send.
            constexpr auto full = udp::max_gso_segments + 3;
            std::array<std::byte, 2 * full + 1> data{};
            udp::send_batch batch;
            for (std::size_t i = 0; i < full; ++i)
            {
                data[2 * i] = static_cast<std::byte>(i);
                data[2 * i + 1] = std::byte{0xa5};
                REQUIRE(batch.append({std::span(data).subspan(i * 2, 2), &target, nullptr, false, true, data.data()}));
            }
            REQUIRE(batch.append({std::span(data).last(1), &target, nullptr, false, true, data.data()}));
            REQUIRE(batch.append({as_bytes("bad"), &invalid}));
            CHECK(batch.size() == full + 2);
            REQUIRE(udp::batch_access::try_send(sender, batch) == full + 1);
            for (std::size_t i = 0; i <= full; ++i)
            {
                std::array<std::byte, 3> received{};
                const auto packet = co_await receiver.receive_from(received);
                REQUIRE_FALSE(packet.truncated);
                const auto length = i == full ? 1U : 2U;
                REQUIRE(packet.size == length);
                CHECK(std::ranges::equal(std::span(received).first(length), std::span(data).subspan(i * 2, length)));
            }
        }
    );
}

TEST_CASE("Linux UDP extends a contiguous run within its budget and counts a partial sendmmsg")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            auto invalid = target;
            invalid.port = 0;
            constexpr std::size_t size = 32;
            constexpr auto full = udp::max_gso_segments;
            constexpr auto bytes = size * (full + 1);
            std::array<std::byte, bytes> data{};
            udp::send_batch batch;
            // A standalone short datagram, then a full GSO group. The bad
            // destination makes sendmmsg report the extended group's end.
            REQUIRE(batch.append({as_bytes("a"), &target}));
            REQUIRE(batch.append({std::span(data).first(size), &target, nullptr, false, true, data.data()}));
            const auto next = [&](std::size_t i, const std::byte* address, std::size_t length)
            { return address == data.data() + (i - 1) * size && length == size; };
            batch.extend_contiguous(5, next);
            REQUIRE(batch.size() == 5);
            batch.extend_contiguous(full + 2, next);
            REQUIRE(batch.size() == full + 1);
            REQUIRE(batch.append({as_bytes("bad"), &invalid}));
            REQUIRE(udp::batch_access::try_send(sender, batch) == full + 1);
            co_return;
        }
    );
}

TEST_CASE("Linux UDP batch bounds scatter slots and independent messages separately")
{
    using namespace pace;
    const udp::endpoint target{"127.0.0.1", 1234};
    udp::send_batch scattered;
    for (std::size_t i = 0; i < udp::max_gso_segments; ++i)
    {
        REQUIRE(scattered.append({as_bytes("x"), &target, nullptr, false, true}));
    }
    CHECK_FALSE(scattered.append({as_bytes("x"), &target, nullptr, false, true}));
    CHECK(scattered.size() == udp::max_gso_segments);

    udp::send_batch mixed;
    for (std::size_t i = 0; i < udp::native_batch_size; ++i)
    {
        REQUIRE(mixed.append({as_bytes("x"), &target, nullptr, i % 2 != 0, true}));
    }
    CHECK_FALSE(mixed.append({as_bytes("x"), &target, nullptr, false, true}));
    // A rejected new message must leave the current group extendable.
    CHECK(mixed.append({as_bytes("y"), &target, nullptr, true, true}));
    CHECK(mixed.size() == udp::native_batch_size + 1);
}

TEST_CASE("Linux UDP caps each segmented message at the payload limit")
{
    using namespace pace;
    const udp::endpoint target{"127.0.0.1", 1234};
    const std::vector<std::byte> bytes(32754);
    std::array packets{
        udp::batch_output{bytes, &target, nullptr, false, true},
        udp::batch_output{std::span(bytes).first(32753), &target, nullptr, false, true}
    };
    CHECK(udp::batch_access::segment_count(packets) == 2);
    udp::send_batch exact;
    REQUIRE(exact.append(packets.front()));
    REQUIRE(exact.append(packets.back()));
    CHECK(exact.segmented());

    packets.back().bytes = bytes;
    CHECK(udp::batch_access::segment_count(packets) == 1);
    udp::send_batch separate;
    REQUIRE(separate.append(packets.front()));
    REQUIRE(separate.append(packets.back()));
    CHECK_FALSE(separate.segmented());
}

TEST_CASE("Linux UDP preserves empty datagrams between segmented messages")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            const auto data = as_bytes("abcdef");
            const std::array parts{data.first(2), data.subspan(2, 2), data.subspan(4, 0), data.last(2)};
            udp::send_batch batch;
            for (const auto part : parts)
            {
                REQUIRE(batch.append({part, &target, nullptr, false, true, data.data()}));
            }
            REQUIRE(batch.segmented());
            REQUIRE(udp::batch_access::try_send(sender, batch) == parts.size());
            for (const auto part : parts)
            {
                std::array<std::byte, 4> bytes{};
                const auto packet = co_await receiver.receive_from(bytes);
                REQUIRE_FALSE(packet.truncated);
                CHECK(std::ranges::equal(std::span(bytes).first(packet.size), part));
            }
        }
    );
}

TEST_CASE("Linux GSO preserves nonadjacent slices of the same allocation")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            const auto data = as_bytes("abCDefXXghz");
            std::array batch{
                udp::batch_output{data.first(2), &target, nullptr, false, true, data.data()},
                udp::batch_output{data.subspan(2, 2), &target, nullptr, false, true, data.data()},
                udp::batch_output{data.subspan(4, 2), &target, nullptr, false, true, data.data()},
                udp::batch_output{data.subspan(8, 2), &target, nullptr, false, true, data.data()},
                udp::batch_output{data.last(1), &target, nullptr, false, true, data.data()}
            };
            REQUIRE(udp::batch_access::try_send(sender, batch, true) == batch.size());
            for (const auto& expected : batch)
            {
                std::array<std::byte, 8> bytes{};
                const auto packet = co_await receiver.receive_from(bytes);
                CHECK(std::ranges::equal(std::span(bytes).first(packet.size), expected.bytes));
            }
        }
    );
}

TEST_CASE("Linux UDP offload sends multiple segment sizes and short tails in queue order")
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            using namespace pace;
            auto receiver = udp::bind(io, {"127.0.0.1", 0}, {.packet_info = true});
            auto sender = udp::bind(io, {"127.0.0.1", 0});
            const auto target = receiver.local_endpoint();
            std::array batch{
                udp::batch_output{as_bytes("abcd"), &target, nullptr, true, true},
                udp::batch_output{as_bytes("efgh"), &target, nullptr, true, true},
                udp::batch_output{as_bytes("i"), &target, nullptr, true, true},
                udp::batch_output{as_bytes("jk"), &target, nullptr, false, true},
                udp::batch_output{as_bytes("lm"), &target, nullptr, false, true},
                udp::batch_output{as_bytes("n"), &target, nullptr, false, false}
            };
            CHECK(udp::batch_access::segment_count(batch) == 3);
            CHECK(udp::batch_access::segment_count(std::span(batch).subspan(3)) == 2);
            batch[1].ect0 = false;
            CHECK(udp::batch_access::segment_count(batch) == 1);
            batch[1].ect0 = true;
            auto other = target;
            other.port ^= 1;
            batch[1].peer = &other;
            CHECK(udp::batch_access::segment_count(batch) == 1);
            batch[1].peer = &target;
            REQUIRE(udp::batch_access::try_send(sender, batch, true) == batch.size());
            for (const auto& expected : batch)
            {
                std::array<std::byte, 8> bytes{};
                udp::packet_info info;
                const auto packet = co_await receiver.receive_from(bytes, info);
                CHECK_FALSE(packet.truncated);
                CHECK(std::ranges::equal(std::span(bytes).first(packet.size), expected.bytes));
                CHECK(info.ecn == (expected.ect0 ? 2 : 0));
            }
            // Linux reports the successful message prefix if the next destination rejects the write.
            auto invalid = target;
            invalid.port = 0;
            batch[3].peer = &invalid;
            CHECK(udp::batch_access::try_send(sender, batch, true) == 3);
            for (const auto& expected : std::span(batch).first(3))
            {
                std::array<std::byte, 8> bytes{};
                const auto packet = co_await receiver.receive_from(bytes);
                CHECK(std::ranges::equal(std::span(bytes).first(packet.size), expected.bytes));
            }
        }
    );
}
#endif
