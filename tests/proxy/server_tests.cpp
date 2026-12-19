// The SOCKS5 server pieces an application routes with itself: accept_request, send_reply and
// server_udp_association (GitHub issue #50), driven by PACE's own client.
#include <pace/pace.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
using namespace pace;
using namespace pace::proxy;
using namespace pace::proxy::socks5::wire;
using namespace std::chrono_literals;

static_assert(datagram_transport<server_udp_association, address>);
static_assert(std::is_constructible_v<any_datagram_transport<address>, server_udp_association&&>);

std::string text_of(std::span<const std::byte> bytes)
{
    return std::string(pace::as_string_view(bytes));
}

address proxy_address(const tcp::endpoint& ep)
{
    return {ep.address, ep.port};
}

// The error code a task fails with, or none.
template <class T>
task<std::error_code> failure_of(task<T> work)
{
    auto outcome = co_await as_result(std::move(work));
    co_return outcome ? std::error_code{} : outcome.error();
}

authentication<password_method> password_server()
{
    return authentication<password_method>(password_method{
        .verify = [](const password_request& req)
        { return req.login.username == "alice" && req.login.password == "secret"; }
    });
}

// Accepts one connection and runs the handshake, with no authentication or alice's password.
task<server_request> accept_one(tcp::listener& listener, bool password = false, handshake_options options = {})
{
    auto client = co_await listener.accept();
    if (password)
    {
        auto auth = password_server();
        auto accepting = accept_request(std::move(client), {}, std::move(auth), options);
        co_return co_await std::move(accepting);
    }
    co_return co_await accept_request(std::move(client), {}, authentication<no_auth>(no_auth{}), options);
}

// A raw client that offered one method and read the server's choice.
task<std::pair<tcp::stream, std::string>> greet(const tcp::endpoint& peer, std::uint8_t method)
{
    auto client = co_await tcp::connect(peer);
    const std::string greeting{5, 1, static_cast<char>(method)};
    co_await pace::write(client, greeting);
    auto selection = text_of(co_await client.read_exact(2));
    co_return std::pair{std::move(client), std::move(selection)};
}

// PACE's client: CONNECT to `target`, as alice with `password` when one is given.
task<connection> open_to(address proxy, address target, std::optional<std::string> password = std::nullopt)
{
    if (password)
    {
        auto auth = authentication<password_method>(password_method{.login = {"alice", std::move(*password)}});
        auto opening = open(std::move(proxy), command::connect, std::move(target), std::move(auth));
        co_return co_await std::move(opening);
    }
    auto opening = open(std::move(proxy), command::connect, std::move(target));
    co_return co_await std::move(opening);
}

// An inbound that routes every CONNECT to a direct outbound, connecting before it replies.
task<void> route(tcp::stream socket)
{
    // [doc:socks5-inbound]
    auto request = co_await proxy::accept_request(std::move(socket));
    if (request.cmd != proxy::command::connect)
    {
        co_await proxy::send_reply(request.control, proxy::reply::command_unsupported);
        co_return;
    }
    // The router picks an outbound from request.target, request.user and request.source; here a direct one.
    auto outbound = co_await as_result(tcp::connect(request.target.host, request.target.port));
    if (!outbound)
    {
        // connection_refused, host_unreachable, ttl_expired (a timeout) ...
        co_await proxy::send_reply(request.control, proxy::to_reply(outbound.error()));
        co_return;
    }
    const auto local = outbound.value().local_endpoint();
    const proxy::address bound{local.address, local.port};
    co_await proxy::send_reply(request.control, proxy::reply::success, bound);
    co_await relay(request.control, outbound.value());
    // [doc:end]
}

