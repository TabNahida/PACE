// The PACE side of tests/interop/connect_ip_peers.py: the same exchange as tests/interop/connect_ip_go/main.go.
//
//     pace_connect_ip_peer server CERTS          prints the UDP port, reflects packets in one tunnel on /vpn
//     pace_connect_ip_peer client CERTS HOST:PORT
#include <pace/pace.hpp>

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace pace;
using namespace std::chrono_literals;

// Takes a view, not a std::string: a temporary string for a literal argument would live across the co_await of a
// `check(co_await ..., "...")`, and MSVC then fails to compile the symmetric transfer's tail call (C4737).
void check(bool value, std::string_view what)
{
    if (!value)
    {
        throw std::runtime_error(std::string(what));
    }
}

proxy::ip_prefix prefix(std::string_view text)
{
    return proxy::ip_prefix::parse(text).value();
}

// A UDP packet from 192.0.2.2 to 198.51.100.7 with a valid IPv4 header checksum and no UDP checksum.
std::vector<std::byte> packet()
{
    std::vector<std::uint8_t> b{0x45, 0,  0,   32, 0,    0,    0,    0,    64, 17, 0, 0, 192, 0,   2,   2,
                                198,  51, 100, 7,  0x30, 0x39, 0x30, 0x3a, 0,  12, 0, 0, 'p', 'i', 'n', 'g'};
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < 20; i += 2)
    {
        sum += static_cast<std::uint32_t>(b[i] << 8 | b[i + 1]);
    }
    while (sum >> 16)
    {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    b[10] = static_cast<std::uint8_t>(~sum >> 8);
    b[11] = static_cast<std::uint8_t>(~sum);
    std::vector<std::byte> result(b.size());
    std::ranges::transform(b, result.begin(), [](std::uint8_t value) { return std::byte{value}; });
    return result;
}

// Exchanging the addresses keeps both checksums valid.
std::vector<std::byte> reflect(std::vector<std::byte> bytes)
{
    std::swap_ranges(bytes.begin() + 12, bytes.begin() + 16, bytes.begin() + 16);
    return bytes;
}

// Whether `answer` is the reflection of `sent`. A router on the way may have decremented the TTL (connect-ip-go
// does when it forwards a packet into the tunnel), which also changes the header checksum.
bool reflection_of(const std::vector<std::byte>& answer, const std::vector<std::byte>& sent)
{
    auto expected = reflect(sent);
    if (answer.size() != expected.size())
    {
        return false;
    }
    for (const std::size_t ignored : {8, 10, 11})
    {
        expected[ignored] = answer[ignored];
    }
    return answer == expected;
}

int run_server(const std::filesystem::path& certs)
{
    bool passed = false;
    pace::run(
        [&](io_context& io) -> task<void>
        {
            tls::config security;
            security.identity = crypto::credentials::from_pem_files(
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h3"};
            quic::listener listener(io, {"127.0.0.1", 0}, security);
            std::cout << listener.local_endpoint().port << std::endl;
            proxy::connect_ip_options options;
            options.uri = proxy::connect_ip_template("/vpn");
            // A test proxy on loopback only.
            options.authorize = [](const proxy::ip_access_request& request)
            { return request.peer.address == "127.0.0.1"; };
            options.handle = [&](proxy::ip_tunnel& tunnel) -> task<void>
            {
                // Built before the co_await: a braced temporary would live across it, which MSVC rejects (C4737).
                std::vector<proxy::ip_assignment> addresses{{0, prefix("192.0.2.2")}};
                std::vector<proxy::ip_route> advertised{proxy::ip_route::from_prefix(prefix("198.51.100.0/24"))};
                co_await tunnel.assign(std::move(addresses));
                co_await tunnel.advertise(std::move(advertised));
                while (auto received = co_await tunnel.receive())
                {
                    // send() takes a span: a temporary vector would also live across its co_await.
                    const auto answer = reflect(std::move(*received));
                    check(co_await tunnel.send(answer) == proxy::ip_send_result::sent, "reflect");
                    passed = true;
                }
            };
            http::router routes;
            routes.add("CONNECT", "/vpn", proxy::connect_ip(std::move(options)));
            co_await with_task_group(
                {.deadline = deadline::after(20s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    while (!passed)
                    {
                        co_await io.sleep_for(10ms);
                    }
                    co_await io.sleep_for(500ms);
                    group.cancel();
                }
            );
        }
    );
    return passed ? 0 : 1;
}

int run_client(const std::filesystem::path& certs, const std::string& address)
{
    pace::run(
        [&](io_context& io) -> task<void>
        {
            tls::config trust;
            trust.trust = crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
            trust.alpn = {"h3"};
            proxy::chain route({"masque://" + address});
            route.quic_trust = &trust;
            route.connect_ip_path = "/vpn";
            auto tunnel = co_await route.connect_ip();
            while (tunnel.local_addresses().empty() || tunnel.routes().empty())
            {
                co_await tunnel.wait_for_configuration();
            }
            check(tunnel.local_addresses().front().prefix == prefix("192.0.2.2"), "assigned address");
            const auto sent = packet();
            bool reflected = false;
            for (int attempt = 0; attempt < 20 && !reflected; ++attempt)
            {
                check(co_await tunnel.send(sent) == proxy::ip_send_result::sent, "send");
                try
                {
                    const auto answer = co_await with_deadline(deadline::after(200ms), tunnel.receive());
                    reflected = answer && reflection_of(*answer, sent);
                }
                catch (const std::system_error&)
                {
                }
            }
            check(
                reflected,
                "reflection (rejected " + std::to_string(tunnel.rejected_incoming()) + ", dropped "
                    + std::to_string(tunnel.dropped_incoming()) + ")"
            );
            tunnel.close();
            co_await io.sleep_for(100ms);
        }
    );
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string mode = argc > 1 ? argv[1] : "";
        if (mode == "server" && argc == 3)
        {
            return run_server(argv[2]);
        }
        if (mode == "client" && argc == 4)
        {
            return run_client(argv[2], argv[3]);
        }
        std::cerr << "usage: pace_connect_ip_peer server CERTS | client CERTS HOST:PORT\n";
        return 2;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
