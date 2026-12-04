#include <pace/proxy.hpp>

#include <iostream>
#include <memory>
#include <stdexcept>
#include <system_error>

#ifdef PACE_HAS_SOCKS5_GSSAPI
#include "proxy/gss_token.hpp"
#include "proxy/stream_access.hpp"
#endif

#if defined(PACE_HAS_SOCKS5_GSSAPI) && defined(_WIN32)
#include <cstdlib>
#include <exception>

#include <windows.h>
#endif

namespace
{
using namespace pace;
using namespace pace::proxy;
using namespace pace::proxy::socks5::wire;
using namespace std::chrono_literals;
using pace::proxy::detail::dial;

// The interop clients exercise BIND and UDP ASSOCIATE as well as CONNECT.
const std::vector<command> every_command{command::connect, command::bind, command::udp_associate};

#if defined(PACE_HAS_SOCKS5_GSSAPI) && defined(_WIN32)
class fixture_logon
{
public:
    fixture_logon()
    {
        const auto* password = std::getenv("PACE_TEST_KERBEROS_PASSWORD");
        if (!password)
        {
            return;
        }
        HANDLE token{};
        if (!LogonUserA(
                "client",
                "PACE.TEST",
                password,
                LOGON32_LOGON_NEW_CREDENTIALS,
                LOGON32_PROVIDER_WINNT50,
                &token
            ))
        {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "create fixture logon");
        }
        const std::unique_ptr<void, decltype(&CloseHandle)> owner(token, CloseHandle);
        if (!ImpersonateLoggedOnUser(token))
        {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "use fixture logon");
        }
        active_ = true;
    }

    ~fixture_logon()
    {
        if (active_ && !RevertToSelf())
        {
            std::terminate();
        }
    }

    fixture_logon(const fixture_logon&) = delete;
    fixture_logon& operator=(const fixture_logon&) = delete;

private:
    bool active_{};
};
#endif

void expect(bool ok)
{
    if (!ok)
    {
        throw std::runtime_error("proxy peer returned unexpected data");
    }
}

template <class Auth>
task<void> exercise(address proxy, Auth auth, address origin, bool bind_udp, bool fragments)
{
    std::cerr << "SOCKS5 CONNECT\n";
    auto result = co_await open(proxy, command::connect, origin, auth);
    co_await pace::write(result.transport, "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n");
    std::string response;
    std::array<char, 4096> bytes{};
    while (auto n = co_await result.transport.read_some(as_writable_bytes(std::span(bytes))))
    {
        response.append(bytes.data(), n);
    }
    expect(response.ends_with("pace-socks\n"));
    if (!bind_udp)
    {
        co_return;
    }
    const auto client_host = result.transport.local_endpoint().address;
    std::cerr << "SOCKS5 BIND\n";
    auto bound = co_await open(proxy, command::bind, {client_host, 0}, auth);
    auto incoming = co_await dial(bound.bound);
    auto accepted = co_await receive_reply(bound.transport);
    expect(accepted.port == incoming.local_endpoint().port);
    co_await pace::write(incoming, "incoming");
    expect(pace::as_string_view(co_await pace::read_exact(bound.transport, 8)) == "incoming");
    std::cerr << "SOCKS5 UDP ASSOCIATE\n";
    auto association = co_await udp_association::attach(co_await open(proxy, command::udp_associate, {}, auth));
    udp::socket echo(this_context(), {client_host, 0});
    const address target{client_host, echo.local_endpoint().port};
    (void)co_await association.send_to(as_bytes("datagram"), target);
    auto packet = co_await echo.receive();
    expect(as_string_view(packet.data) == "datagram");
    co_await echo.send(as_bytes("returned"), packet.sender);
    auto answer = co_await association.receive_from();
    expect(as_string_view(answer.data) == "returned" && answer.target.port == echo.local_endpoint().port);
    if (fragments)
    {
        std::string large(2048, 'x');
        co_await association.send_to(as_bytes(large), target, 256);
        auto reassembled = co_await echo.receive();
        expect(as_string_view(reassembled.data) == large);
    }
}