TEST_CASE("an inbound connects first and answers with the outbound's outcome")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            auto origin = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            const address reachable{"127.0.0.1", origin.local_endpoint().port};
            address refused{"127.0.0.1", 0};
            {
                auto closed = tcp::listen(io, {"127.0.0.1", 0});
                refused.port = closed.local_endpoint().port;
            }
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            for (;;)
                            {
                                auto socket = co_await listener.accept();
                                (void)group.spawn(route(std::move(socket)));
                            }
                        }
                    );
                    auto tunnel = co_await open_to(proxy, reachable);
                    auto accepted = co_await origin.accept();
                    CHECK(tunnel.bound.port == accepted.remote_endpoint().port);
                    co_await pace::write(tunnel.transport, "hello");
                    CHECK(text_of(co_await accepted.read_exact(5)) == "hello");
                    // A host name target is resolved by the outbound.
                    const address named{"localhost", origin.local_endpoint().port};
                    auto by_name = co_await open_to(proxy, named);
                    auto named_peer = co_await origin.accept();
                    co_await pace::write(by_name.transport, "named");
                    CHECK(text_of(co_await named_peer.read_exact(5)) == "named");
                    CHECK(co_await failure_of(open_to(proxy, refused)) == reply::connection_refused);
                    const address bind_target{"127.0.0.1", 0};
                    auto binding = open(proxy, command::bind, bind_target);
                    CHECK(co_await failure_of(std::move(binding)) == reply::command_unsupported);
                    group.cancel();
                }
            );
        }
    );
}

// A TCP stream whose reads throw a non-system error once armed, as an application's stream might.
class fragile_stream
{
public:
    fragile_stream(tcp::stream inner, std::shared_ptr<bool> armed)
        : inner_(std::move(inner))
        , armed_(std::move(armed))
    {
    }

    task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        const auto armed = armed_;
        const auto count = co_await inner_.read_some(buffer);
        if (*armed)
        {
            throw std::runtime_error("application stream failed");
        }
        co_return count;
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return inner_.write_all(bytes);
    }

    task<void> shutdown_write()
    {
        return inner_.shutdown_write();
    }

    void close() noexcept
    {
        inner_.close();
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return inner_.context();
    }

private:
    tcp::stream inner_;
    std::shared_ptr<bool> armed_;
};

TEST_CASE("accept_request hands out CONNECT targets as sent and a reply the application sends later")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const std::array targets{
                address{"origin.example", 443},
                address{"192.0.2.7", 80},
                address{"2001:db8::5", 8443}
            };
            for (const auto& target : targets)
            {
                INFO(target.host);
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto client = group.spawn(
                            [&]() -> task<connection>
                            { co_return co_await open_to(proxy_address(listener.local_endpoint()), target); }
                        );
                        auto request = co_await accept_one(listener);
                        CHECK(request.cmd == command::connect);
                        CHECK(request.target == target);
                        CHECK(request.user.empty());
                        CHECK(request.source.address == "127.0.0.1");
                        CHECK(request.source.port != 0);
                        // Nothing is connected yet: the reply waits for the application.
                        const address bound{"198.51.100.4", 4321};
                        co_await send_reply(request.control, reply::success, bound);
                        auto tunnel = co_await std::move(client);
                        CHECK(tunnel.bound == bound);
                        CHECK(request.source.port == tunnel.transport.local_endpoint().port);
                        co_await pace::write(tunnel.transport, "ping");
                        std::array<std::byte, 4> buffer{};
                        co_await pace::read_exact(request.control, buffer);
                        CHECK(text_of(buffer) == "ping");
                        co_await pace::write(request.control, "pong");
                        co_await pace::read_exact(tunnel.transport, buffer);
                        CHECK(text_of(buffer) == "pong");
                    }
                );
            }
        }
    );
}

TEST_CASE("a failure reply reaches the client as its code")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<std::error_code>
                        {
                            const address target{"origin.example", 80};
                            co_return co_await failure_of(open_to(proxy_address(listener.local_endpoint()), target));
                        }
                    );
                    auto request = co_await accept_one(listener);
                    const auto refused = std::make_error_code(std::errc::connection_refused);
                    co_await send_reply(request.control, to_reply(refused));
                    const auto error = co_await std::move(client);
                    CHECK(error == reply::connection_refused);
                    CHECK(error == std::errc::connection_refused);
                }
            );
        }
    );
}

