#include <pace/proxy.hpp>

#include <iostream>
#include <stdexcept>

namespace
{
using namespace pace;
using namespace pace::proxy;
using namespace std::chrono_literals;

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
    auto bound = co_await open(proxy, command::bind, {"127.0.0.1", 0}, auth);
    auto incoming = co_await dial(bound.bound);
    auto accepted = co_await receive_reply(bound.transport);
    expect(accepted.port == incoming.local_endpoint().port);
    co_await pace::write(incoming, "incoming");
    expect(co_await pace::read_exact(bound.transport, 8) == "incoming");
    auto association = co_await udp_association::attach(co_await open(proxy, command::udp_associate, {}, auth));
    udp::socket echo(this_context(), {"127.0.0.1", 0});
    (void)co_await association.send_to(as_bytes("datagram"), {"127.0.0.1", echo.local_endpoint().port});
    auto packet = co_await echo.receive();
    expect(packet.data == "datagram");
    co_await echo.send("returned", packet.sender);
    auto answer = co_await association.receive_from();
    expect(answer.data == "returned" && answer.target.port == echo.local_endpoint().port);
    if (fragments)
    {
        std::string large(2048, 'x');
        co_await association.send_to(as_bytes(large), {"127.0.0.1", echo.local_endpoint().port}, 256);
        expect((co_await echo.receive()).data == large);
    }
}

task<void> peer(std::span<char*> args)
{
    const std::string mode = args[1];
    if (mode == "environment")
    {
        expect(chain{}.empty());
        expect(chain::from_environment({"svc.example", 443}, true).empty());
        expect(!chain::from_environment({"svc.example", 80}).empty());
        expect(chain::from_environment({"10.1.2.3", 80}).empty());
        expect(!chain::from_environment({"outside.invalid", 443}, true).empty());
        co_return;
    }
    if (mode == "nat-client" && args.size() == 4)
    {
        auto port = static_cast<std::uint16_t>(std::stoi(args[3]));
        auto assoc = co_await udp_association::attach(co_await open({args[2], port}, command::udp_associate, {}));
        (void)co_await assoc.send_to(as_bytes("behind NAT"), {"127.0.0.1", 45432}, 13);
        auto result = co_await assoc.receive_from();
        expect(result.data == "behind NAT" && result.target == address{"127.0.0.1", 45432});
        co_return;
    }
    if (mode == "server" || mode == "nat-server")
    {
        auto listener = tcp::listen({mode == "nat-server" ? args[2] : "127.0.0.1", 0});
        std::cout << listener.local_endpoint().port << std::endl;
#ifdef PACE_HAS_SOCKS5_GSSAPI
        if (mode == "server" && args.size() == 3)
        {
            auto level = static_cast<protection>(std::stoi(args[2]));
            co_await serve(listener, {}, authentication{gss_method{"socks@localhost", level, {}}});
            co_return;
        }
#endif
        co_await serve(listener);
        co_return;
    }
    if (args.size() < 5)
    {
        throw std::invalid_argument("client PROXY_PORT HTTP_PORT connect|all [level]");
    }
    address proxy{"127.0.0.1", static_cast<std::uint16_t>(std::stoi(args[2]))};
    address origin{"127.0.0.1", static_cast<std::uint16_t>(std::stoi(args[3]))};
    bool fragments = std::string_view(args[4]) == "fragments";
    bool all = fragments || std::string_view(args[4]) == "all";
#ifdef PACE_HAS_SOCKS5_GSSAPI
    if (args.size() == 6)
    {
        auto level = static_cast<protection>(std::stoi(args[5]));
#ifdef _WIN32
        // SSPI uses the current logon session. Supply the fixture realm's outbound identity.
        HANDLE token{};
        if (!LogonUserW(
                L"client",
                L"PACE.TEST",
                L"fixture-client",
                LOGON32_LOGON_NEW_CREDENTIALS,
                LOGON32_PROVIDER_WINNT50,
                &token
            ))
        {
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "fixture logon");
        }
        const auto ok = ImpersonateLoggedOnUser(token);
        CloseHandle(token);
        if (!ok)
        {
            throw std::runtime_error("could not select the fixture logon session");
        }
        const std::string service = "socks/localhost@PACE.TEST";
#else
        const std::string service = "socks@localhost";
#endif
        co_await exercise(proxy, authentication{gss_method{service, level, {}}}, origin, all, fragments);
        co_return;
    }
#endif
    co_await exercise(proxy, authentication{no_auth{}}, origin, all, fragments);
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
        pace::run([&] { return peer(std::span(argv, static_cast<std::size_t>(argc))); });
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