#ifdef PACE_HAS_SOCKS5_GSSAPI
task<void> exercise_udp_order(address proxy, const authentication<gss_method>& auth)
{
    using access = pace::proxy::detail::stream_access;
    std::cerr << "SOCKS5 UDP gaps, reordering and replay\n";
    auto binding = co_await open(proxy, command::udp_associate, {}, auth);
    const auto client_host = binding.transport.local_endpoint().address;
    udp::socket socket(this_context(), {client_host, 0});
    udp::socket echo(this_context(), {client_host, 0});
    const address target{client_host, echo.local_endpoint().port};
    const auto wildcard = binding.bound.host == "0.0.0.0" || binding.bound.host == "::";
    const udp::endpoint relay{wildcard ? proxy.host : binding.bound.host, binding.bound.port};
    const auto text = [](std::span<const std::byte> bytes) { return pace::as_string_view(bytes); };
    auto request = access::protect_packet(binding.transport, encode_udp(target, pace::as_bytes("request")).front());
    const auto request_sequence = gss_token_sequence(text(request).substr(4));
    co_await socket.send(request, relay);
    auto forwarded = co_await with_deadline(deadline::after(3s), echo.receive());
    expect(text(forwarded.data) == "request");
    auto next = access::protect_packet(binding.transport, encode_udp(target, pace::as_bytes("next")).front());
    const auto next_sequence = gss_token_sequence(text(next).substr(4));
    expect(request_sequence && next_sequence && *next_sequence == *request_sequence + 1);
    co_await socket.send(next, relay);
    expect(text((co_await with_deadline(deadline::after(3s), echo.receive())).data) == "next");

    auto reply_packet = [&](std::string_view payload) -> task<std::vector<std::byte>>
    {
        co_await echo.send(pace::as_bytes(payload), forwarded.sender);
        auto packet = co_await with_deadline(deadline::after(3s), socket.receive());
        co_return std::move(packet.data);
    };
    auto reject = [&](const std::vector<std::byte>& packet)
    {
        try
        {
            (void)access::unprotect_packet(binding.transport, packet);
        }
        catch (const std::system_error& error)
        {
            expect(error.code() == make_error_code(reply::denied));
            return;
        }
        expect(false);
    };
    const auto payload_of = [&](const std::vector<std::byte>& packet)
    { return std::string(text(decode_udp(access::unprotect_packet(binding.transport, packet)).data)); };
    (void)co_await reply_packet("lost");
    const auto early = co_await reply_packet("early");
    const auto late = co_await reply_packet("late");
    expect(payload_of(late) == "late");
    expect(payload_of(early) == "early");
    reject(late);
    auto altered = co_await reply_packet("tampered");
    altered.back() ^= std::byte{1};
    reject(altered);
    const auto valid = co_await reply_packet("valid");
    expect(payload_of(valid) == "valid");
}
#endif

task<void> peer(std::span<char*> args)
{
    const std::string mode = args[1];
    if (mode == "environment")
    {
        expect(chain{}.empty());
        expect(chain::from_environment({"svc.example", 443}, "https").empty());
        expect(!chain::from_environment({"svc.example", 80}).empty());
        expect(chain::from_environment({"10.1.2.3", 80}).empty());
        expect(!chain::from_environment({"outside.invalid", 443}, "https").empty());
        co_return;
    }
    if (mode == "nat-client" && args.size() == 4)
    {
        auto port = static_cast<std::uint16_t>(std::stoi(args[3]));
        auto assoc = co_await udp_association::attach(co_await open({args[2], port}, command::udp_associate, {}));
        (void)co_await assoc.send_to(as_bytes("behind NAT"), {"127.0.0.1", 45432}, 13);
        auto result = co_await assoc.receive_from();
        expect(as_string_view(result.data) == "behind NAT" && result.target == address{"127.0.0.1", 45432});
        co_return;
    }
    if (mode == "server" || mode == "nat-server")
    {
        auto listener = tcp::listen({mode == "nat-server" ? args[2] : "127.0.0.1", 0});
        std::cout << listener.local_endpoint().port << std::endl;
#ifdef PACE_HAS_SOCKS5_GSSAPI
        if (mode == "server" && args.size() == 3)
        {
            auto level = static_cast<gss_protection>(std::stoi(args[2]));
            co_await serve(
                listener,
                {.allowed_commands = every_command},
                authentication{gss_method{"socks@localhost", level, {}}}
            );
            co_return;
        }
#endif
        co_await serve(listener, {.allowed_commands = every_command, .allow_open_relay = mode == "nat-server"});
        co_return;
    }
    if (args.size() < 6)
    {
        throw std::invalid_argument("client HOST PROXY_PORT HTTP_PORT connect|all|fragments|reorder [level]");
    }
    address proxy{args[2], static_cast<std::uint16_t>(std::stoi(args[3]))};
    address origin{args[2], static_cast<std::uint16_t>(std::stoi(args[4]))};
    const std::string_view commands = args[5];
    const bool fragments = commands == "fragments";
    const bool all = fragments || commands == "all" || commands == "reorder";
#ifdef PACE_HAS_SOCKS5_GSSAPI
    if (args.size() == 7)
    {
        auto level = static_cast<gss_protection>(std::stoi(args[6]));
        const authentication auth{gss_method{"socks@localhost", level, {}}};
        co_await with_deadline(deadline::after(20s), exercise(proxy, auth, origin, all, fragments));
        if (commands == "reorder")
        {
            co_await with_deadline(deadline::after(8s), exercise_udp_order(proxy, auth));
        }
        co_return;
    }
#endif
    co_await with_deadline(deadline::after(20s), exercise(proxy, authentication{no_auth{}}, origin, all, fragments));
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc < 2)
        {
            return 2;
        }
#if defined(PACE_HAS_SOCKS5_GSSAPI) && defined(_WIN32)
        // SSPI uses the calling thread's credentials. pace::run keeps the peer on this thread.
        const fixture_logon logon;
#endif
        pace::run([&] { return peer(std::span(argv, static_cast<std::size_t>(argc))); });
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