TEST_CASE("accept_request authenticates with a password and refuses a wrong one or no acceptable method")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<connection>
                        {
                            const address target{"origin.example", 443};
                            const std::string password = "secret";
                            co_return co_await open_to(proxy, target, password);
                        }
                    );
                    auto request = co_await accept_one(listener, true);
                    CHECK(request.user == "alice");
                    CHECK(request.target == address{"origin.example", 443});
                    co_await send_reply(request.control, reply::success);
                    (void)co_await std::move(client);
                }
            );

            // A wrong password: status 1 on the wire, reply::denied on both sides.
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<std::string>
                        {
                            auto [raw, selection] = co_await greet(listener.local_endpoint(), 2);
                            CHECK(selection == std::string{5, 2});
                            const auto login = encode_credentials({"alice", "wrong"});
                            co_await pace::write(raw, login);
                            co_return text_of(co_await raw.read_exact(2));
                        }
                    );
                    CHECK(co_await failure_of(accept_one(listener, true)) == reply::denied);
                    CHECK(co_await std::move(client) == std::string{1, 1});
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<std::error_code>
                        {
                            const address target{"origin.example", 443};
                            const std::string password = "wrong";
                            co_return co_await failure_of(open_to(proxy, target, password));
                        }
                    );
                    CHECK(co_await failure_of(accept_one(listener, true)) == reply::denied);
                    CHECK(co_await std::move(client) == reply::denied);
                }
            );

            // A client offering only no-auth to a password server gets 0xFF.
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<std::string>
                        {
                            auto [raw, selection] = co_await greet(listener.local_endpoint(), 0);
                            co_return selection;
                        }
                    );
                    CHECK(co_await failure_of(accept_one(listener, true)) == reply::denied);
                    CHECK(co_await std::move(client) == std::string{5, '\xff'});
                }
            );
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<std::error_code>
                        {
                            const address target{"origin.example", 443};
                            co_return co_await failure_of(open_to(proxy, target));
                        }
                    );
                    CHECK(co_await failure_of(accept_one(listener, true)) == reply::denied);
                    CHECK(co_await std::move(client) == reply::denied);
                }
            );
        }
    );
}

TEST_CASE("accept_request answers an unknown command, address type or a late request with its reply code")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            struct malformed
            {
                std::string request;
                reply expected;
            };
            const std::array cases{
                malformed{std::string{5, 9, 0, 1, 127, 0, 0, 1, 0, 80}, reply::command_unsupported},
                malformed{std::string{5, 1, 0, 9, 127, 0, 0, 1, 0, 80}, reply::address_unsupported},
                malformed{std::string{5, 1, 1, 1, 127, 0, 0, 1, 0, 80}, reply::failure}
            };
            for (const auto& item : cases)
            {
                INFO(static_cast<int>(item.expected));
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto client = group.spawn(
                            [&]() -> task<reply>
                            {
                                auto [raw, selection] = co_await greet(listener.local_endpoint(), 0);
                                co_await pace::write(raw, item.request);
                                co_return decode_reply(co_await raw.read_exact(10)).status;
                            }
                        );
                        const auto error = co_await failure_of(accept_one(listener));
                        CHECK(to_reply(error) == item.expected);
                        CHECK(co_await std::move(client) == item.expected);
                    }
                );
            }

            // The request timeout after authentication is answered as TTL expired.
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<reply>
                        {
                            auto [raw, selection] = co_await greet(listener.local_endpoint(), 0);
                            co_return decode_reply(co_await raw.read_exact(10)).status;
                        }
                    );
                    const handshake_options brief{.request_timeout = 30ms};
                    const auto error = co_await failure_of(accept_one(listener, false, brief));
                    CHECK(error == std::errc::timed_out);
                    CHECK(co_await std::move(client) == reply::ttl_expired);
                }
            );

            auto client = co_await tcp::connect(listener.local_endpoint());
            auto accepted = co_await listener.accept();
            const handshake_options invalid{.max_request_bytes = 9};
            auto accepting = accept_request(std::move(accepted), {}, authentication<no_auth>(no_auth{}), invalid);
            CHECK_THROWS_AS((void)co_await std::move(accepting), std::invalid_argument);
        }
    );
}

TEST_CASE("a shared port hands over the byte it peeked and an inbound its own transport")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            for (const bool wrapped : {false, true})
            {
                INFO(wrapped);
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto client = group.spawn(
                            [&]() -> task<connection>
                            {
                                const address target{"192.0.2.9", 25};
                                co_return co_await open_to(proxy, target);
                            }
                        );
                        auto accepted = co_await listener.accept();
                        // A mixed port reads the version byte to tell SOCKS5 from HTTP, then hands it over.
                        const auto first = co_await accepted.read_exact(1);
                        CHECK(text_of(first) == std::string{5});
                        auto reading = wrapped ? accept_request(any_stream(std::move(accepted)), first)
                                               : accept_request(std::move(accepted), first);
                        auto request = co_await std::move(reading);
                        CHECK(request.target == address{"192.0.2.9", 25});
                        CHECK(request.source.address == "127.0.0.1");
                        co_await send_reply(request.control, reply::success);
                        auto tunnel = co_await std::move(client);
                        co_await pace::write(request.control, "220");
                        std::array<std::byte, 3> buffer{};
                        co_await pace::read_exact(tunnel.transport, buffer);
                        CHECK(text_of(buffer) == "220");
                    }
                );
            }
        }
    );
}

TEST_CASE("a server UDP association relays to two destinations and ignores other senders")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            udp::socket socket(io, {"127.0.0.1", 0}), other_port(io, {"127.0.0.1", 0});
            // Another loopback address, where the platform has one (Linux and Windows route all of 127/8).
            std::optional<udp::socket> other_address;
            try
            {
                other_address.emplace(io, udp::endpoint{"127.0.0.2", 0});
            }
            catch (const std::system_error&) // NOLINT(bugprone-empty-catch): only 127.0.0.1 is configured
            {
            }
            const address declared{"127.0.0.1", socket.local_endpoint().port};
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<connection> { co_return co_await open(proxy, command::udp_associate, declared); }
                    );
                    auto request = co_await accept_one(listener);
                    CHECK(request.cmd == command::udp_associate);
                    CHECK(request.target == declared);
                    auto relay = co_await server_udp_association::open(request);
                    CHECK(relay.is_open());
                    auto control = co_await std::move(client);
                    CHECK(control.bound == address{"127.0.0.1", relay.local_endpoint().port});
                    const udp::endpoint relay_endpoint{control.bound.host, control.bound.port};
                    auto association = co_await udp_association::attach(std::move(control), std::move(socket));

                    // The declared endpoint is the client's (RFC 1928): send_to reaches it before any datagram.
                    const auto declared_endpoint = relay.client_endpoint();
                    CHECK((declared_endpoint && declared_endpoint->port == declared.port));
                    const address early_peer{"192.0.2.1", 1};
                    (void)co_await relay.send_to(pace::as_bytes("early"), early_peer);
                    auto early = co_await with_deadline(deadline::after(2s), association.receive_from());
                    CHECK(early.target == early_peer);
                    CHECK(text_of(early.data) == "early");

                    const address first{"192.0.2.10", 1000};
                    const address second{"name.example", 2000};
                    co_await other_port.send(encode_udp(first, pace::as_bytes("wrong port")).front(), relay_endpoint);
                    if (other_address)
                    {
                        co_await other_address->send(
                            encode_udp(first, pace::as_bytes("wrong address")).front(),
                            relay_endpoint
                        );
                    }
                    (void)co_await association.send_to(pace::as_bytes("one"), first);
                    (void)co_await association.send_to(pace::as_bytes("two"), second);
                    auto one = co_await with_deadline(deadline::after(2s), relay.receive());
                    CHECK(one.target == first);
                    CHECK(text_of(one.data) == "one");
                    CHECK(one.source.port == declared.port);
                    std::array<std::byte, 16> buffer{};
                    auto two = co_await with_deadline(deadline::after(2s), relay.receive_from(buffer));
                    CHECK(two.sender == second);
                    CHECK(text_of(std::span<const std::byte>(buffer).first(two.size)) == "two");
                    CHECK_FALSE(two.truncated);

                    CHECK(co_await relay.send_to(pace::as_bytes("from second"), second) == 11);
                    CHECK(co_await relay.send_to(pace::as_bytes("from first"), first) == 10);
                    auto answer = co_await with_deadline(deadline::after(2s), association.receive_from());
                    CHECK(answer.target == second);
                    CHECK(text_of(answer.data) == "from second");
                    answer = co_await with_deadline(deadline::after(2s), association.receive_from());
                    CHECK(answer.target == first);
                    CHECK(text_of(answer.data) == "from first");

                    // A cancelled receive leaves the association usable.
                    CHECK(
                        co_await failure_of(with_deadline(deadline::after(20ms), relay.receive()))
                        == std::errc::timed_out
                    );
                    CHECK(relay.is_open());
                    (void)co_await association.send_to(pace::as_bytes("again"), first);
                    CHECK(text_of((co_await with_deadline(deadline::after(2s), relay.receive())).data) == "again");

                    // Closing the client's control connection ends the association.
                    auto pending =
                        group.spawn([&]() -> task<std::error_code> { co_return co_await failure_of(relay.receive()); });
                    co_await io.yield();
                    association.close();
                    const auto ended = co_await with_deadline(
                        deadline::after(2s),
                        [&]() -> task<std::error_code> { co_return co_await std::move(pending); }
                    );
                    CHECK(ended == std::errc::operation_canceled);
                    CHECK_FALSE(relay.is_open());
                    CHECK(co_await failure_of(relay.receive()) == std::errc::operation_canceled);
                }
            );
        }
    );
}

TEST_CASE("a server UDP association reassembles or drops fragments and closing it ends the client's")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            for (const bool reassemble : {true, false})
            {
                INFO(reassemble);
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto client = group.spawn(
                            [&]() -> task<connection> { co_return co_await open(proxy, command::udp_associate, {}); }
                        );
                        auto request = co_await accept_one(listener);
                        CHECK(request.target == address{"0.0.0.0", 0});
                        auto relay = co_await server_udp_association::open(request, {.reassemble = reassemble});
                        auto association = co_await udp_association::attach(co_await std::move(client));
                        const address target{"192.0.2.20", 53};
                        const std::string payload = "a datagram in fragments";
                        (void)co_await association.send_to(pace::as_bytes(payload), target, 16);
                        (void)co_await association.send_to(pace::as_bytes("whole"), target);
                        auto received = co_await with_deadline(deadline::after(2s), relay.receive());
                        CHECK(received.target == target);
                        CHECK(text_of(received.data) == (reassemble ? payload : "whole"));
                        // A wildcard declaration leaves the client's endpoint to the application.
                        CHECK_FALSE(relay.client_endpoint());
                        const address reply_peer = target;
                        CHECK(
                            co_await failure_of(relay.send_to(pace::as_bytes("answer"), reply_peer))
                            == std::errc::not_connected
                        );
                        CHECK(relay.accept_client(received.source));
                        CHECK(relay.client_endpoint()->port == received.source.port);
                        (void)co_await relay.send_to(pace::as_bytes("answer"), reply_peer);
                        auto answer = co_await with_deadline(deadline::after(2s), association.receive_from());
                        CHECK(text_of(answer.data) == "answer");

                        // The server ends the association: the client's ends with it.
                        relay.close();
                        CHECK_FALSE(relay.is_open());
                        CHECK(co_await failure_of(with_deadline(deadline::after(2s), association.receive_from())));
                    }
                );
            }

            // Only a UDP ASSOCIATE request opens one.
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<std::error_code>
                        {
                            const address target{"192.0.2.1", 1};
                            co_return co_await failure_of(open_to(proxy, target));
                        }
                    );
                    auto request = co_await accept_one(listener);
                    CHECK_THROWS_AS((void)co_await server_udp_association::open(request), std::invalid_argument);
                    request.control.close();
                    CHECK(co_await std::move(client));
                }
            );
        }
    );
}

TEST_CASE("a neighbour behind the client's address cannot take a wildcard association over")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            udp::socket neighbour(io, {"127.0.0.1", 0});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<connection> { co_return co_await open(proxy, command::udp_associate, {}); }
                    );
                    auto request = co_await accept_one(listener);
                    auto relay = co_await server_udp_association::open(request);
                    auto control = co_await std::move(client);
                    const udp::endpoint relay_endpoint{control.bound.host, control.bound.port};
                    auto association = co_await udp_association::attach(std::move(control));
                    const address blocked{"192.0.2.66", 6};
                    const address allowed{"192.0.2.77", 7};
                    const auto probe = encode_udp(blocked, pace::as_bytes("probe"));
                    co_await neighbour.send(probe.front(), relay_endpoint);
                    // The application's policy drops the neighbour's datagram, so it does not accept its sender.
                    auto dropped = co_await with_deadline(deadline::after(2s), relay.receive());
                    CHECK(dropped.target == blocked);
                    CHECK_FALSE(relay.client_endpoint());
                    (void)co_await association.send_to(pace::as_bytes("client"), allowed);
                    auto forwarded = co_await with_deadline(deadline::after(2s), relay.receive());
                    CHECK(text_of(forwarded.data) == "client");
                    CHECK(forwarded.source.port == association.local_endpoint().port);
                    CHECK(relay.accept_client(forwarded.source));
                    CHECK_FALSE(relay.accept_client(dropped.source));
                    // Now fixed: the neighbour is not heard, and replies reach the client.
                    const auto again = encode_udp(allowed, pace::as_bytes("neighbour"));
                    co_await neighbour.send(again.front(), relay_endpoint);
                    (void)co_await association.send_to(pace::as_bytes("client again"), allowed);
                    CHECK(
                        text_of((co_await with_deadline(deadline::after(2s), relay.receive())).data) == "client again"
                    );
                    (void)co_await relay.send_to(pace::as_bytes("reply"), allowed);
                    CHECK(
                        text_of((co_await with_deadline(deadline::after(2s), association.receive_from())).data)
                        == "reply"
                    );
                }
            );
        }
    );
}

TEST_CASE("concurrent sends leave in order and a failing application control stream only ends its association")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto proxy = proxy_address(listener.local_endpoint());
            auto armed = std::make_shared<bool>(false);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    auto client = group.spawn(
                        [&]() -> task<connection> { co_return co_await open(proxy, command::udp_associate, {}); }
                    );
                    auto accepted = co_await listener.accept();
                    auto accepting = accept_request(any_stream(fragile_stream(std::move(accepted), armed)));
                    auto request = co_await std::move(accepting);
                    // Over an application stream the caller supplies the addresses; without them nothing is answered.
                    CHECK(request.source.address.empty());
                    auto opening = server_udp_association::open(request);
                    CHECK_THROWS_AS((void)co_await std::move(opening), std::invalid_argument);
                    const udp_relay_options local{.local = udp::endpoint{"127.0.0.1", 0}};
                    opening = server_udp_association::open(request, local);
                    CHECK_THROWS_AS((void)co_await std::move(opening), std::invalid_argument);
                    request.source = tcp::endpoint{.address = "127.0.0.1", .port = 0};
                    opening = server_udp_association::open(request, local);
                    auto relay = co_await std::move(opening);
                    auto control = co_await std::move(client);
                    const udp::endpoint relay_endpoint{"127.0.0.1", control.bound.port};
                    udp::socket socket(io, {"127.0.0.1", 0});

                    const address peer{"192.0.2.5", 5};
                    const auto hello = encode_udp(peer, pace::as_bytes("hello"));
                    co_await socket.send(hello.front(), relay_endpoint);
                    auto first = co_await with_deadline(deadline::after(2s), relay.receive());
                    CHECK(relay.accept_client(first.source));
                    constexpr int count = 6;
                    for (int i = 0; i < count; ++i)
                    {
                        (void)group.spawn(
                            [&, i]() -> task<void>
                            {
                                const auto text = std::to_string(i);
                                (void)co_await relay.send_to(pace::as_bytes(text), peer);
                            }
                        );
                    }
                    for (int i = 0; i < count; ++i)
                    {
                        auto packet = co_await with_deadline(deadline::after(2s), socket.receive());
                        const auto item = decode_udp(packet.data);
                        CHECK(item.target == peer);
                        CHECK(text_of(item.data) == std::to_string(i));
                    }

                    // An application stream that throws something other than std::system_error ends the association
                    // and nothing else: the context keeps running.
                    *armed = true;
                    const std::string poke = "x";
                    co_await pace::write(control.transport, poke);
                    CHECK(
                        co_await failure_of(with_deadline(deadline::after(2s), relay.receive()))
                        == std::errc::operation_canceled
                    );
                    CHECK_FALSE(relay.is_open());
                }
            );
        }
    );
}

TEST_CASE("SOCKS4 and SOCKS4a CONNECT preserve fragmented requests and payload after the last NUL")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            for (bool domain : {false, true})
            {
                const std::string head = domain ? std::string("\x04\x01\x01\xbb\0\0\0\x09", 8)
                                                : std::string("\x04\x01\x01\xbb\xc0\0\x02\x0a", 8);
                auto client = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                auto server = co_await listener.accept();
                co_await pace::write(client, head.substr(0, 1));
                auto prefix = co_await server.read_exact(1);
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        auto work = domain ? accept_socks4(any_stream(std::move(server)), prefix)
                                           : accept_socks4(std::move(server), prefix);
                        auto accepting = group.spawn(std::move(work));
                        co_await pace::write(client, head.substr(1, 4));
                        co_await io.sleep_for(2ms);
                        co_await pace::write(client, head.substr(5) + "alic");
                        co_await io.sleep_for(2ms);
                        std::string last("e\0", 2);
                        if (domain)
                        {
                            last += std::string("relay.example\0", 14);
                        }
                        co_await pace::write(client, last + "payload");
                        auto req = co_await std::move(accepting);
                        CHECK(req.userid == "alice");
                        CHECK(req.target.port == 443);
                        CHECK(req.target.host == (domain ? "relay.example" : "192.0.2.10"));
                        const address bound{"127.0.0.1", 1234};
                        co_await send_socks4_reply(req.control, true, bound);
                        CHECK(text_of(co_await client.read_exact(8)) == std::string("\0\x5a\x04\xd2\x7f\0\0\1", 8));
                        CHECK(text_of(co_await pace::read_exact(req.control, 7)) == "payload");
                        co_await pace::write(client, "!");
                        CHECK(text_of(co_await pace::read_exact(req.control, 1)) == "!");
                    }
                );
            }
        }
    );
}

TEST_CASE("SOCKS4 handoff keeps the preread tail, supports delayed denial and rejects mandatory authentication")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const std::string request("\x04\x01\0\x50\x7f\0\0\1admin\0data", 18);
            for (bool auth : {false, true})
            {
                auto client = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                auto socket = co_await listener.accept();
                auto work = accept_socks4(std::move(socket), as_bytes(request), {.require_authentication = auth});
                if (auth)
                {
                    CHECK(co_await failure_of(std::move(work)) == reply::denied);
                }
                else
                {
                    auto req = co_await std::move(work);
                    CHECK(text_of(co_await pace::read_exact(req.control, 4)) == "data");
                    co_await send_socks4_reply(req.control, false);
                }
                CHECK(text_of(co_await client.read_exact(8)) == std::string("\0\x5b\0\0\0\0\0\0", 8));
            }
        }
    );
}

TEST_CASE("SOCKS4 bounds both fields and rejects invalid headers, EOF, timeout and cancellation")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            using namespace std::string_literals;
            const auto marker = "\x04\x01\0\x50\0\0\0\1"s;
            const std::vector<std::string> invalid{
                "\x04\x02\0\x50\x7f\0\0\1\0"s,
                "\x05\x01\0\x50\x7f\0\0\1\0"s,
                "\x04\x01\0\0\x7f\0\0\1\0"s,
                marker + "\0\0"s,
                marker + "12345\0a\0"s,
                marker + "\0abcde\0"s,
                marker + "abc",
                marker + "\0abc"s
            };
            for (const auto& wire : invalid)
            {
                auto client = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                auto socket = co_await listener.accept();
                co_await client.shutdown_write();
                const socks4_options bounds{.max_userid = 4, .max_domain = 4};
                CHECK(co_await failure_of(accept_socks4(std::move(socket), as_bytes(wire), bounds)));
            }
            for (bool cancel : {false, true})
            {
                auto client = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
                auto socket = co_await listener.accept();
                cancellation_source stop;
                auto timer = io.call_after(
                    10ms,
                    [&]
                    {
                        if (cancel)
                        {
                            stop.request_cancellation();
                        }
                    }
                );
                auto work = accept_socks4(std::move(socket), as_bytes(marker), {.timeout = 50ms});
                auto code = co_await failure_of(with_cancellation(stop.token(), std::move(work)));
                CHECK(code == (cancel ? std::errc::operation_canceled : std::errc::timed_out));
            }
        }
    );
}
} // namespace
