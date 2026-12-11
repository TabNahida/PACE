#include <pace/pace.hpp>
#include "proxy/ip_wire.hpp"
#include "support/connect_udp.hpp"
#include "support/pace_test.hpp"

#include <array>
#include <string>
#include <vector>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
using pace::test::require;
#ifdef PACE_HAS_HTTP3
using pace::test::connect_udp::quic_configs;
#endif

std::array<std::uint8_t, 16> v4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d)
{
    return {a, b, c, d};
}

proxy::ip_prefix prefix(std::string_view text)
{
    auto parsed = proxy::ip_prefix::parse(text);
    require(parsed.has_value(), std::string(text));
    return *parsed;
}

// An IPv4 packet of `protocol` with a valid header checksum and `payload` after the header.
std::vector<std::byte> ipv4_packet(
    const std::array<std::uint8_t, 16>& source,
    const std::array<std::uint8_t, 16>& destination,
    std::uint8_t protocol = 17,
    std::string_view payload = "12345678data"
)
{
    std::vector<std::uint8_t> bytes(20 + payload.size());
    bytes[0] = 0x45;
    bytes[2] = static_cast<std::uint8_t>(bytes.size() >> 8);
    bytes[3] = static_cast<std::uint8_t>(bytes.size());
    bytes[8] = 64;
    bytes[9] = protocol;
    std::copy_n(source.begin(), 4, bytes.begin() + 12);
    std::copy_n(destination.begin(), 4, bytes.begin() + 16);
    const auto sum = proxy::ip_wire::checksum_finish(proxy::ip_wire::checksum_add(0, std::span(bytes).first(20)));
    bytes[10] = static_cast<std::uint8_t>(sum >> 8);
    bytes[11] = static_cast<std::uint8_t>(sum);
    std::copy(payload.begin(), payload.end(), bytes.begin() + 20);
    std::vector<std::byte> packet(bytes.size());
    std::copy_n(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size(), packet.data());
    return packet;
}

std::vector<std::byte> ipv6_packet(
    const std::array<std::uint8_t, 16>& source,
    const std::array<std::uint8_t, 16>& destination,
    std::vector<std::uint8_t> extensions,
    std::uint8_t first_header,
    std::string_view payload = "payload!"
)
{
    std::vector<std::uint8_t> bytes(40);
    bytes[0] = 0x60;
    const auto length = extensions.size() + payload.size();
    bytes[4] = static_cast<std::uint8_t>(length >> 8);
    bytes[5] = static_cast<std::uint8_t>(length);
    bytes[6] = first_header;
    bytes[7] = 64;
    std::copy(source.begin(), source.end(), bytes.begin() + 8);
    std::copy(destination.begin(), destination.end(), bytes.begin() + 24);
    bytes.insert(bytes.end(), extensions.begin(), extensions.end());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    std::vector<std::byte> packet(bytes.size());
    std::copy_n(reinterpret_cast<const std::byte*>(bytes.data()), bytes.size(), packet.data());
    return packet;
}
} // namespace

TEST_CASE("CONNECT-IP capsules round-trip and reject malformed values")
{
    namespace wire = proxy::ip_wire;
    const std::vector<proxy::ip_assignment> assigned{{0, prefix("192.0.2.2")}, {7, prefix("2001:db8::/64")}};
    CHECK(wire::parse_assign(wire::encode_assign(assigned)) == assigned);
    CHECK(wire::parse_assign("") == std::vector<proxy::ip_assignment>{});
    const std::vector<proxy::ip_address_request> requested{{1, prefix("0.0.0.0/32")}, {2, prefix("::/64")}};
    CHECK(wire::parse_request(wire::encode_request(requested)) == requested);
    std::vector<proxy::ip_route> routes{
        proxy::ip_route::from_prefix(prefix("198.51.100.0/24")),
        proxy::ip_route::from_prefix(prefix("203.0.113.0/24"), 17),
        proxy::ip_route::from_prefix(prefix("2001:db8:1::/48"))
    };
    CHECK(wire::parse_routes(wire::encode_routes(routes)) == routes);
    CHECK(routes[0].end == v4(198, 51, 100, 255));

    // Malformed entries: a version other than 4 or 6, a prefix longer than the address, host bits, truncation.
    auto bad_version = wire::encode_assign({{0, prefix("192.0.2.2")}});
    bad_version[1] = 5;
    CHECK_FALSE(wire::parse_assign(bad_version));
    auto long_prefix = wire::encode_assign({{0, prefix("192.0.2.2")}});
    long_prefix.back() = 33;
    CHECK_FALSE(wire::parse_assign(long_prefix));
    proxy::ip_prefix host_bits = prefix("192.0.2.0/24");
    host_bits.address[3] = 1;
    CHECK_FALSE(wire::parse_assign(wire::encode_assign({{0, host_bits}})));
    CHECK_FALSE(wire::parse_assign(wire::encode_assign(assigned).substr(0, 5)));
    // An ADDRESS_REQUEST needs one entry, nonzero IDs, each once.
    CHECK_FALSE(wire::parse_request(""));
    CHECK_FALSE(wire::parse_request(wire::encode_request({{0, prefix("0.0.0.0/32")}})));
    CHECK_FALSE(wire::parse_request(wire::encode_request({{3, prefix("0.0.0.0/32")}, {3, prefix("::/128")}})));
    // Routes: start after end, out of order, overlapping for one protocol, or all-protocol overlapping specific.
    auto reversed = proxy::ip_route::from_prefix(prefix("198.51.100.0/24"));
    std::swap(reversed.start, reversed.end);
    CHECK_FALSE(wire::parse_routes(wire::encode_routes({reversed})));
    CHECK_FALSE(wire::parse_routes(wire::encode_routes({routes[2], routes[0]})));
    CHECK_FALSE(
        wire::parse_routes(
            wire::encode_routes(
                {proxy::ip_route::from_prefix(prefix("198.51.100.0/24")),
                 proxy::ip_route::from_prefix(prefix("198.51.100.128/25"))}
            )
        )
    );
    CHECK_FALSE(
        wire::parse_routes(
            wire::encode_routes(
                {proxy::ip_route::from_prefix(prefix("198.51.100.0/24")),
                 proxy::ip_route::from_prefix(prefix("198.51.100.7"), 6)}
            )
        )
    );
    CHECK(
        wire::parse_routes(
            wire::encode_routes(
                {proxy::ip_route::from_prefix(prefix("198.51.100.0/25")),
                 proxy::ip_route::from_prefix(prefix("198.51.100.128/25"), 6)}
            )
        )
    );
    CHECK_FALSE(wire::parse_routes(wire::encode_routes(routes).substr(1)));
}

TEST_CASE("CONNECT-IP prefixes and URI templates")
{
    const auto parsed = prefix("2001:db8::/32");
    CHECK(parsed.version == 6);
    CHECK(parsed.length == 32);
    CHECK(parsed.to_string() == "2001:db8::/32");
    CHECK(prefix("192.0.2.1").to_string() == "192.0.2.1/32");
    CHECK_FALSE(proxy::ip_prefix::parse("192.0.2.1/24"));
    CHECK_FALSE(proxy::ip_prefix::parse("192.0.2.0/33"));
    CHECK_FALSE(proxy::ip_prefix::parse("192.0.2.0/"));
    CHECK_FALSE(proxy::ip_prefix::parse("example.com"));
    const std::array<std::uint8_t, 4> inside{198, 51, 100, 77};
    const std::array<std::uint8_t, 4> outside{198, 51, 101, 77};
    CHECK(prefix("198.51.100.0/24").contains(inside));
    CHECK_FALSE(prefix("198.51.100.0/24").contains(outside));
    CHECK(prefix("198.51.100.64/26").contains(inside));
    CHECK(prefix("0.0.0.0/0").contains(outside));

    const proxy::connect_ip_template uri;
    CHECK(uri.expand({}) == "/.well-known/masque/ip/*/*/");
    CHECK(uri.expand({"2001:db8::/32", 17}) == "/.well-known/masque/ip/2001%3Adb8%3A%3A%2F32/17/");
    CHECK(uri.parse("/.well-known/masque/ip/2001%3adb8%3A%3A%2f32/17/") == proxy::ip_scope{"2001:db8::/32", 17});
    CHECK(uri.parse("/.well-known/masque/ip/example.com/*/") == proxy::ip_scope{"example.com", {}});
    CHECK(uri.parse("/.well-known/masque/ip/192.0.2.7/6/") == proxy::ip_scope{"192.0.2.7", 6});
    CHECK_FALSE(uri.parse("/.well-known/masque/ip/192.0.2.7%2F24/*/")); // host bits
    CHECK_FALSE(uri.parse("/.well-known/masque/ip/*/256/"));
    CHECK_FALSE(uri.parse("/.well-known/masque/ip/*/-1/"));
    CHECK_FALSE(uri.parse("/.well-known/masque/ip/fe80%3A%3A1%2525eth0/*/")); // a zone identifier
    CHECK_FALSE(uri.parse("/.well-known/masque/ip/a/b/c/"));
    CHECK_FALSE(uri.parse("/.well-known/masque/udp/*/*/"));
    CHECK_THROWS_AS((void)uri.expand({"bad name!", {}}), std::invalid_argument);

    const proxy::connect_ip_template query("/vpn?t={target}&p={ipproto}");
    CHECK(query.expand({"192.0.2.0/24", 1}) == "/vpn?t=192.0.2.0%2F24&p=1");
    CHECK(query.parse("/vpn?t=192.0.2.0%2F24&p=1") == proxy::ip_scope{"192.0.2.0/24", 1});
    const proxy::connect_ip_template fixed("/vpn");
    CHECK(fixed.parse("/vpn") == proxy::ip_scope{});
    CHECK_THROWS_AS((void)fixed.expand({"192.0.2.1", {}}), std::invalid_argument);
    CHECK_THROWS_AS(proxy::connect_ip_template("/ip/{target}{ipproto}"), std::invalid_argument);
    CHECK_THROWS_AS(proxy::connect_ip_template("/ip/{target}/{other}"), std::invalid_argument);
    CHECK_THROWS_AS(proxy::connect_ip_template("relative"), std::invalid_argument);
}

TEST_CASE("CONNECT-IP reads IP headers and builds ICMP errors")
{
    namespace wire = proxy::ip_wire;
    const auto packet = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7));
    const auto info = wire::parse_packet(packet);
    REQUIRE(info);
    CHECK(info->version == 4);
    CHECK(info->protocol == 17);
    CHECK(info->source == v4(192, 0, 2, 2));
    CHECK_FALSE(info->icmp_error);
    auto corrupt = packet;
    corrupt[10] ^= std::byte{1};
    CHECK_FALSE(wire::parse_packet(corrupt));
    auto longer = packet;
    longer.push_back(std::byte{0});
    CHECK_FALSE(wire::parse_packet(longer));
    CHECK_FALSE(wire::parse_packet(std::span(packet).first(19)));
    CHECK_FALSE(wire::parse_packet({}));

    std::array<std::uint8_t, 16> a{0x20, 0x01, 0x0d, 0xb8};
    std::array<std::uint8_t, 16> b = a;
    a[15] = 1;
    b[15] = 2;
    // Hop-by-hop options, then a first fragment, then UDP.
    const auto v6 = ipv6_packet(a, b, {44, 0, 0, 0, 0, 0, 0, 0, 17, 0, 0, 1, 0, 0, 0, 1}, 0);
    const auto info6 = wire::parse_packet(v6);
    REQUIRE(info6);
    CHECK(info6->protocol == 17);
    CHECK_FALSE(info6->later_fragment);
    // A later fragment: its upper-layer header is elsewhere.
    const auto later = wire::parse_packet(ipv6_packet(a, b, {17, 0, 0, 8, 0, 0, 0, 1}, 44));
    REQUIRE(later);
    CHECK(later->later_fragment);
    CHECK_FALSE(wire::parse_packet(ipv6_packet(a, b, {17, 9}, 0))); // truncated extension header
    const auto icmp6 = wire::parse_packet(ipv6_packet(a, b, {}, 58, std::string("\x01\x00\x00\x00", 4)));
    REQUIRE(icmp6);
    CHECK(icmp6->icmp_error);

    // A Destination Unreachable about `packet`, which parses and carries valid checksums.
    const auto error = wire::icmp_error(*info, packet, v4(198, 51, 100, 7), 13);
    const auto error_info = wire::parse_packet(error);
    REQUIRE(error_info);
    CHECK(error_info->protocol == 1);
    CHECK(error_info->icmp_error);
    CHECK(error_info->destination == v4(192, 0, 2, 2));
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(error.data()), error.size());
    CHECK(bytes[20] == 3);
    CHECK(bytes[21] == 13);
    CHECK(wire::checksum_finish(wire::checksum_add(0, bytes.subspan(20))) == 0);
    const auto too_big = wire::icmp_error(*info6, v6, b, 0, 1280);
    const std::span big(reinterpret_cast<const std::uint8_t*>(too_big.data()), too_big.size());
    CHECK(big[40] == 2);
    CHECK(wire::parse_packet(too_big));
    std::uint32_t sum = wire::checksum_add(0, big.subspan(8, 32));
    sum += static_cast<std::uint32_t>(big.size() - 40) + 58;
    CHECK(wire::checksum_finish(wire::checksum_add(sum, big.subspan(40))) == 0);
}

// The end-to-end tests run over TLS: CONNECT-IP over HTTP/1.1 and HTTP/2 with https, and HTTP/3.
#ifdef PACE_HAS_TLS
namespace
{
// The same packet with source and destination exchanged and the checksum recomputed.
std::vector<std::byte> reflect(std::vector<std::byte> packet)
{
    auto* bytes = reinterpret_cast<std::uint8_t*>(packet.data());
    std::swap_ranges(bytes + 12, bytes + 16, bytes + 16);
    bytes[10] = bytes[11] = 0;
    const auto sum = proxy::ip_wire::checksum_finish(proxy::ip_wire::checksum_add(0, std::span(bytes, 20)));
    bytes[10] = static_cast<std::uint8_t>(sum >> 8);
    bytes[11] = static_cast<std::uint8_t>(sum);
    return packet;
}

// The proxy side of the end-to-end tests: assign 192.0.2.2 and 2001:db8::2, advertise 198.51.100.0/24 and
// 2001:db8:1::/48, then answer every packet with its source and destination exchanged.
proxy::connect_ip_options reflector(std::string& user)
{
    proxy::connect_ip_options options;
    options.max_sessions = 1;
    options.authenticate = [](const http::request& req) -> std::optional<std::string>
    {
        if (req.header("Proxy-Authorization") == "Basic dTpw")
        {
            return "alice";
        }
        return {};
    };
    options.authorize = [](const proxy::ip_access_request& request)
    { return request.user == "alice" && request.scope.target != "192.0.2.99"; };
    options.handle = [&user](proxy::ip_tunnel& tunnel) -> task<void>
    {
        user = tunnel.user();
        // Locals, not braced temporaries of the co_await expressions: MSVC rejects those in coroutine lambdas (C4737).
        std::vector<proxy::ip_assignment> addresses{{0, prefix("192.0.2.2")}, {0, prefix("2001:db8::2")}};
        std::vector<proxy::ip_route> advertised{
            proxy::ip_route::from_prefix(prefix("2001:db8:1::/48")),
            proxy::ip_route::from_prefix(prefix("198.51.100.0/24"))
        };
        co_await tunnel.assign(std::move(addresses));
        co_await tunnel.advertise(std::move(advertised));
        while (auto packet = co_await tunnel.receive())
        {
            // A local, not a temporary across the co_await: MSVC cannot tail-call a symmetric transfer (C4737) while
            // a temporary waits for its destructor.
            const auto answer = reflect(std::move(*packet));
            const auto result = co_await tunnel.send(answer);
            require(result == proxy::ip_send_result::sent, "the proxy could not answer");
        }
    };
    return options;
}

task<void> exercise_ip(proxy::chain& route, const std::string& user)
{
    auto tunnel = co_await route.connect_ip({"198.51.100.0/24", 17});
    while (tunnel.local_addresses().empty() || tunnel.routes().empty())
    {
        co_await tunnel.wait_for_configuration();
    }
    require(tunnel.local_addresses().size() == 2, "assigned addresses");
    require(tunnel.routes().size() == 2 && tunnel.routes()[0].version == 4, "advertised routes in order");
    require(tunnel.max_packet_size() >= 1280, "tunnel MTU");

    const auto packet = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7));
    require(co_await tunnel.send(packet) == proxy::ip_send_result::sent, "send a packet");
    const auto answer = co_await tunnel.receive();
    require(answer && *answer == reflect(packet), "the proxy reflected the packet");
    require(user == "alice", "authenticated identity");

    // This end refuses what it may not send: an unassigned source, no route, or outside the scope.
    require(
        co_await tunnel.send(ipv4_packet(v4(192, 0, 2, 3), v4(198, 51, 100, 7))) == proxy::ip_send_result::rejected,
        "unassigned source"
    );
    require(
        co_await tunnel.send(ipv4_packet(v4(192, 0, 2, 2), v4(203, 0, 113, 1))) == proxy::ip_send_result::rejected,
        "no route"
    );
    require(
        co_await tunnel.send(ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7), 6)) == proxy::ip_send_result::rejected,
        "protocol outside the scope"
    );
    std::vector<std::byte> garbage(40, std::byte{0x45});
    require(co_await tunnel.send(garbage) == proxy::ip_send_result::rejected, "malformed packet");
    // Over QUIC DATAGRAM frames the path MTU limits packets; capsules carry any IPv4 packet.
    if (tunnel.max_packet_size() < 65000)
    {
        const std::string big(tunnel.max_packet_size(), 'x');
        require(
            co_await tunnel.send(ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7), 17, big))
                == proxy::ip_send_result::too_big,
            "oversized packet"
        );
    }
    // ICMP is allowed whatever the scope's protocol.
    const std::string echo_request("\x08\x00\xf7\xff\x00\x00\x00\x00", 8);
    require(
        co_await tunnel.send(ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 9), 1, echo_request))
            == proxy::ip_send_result::sent,
        "ICMP inside the scope"
    );
    require((co_await tunnel.receive()).has_value(), "ICMP reflected");

    // Policy: the scope's target is refused, the tunnel limit (1) is reached.
    for (const auto& [scope, status] : std::vector<std::pair<proxy::ip_scope, std::string>>{
             {{"192.0.2.99", {}}, "403"},
             {{"*", {}}, "503"},
         })
    {
        try
        {
            (void)co_await route.connect_ip(scope);
            throw test::failure("CONNECT-IP succeeded instead of returning " + status);
        }
        catch (const std::system_error& error)
        {
            require(std::string_view(error.what()).find(status) != std::string_view::npos, error.what());
        }
    }
    tunnel.close();
}

template <class Serve>
void run_over(std::string_view alpn, Serve serve)
{
    pace::run(
        [&](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto certs = test::certificates();
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {std::string(alpn)};
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            proxy::chain route({"https://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.trust = &trust;
            std::string user;
            http::router routes;
            routes.mount("/.well-known/masque/ip", proxy::connect_ip(reflector(user)));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return serve(listener, security, routes); });
                    co_await exercise_ip(route, user);
                    group.cancel();
                }
            );
        }
    );
}
} // namespace

#ifdef PACE_HAS_HTTP1
TEST_CASE("CONNECT-IP over HTTP/1.1 carries packets in capsules")
{
    run_over(
        "http/1.1",
        [](tcp::listener& listener, const tls::config& security, const http::router& routes)
        { return http1::serve(listener, security, routes); }
    );
}
#endif

#if defined(PACE_HAS_HTTP2)
TEST_CASE("CONNECT-IP over HTTP/2 carries packets in capsules")
{
    run_over(
        "h2",
        [](tcp::listener& listener, const tls::config& security, const http::router& routes)
        { return http2::serve(listener, security, routes); }
    );
}
#endif
#endif // PACE_HAS_TLS

#ifdef PACE_HAS_HTTP3
namespace
{
// Reads until the stream ends or fails. A named coroutine rather than a try block around a co_await inside a coroutine
// lambda, which MSVC cannot compile with a symmetric transfer (C4737).
template <class Stream>
task<void> read_to_end(Stream& stream)
{
    std::array<std::byte, 256> buffer{};
    while (co_await stream.read_some(buffer))
    {
    }
}

http::request connect_ip_request(std::string target)
{
    return http::request{.method = "CONNECT", .target = std::move(target), .connect_protocol = "connect-ip"};
}

// Sends a packet in context 0 of a CONNECT-IP datagram stream.
template <class Datagrams>
task<void> send_packet(Datagrams& raw, std::vector<std::byte> packet)
{
    packet.insert(packet.begin(), std::byte{0});
    require(co_await raw.send(packet), "raw send");
}

// The ICMP code of the next datagram, which must carry an ICMP error in context 0.
template <class Datagrams>
task<int> next_icmp_code(Datagrams& raw)
{
    auto reply = co_await raw.receive();
    require(reply && reply->size() > 22 && (*reply)[0] == std::byte{0}, "ICMP datagram");
    const auto info = proxy::ip_wire::parse_packet(std::span(*reply).subspan(1));
    require(info && info->protocol == 1 && info->icmp_error, "ICMP error packet");
    co_return static_cast<int>((*reply)[22]);
}

// Without authenticate or authorize every request is refused; an invalid scope is a malformed request. Failures come
// back through as_result, and every request is a local: no co_await inside a try block or beside a temporary.
task<void> check_refusals(http3::connection& client)
{
    auto refused = connect_ip_request("/closed/*/*/");
    const auto refused_result = co_await as_result(client.open_datagrams(std::move(refused)));
    CHECK_FALSE(refused_result);
    auto malformed = connect_ip_request("/open/*/300/");
    const auto malformed_result = co_await as_result(client.open_datagrams(std::move(malformed)));
    CHECK_FALSE(malformed_result);
}

// A raw tunnel sends packets the proxy must refuse; it answers with ICMP.
task<void> check_icmp(io_context& io, http3::connection& client, const std::uint64_t& rejected)
{
    auto raw_request = connect_ip_request("/open/198.51.100.0%2F25/17/");
    auto raw = co_await client.open_datagrams(std::move(raw_request));
    auto unassigned = ipv4_packet(v4(203, 0, 113, 9), v4(198, 51, 100, 7));
    co_await send_packet(raw, std::move(unassigned));
    const int source_code = co_await next_icmp_code(raw);
    CHECK(source_code == 13); // source not assigned
    auto unrouted = ipv4_packet(v4(192, 0, 2, 2), v4(192, 0, 2, 200));
    co_await send_packet(raw, std::move(unrouted));
    const int route_code = co_await next_icmp_code(raw);
    CHECK(route_code == 0); // no route
    auto other_target = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 200));
    co_await send_packet(raw, std::move(other_target));
    const int target_code = co_await next_icmp_code(raw);
    CHECK(target_code == 13); // outside the scope's target
    auto other_protocol = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7), 6);
    co_await send_packet(raw, std::move(other_protocol));
    const int protocol_code = co_await next_icmp_code(raw);
    CHECK(protocol_code == 13); // outside the scope's protocol
    // No ICMP answers an ICMP error, a malformed packet, or another context.
    const auto quoted = ipv4_packet(v4(198, 51, 100, 7), v4(192, 0, 2, 3));
    auto icmp = proxy::ip_wire::icmp_error(*proxy::ip_wire::parse_packet(quoted), quoted, v4(203, 0, 113, 1), 0);
    co_await send_packet(raw, std::move(icmp));
    std::vector<std::byte> malformed_packet(30, std::byte{0x45});
    co_await send_packet(raw, std::move(malformed_packet));
    std::vector<std::byte> other_context{std::byte{2}, std::byte{0x45}};
    const bool sent = co_await raw.send(other_context);
    require(sent, "context 2");
    // A valid packet still goes through; the proxy's handler drops nothing else.
    auto valid = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7));
    co_await send_packet(raw, std::move(valid));
    while (rejected < 6)
    {
        co_await io.sleep_for(5ms);
    }
    CHECK(rejected == 6);
    raw.close();
}

// An ADDRESS_REQUEST without entries resets the stream (RFC 9484 section 4.7.2).
task<void> check_capsule_reset(http3::connection& client)
{
    auto tunnel_request = connect_ip_request("/open/*/*/");
    auto bytes = co_await client.open_tunnel(std::move(tunnel_request));
    std::string capsule;
    http::append_varint(capsule, proxy::ip_wire::address_request);
    http::append_varint(capsule, 0);
    co_await bytes.write_all(as_bytes(capsule));
    const auto drained = co_await as_result(read_to_end(bytes));
    CHECK_FALSE(drained);
}
} // namespace

TEST_CASE("CONNECT-IP over HTTP/3 carries packets in QUIC DATAGRAM frames")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            proxy::chain route({"masque://u:p@127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            std::string user;
            http::router routes;
            routes.mount("/.well-known/masque/ip", proxy::connect_ip(reflector(user)));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    co_await exercise_ip(route, user);
                    group.cancel();
                }
            );
        }
    );
}

TEST_CASE("CONNECT-IP proxies drop invalid packets with ICMP, deny by default and reset malformed capsules")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            http::router routes;
            std::uint64_t rejected = 0;
            proxy::connect_ip_options open;
            open.uri = proxy::connect_ip_template("/open/{target}/{ipproto}/");
            open.authorize = [](const proxy::ip_access_request&) { return true; };
            open.handle = [&rejected](proxy::ip_tunnel& tunnel) -> task<void>
            {
                std::vector<proxy::ip_assignment> addresses{{0, prefix("192.0.2.2")}};
                std::vector<proxy::ip_route> advertised{proxy::ip_route::from_prefix(prefix("198.51.100.0/24"))};
                co_await tunnel.assign(std::move(addresses));
                co_await tunnel.advertise(std::move(advertised));
                while (co_await tunnel.receive())
                {
                    rejected = tunnel.rejected_incoming();
                }
            };
            routes.mount("/open", proxy::connect_ip(std::move(open)));
            proxy::connect_ip_options closed;
            closed.uri = proxy::connect_ip_template("/closed/{target}/{ipproto}/");
            closed.handle = [](proxy::ip_tunnel&) -> task<void> { co_return; };
            routes.mount("/closed", proxy::connect_ip(std::move(closed)));
            CHECK_THROWS_AS((void)proxy::connect_ip({}), std::invalid_argument);

            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    const std::string host = "localhost";
                    const auto server = listener.local_endpoint();
                    auto transport = co_await quic::connect(io, config.client, server, host);
                    http3::connection client(std::move(transport), host);
                    // The checks run in named coroutines: MSVC failed this lambda with C4737 (no tail call for a
                    // symmetric transfer) while it held them all.
                    co_await check_refusals(client);
                    co_await check_icmp(io, client, rejected);
                    co_await check_capsule_reset(client);
                    co_await client.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
namespace
{
// The TUN device of the documentation example: PACE creates no network interfaces, so the application supplies one.
// Here two in-memory queues stand in for the kernel.
struct tun_device
{
    channel<std::vector<std::byte>> from_kernel, to_kernel;

    explicit tun_device(io_context& io)
        : from_kernel(io, 16)
        , to_kernel(io, 16)
    {
    }

    task<std::vector<std::byte>> read()
    {
        auto packet = co_await from_kernel.receive();
        if (!packet)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_aborted));
        }
        co_return std::move(*packet);
    }

    task<void> write(std::span<const std::byte> packet)
    {
        (void)to_kernel.try_send(std::vector<std::byte>(packet.begin(), packet.end()));
        co_return;
    }
};

proxy::connect_ip_options tun_proxy(tun_device& tun)
{
    // [doc:connect-ip-tun]
    proxy::connect_ip_options options;
    // Deny by default: only callers with the expected credentials get a tunnel.
    options.authenticate = [](const http::request& request) -> std::optional<std::string>
    {
        if (request.header("Proxy-Authorization") != "Basic dnBuOnNlY3JldA==")
        {
            return std::nullopt;
        }
        return "vpn-user";
    };
    options.handle = [&tun](proxy::ip_tunnel& tunnel) -> task<void>
    {
        // Give the client one address and route a prefix through this proxy.
        std::vector<proxy::ip_assignment> addresses{{0, *proxy::ip_prefix::parse("192.0.2.2")}};
        std::vector<proxy::ip_route> advertised{
            proxy::ip_route::from_prefix(*proxy::ip_prefix::parse("198.51.100.0/24"))
        };
        co_await tunnel.assign(std::move(addresses));
        co_await tunnel.advertise(std::move(advertised));
        // Move packets between the tunnel and the TUN device until either side ends.
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(
                    [&]() -> task<void>
                    {
                        while (auto packet = co_await tunnel.receive())
                        {
                            co_await tun.write(*packet);
                        }
                        group.cancel();
                    }
                );
                for (;;)
                {
                    const auto packet = co_await tun.read();
                    (void)co_await tunnel.send(packet);
                }
            }
        );
    };
    // [doc:end]
    return options;
}
} // namespace

TEST_CASE("CONNECT-IP moves packets between a tunnel and an application TUN device")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            tun_device tun(io);
            http::router routes;
            routes.mount("/.well-known/masque/ip", proxy::connect_ip(tun_proxy(tun)));
            const auto port = std::to_string(listener.local_endpoint().port);
            proxy::chain anonymous({"masque://127.0.0.1:" + port});
            anonymous.quic_trust = &config.client;
            // userinfo "vpn:secret" sends Proxy-Authorization: Basic dnBuOnNlY3JldA==.
            proxy::chain route({"masque://vpn:secret@127.0.0.1:" + port});
            route.quic_trust = &config.client;
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    // Without credentials the proxy answers 407.
                    CHECK_THROWS_AS(co_await anonymous.connect_ip(), std::system_error);
                    auto tunnel = co_await route.connect_ip();
                    while (tunnel.local_addresses().empty() || tunnel.routes().empty())
                    {
                        co_await tunnel.wait_for_configuration();
                    }
                    const auto outbound = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7));
                    CHECK(co_await tunnel.send(outbound) == proxy::ip_send_result::sent);
                    CHECK(co_await tun.to_kernel.receive() == outbound);
                    (void)tun.from_kernel.try_send(reflect(outbound));
                    const auto reflected = reflect(outbound);
                    CHECK(co_await tunnel.receive() == reflected);
                    tunnel.close();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("CONNECT-IP proxies answer 502 for unresolvable targets and end idle tunnels")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            proxy::connect_ip_options idle;
            idle.uri = proxy::connect_ip_template("/idle/{target}/{ipproto}/");
            idle.idle_timeout = 200ms;
            idle.authorize = [](const proxy::ip_access_request&) { return true; };
            bool resolved = false;
            idle.handle = [&resolved](proxy::ip_tunnel& tunnel) -> task<void>
            {
                resolved = tunnel.scope().target == "localhost";
                std::vector<proxy::ip_assignment> addresses{{0, prefix("192.0.2.2")}};
                co_await tunnel.assign(std::move(addresses));
                while (co_await tunnel.receive())
                {
                }
            };
            http::router routes;
            routes.mount("/idle", proxy::connect_ip(std::move(idle)));
            proxy::chain route({"masque://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            route.connect_ip_path = "/idle/{target}/{ipproto}/";
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    try
                    {
                        (void)co_await route.connect_ip({"test.onion", {}});
                        throw test::failure("an unresolvable target was accepted");
                    }
                    catch (const std::system_error& error)
                    {
                        CHECK(std::string_view(error.what()).find("502") != std::string_view::npos);
                    }
                    auto tunnel = co_await route.connect_ip({"localhost", {}});
                    const auto start = std::chrono::steady_clock::now();
                    try
                    {
                        while (co_await tunnel.receive())
                        {
                        }
                    }
                    catch (const std::exception&) // NOLINT(bugprone-empty-catch): the reset of an idle tunnel
                    {
                    }
                    CHECK_FALSE(tunnel.is_open());
                    CHECK(std::chrono::steady_clock::now() - start < 5s);
                    CHECK(resolved);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#ifdef PACE_HAS_HTTP3
namespace
{
std::string capsule_bytes(std::uint64_t type, std::string_view value)
{
    std::string bytes;
    http::append_varint(bytes, type);
    http::append_varint(bytes, value.size());
    bytes.append(value);
    return bytes;
}

std::string packet_capsule(const std::vector<std::byte>& packet)
{
    return capsule_bytes(0, std::string(1, '\0') + std::string(as_string_view(packet)));
}

struct spoof_result
{
    std::size_t accepted = 0;
    std::uint64_t rejected = 0;
};

proxy::connect_ip_options spoof_proxy(std::string path, spoof_result& result, bool approve)
{
    proxy::connect_ip_options options;
    options.uri = proxy::connect_ip_template(path + "/{target}/{ipproto}/");
    options.authorize = [](const proxy::ip_access_request&) { return true; };
    if (approve)
    {
        options.approve_client_routes = [](const std::vector<proxy::ip_route>& routes) { return !routes.empty(); };
        options.approve_client_addresses = [](const std::vector<proxy::ip_assignment>&) { return true; };
    }
    options.handle = [&result](proxy::ip_tunnel& tunnel) -> task<void>
    {
        std::vector<proxy::ip_assignment> addresses{{0, prefix("192.0.2.2")}};
        std::vector<proxy::ip_route> advertised{proxy::ip_route::from_prefix(prefix("198.51.100.0/24"))};
        co_await tunnel.assign(std::move(addresses));
        co_await tunnel.advertise(std::move(advertised));
        while (co_await tunnel.receive())
        {
            ++result.accepted;
            result.rejected = tunnel.rejected_incoming();
        }
    };
    return options;
}
} // namespace

TEST_CASE("CONNECT-IP proxies ignore a client's own assignments and routes unless the application approves them")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            spoof_result strict, approved;
            http::router routes;
            routes.mount("/strict", proxy::connect_ip(spoof_proxy("/strict", strict, false)));
            routes.mount("/approved", proxy::connect_ip(spoof_proxy("/approved", approved, true)));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    auto transport = co_await quic::connect(io, config.client, listener.local_endpoint(), "localhost");
                    http3::connection client(std::move(transport), "localhost");
                    // The client claims every IPv4 address for itself and for the proxy, and a route to everything.
                    proxy::ip_route everything{.version = 4, .start = v4(0, 0, 0, 0), .end = v4(255, 255, 255, 255)};
                    const auto claims = capsule_bytes(
                                            proxy::ip_wire::address_assign,
                                            proxy::ip_wire::encode_assign({{0, prefix("0.0.0.0/0")}})
                                        )
                                        + capsule_bytes(
                                            proxy::ip_wire::route_advertisement,
                                            proxy::ip_wire::encode_routes({everything})
                                        );
                    const auto spoofed = ipv4_packet(v4(203, 0, 113, 9), v4(198, 51, 100, 7));
                    const auto unrouted = ipv4_packet(v4(192, 0, 2, 2), v4(10, 1, 2, 3));
                    const auto valid = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7));
                    for (auto* path : {"/strict/*/*/", "/approved/*/*/"})
                    {
                        auto tunnel = co_await client.open_tunnel(
                            {.method = "CONNECT", .target = path, .connect_protocol = "connect-ip"}
                        );
                        co_await tunnel.write_all(as_bytes(
                            claims + packet_capsule(spoofed) + packet_capsule(unrouted) + packet_capsule(valid)
                        ));
                        auto& result = std::string_view(path).starts_with("/strict") ? strict : approved;
                        while (result.accepted + result.rejected < 3)
                        {
                            co_await io.sleep_for(5ms);
                        }
                        tunnel.close();
                    }
                    // By default the spoofed source and the unrouted destination are refused.
                    CHECK(strict.accepted == 1);
                    CHECK(strict.rejected == 2);
                    // Approved, the client's route covers the spoofed source and its assignment the destination.
                    CHECK(approved.accepted == 3);
                    CHECK(approved.rejected == 0);
                    co_await client.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP3) || (defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS))
namespace
{
// The error a task fails with, or none: a named coroutine rather than CHECK_THROWS around a co_await, which MSVC and
// GCC 13 cannot compile inside a coroutine lambda.
template <class T>
task<std::error_code> failure_of(task<T> work)
{
    auto outcome = co_await as_result(std::move(work));
    co_return outcome ? std::error_code{} : outcome.error();
}

// An ADDRESS_REQUEST capsule without entries: malformed (RFC 9484 section 4.7.2).
std::string empty_address_request()
{
    std::string capsule;
    http::append_varint(capsule, proxy::ip_wire::address_request);
    http::append_varint(capsule, 0);
    return capsule;
}

// A proxy route that accepts a CONNECT-IP tunnel and, at each signal on `ready`, sends an ADDRESS_REQUEST without
// entries.
http::router malformed_capsule_proxy(pace::channel<bool>& ready)
{
    http::router routes;
    routes.mount(
        "/.well-known/masque/ip",
        [&ready](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            http::response head{};
            head.headers.push_back({"Capsule-Protocol", "?1"});
            auto tunnel = co_await writer.accept_tunnel(std::move(head));
            (void)co_await ready.receive();
            const auto invalid = empty_address_request();
            co_await tunnel.write_all(as_bytes(invalid));
            std::array<std::byte, 32> buffer{};
            (void)co_await as_result(tunnel.read_some(buffer));
        }
    );
    return routes;
}

task<void> release_later(io_context& io, pace::channel<bool>& ready)
{
    co_await io.sleep_for(50ms);
    (void)ready.try_send(true);
}

// Every call reports the malformed capsule that ended a tunnel, whether it arrived before the call or during it. Over
// HTTP/3 the connection reads capsules as they arrive (`read_by_connection`); over HTTP/2 the tunnel's own calls do.
task<void> check_malformed_end(io_context& io, proxy::chain& route, pace::channel<bool>& ready, bool read_by_connection)
{
    const auto packet = ipv4_packet(v4(192, 0, 2, 2), v4(198, 51, 100, 7));
    auto late = co_await route.connect_ip();
    CHECK(late.is_open());
    (void)ready.try_send(true);
    if (read_by_connection)
    {
        while (late.is_open())
        {
            co_await io.sleep_for(5ms);
        }
    }
    else
    {
        co_await io.sleep_for(50ms);
    }
    auto first_receive = late.receive();
    const auto first = co_await failure_of(std::move(first_receive));
    CHECK(first == std::errc::protocol_error);
    CHECK_FALSE(late.is_open());
    CHECK(late.max_packet_size() == 0);
    auto second_receive = late.receive();
    const auto second = co_await failure_of(std::move(second_receive));
    CHECK(second == std::errc::protocol_error);
    auto late_wait = late.wait_for_configuration();
    const auto waited = co_await failure_of(std::move(late_wait));
    CHECK(waited == std::errc::protocol_error);
    auto late_send = late.send(packet);
    const auto sent = co_await failure_of(std::move(late_send));
    CHECK(sent == std::errc::connection_aborted);

    // The capsule arrives while receive() waits.
    auto pending = co_await route.connect_ip();
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(release_later(io, ready));
            auto receive = pending.receive();
            const auto during = co_await failure_of(std::move(receive));
            CHECK(during == std::errc::protocol_error);
        }
    );
    auto pending_again = pending.receive();
    const auto again = co_await failure_of(std::move(pending_again));
    CHECK(again == std::errc::protocol_error);

    // The capsule arrives while wait_for_configuration() waits.
    auto configuring = co_await route.connect_ip();
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(release_later(io, ready));
            auto wait = configuring.wait_for_configuration();
            const auto during = co_await failure_of(std::move(wait));
            CHECK(during == std::errc::protocol_error);
        }
    );
    auto configuring_receive = configuring.receive();
    const auto received = co_await failure_of(std::move(configuring_receive));
    CHECK(received == std::errc::protocol_error);
}
} // namespace
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("CONNECT-IP reports a malformed capsule at every call after it, over HTTP/3")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            proxy::chain route({"masque://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            pace::channel<bool> ready(io, 1);
            const auto routes = malformed_capsule_proxy(ready);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    co_await check_malformed_end(io, route, ready, true);
                    group.cancel();
                }
            );
        }
    );
}

namespace
{
task<void> wait_for_cancellation(io_context& io)
{
    co_await io.sleep_for(1min);
}
} // namespace

TEST_CASE("CONNECT-IP proxies report a malformed capsule that arrived before the call")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            proxy::connect_ip_options options;
            options.authorize = [](const proxy::ip_access_request&) { return true; };
            std::error_code received, waited;
            bool closed_first = false, handled = false;
            options.handle = [&](proxy::ip_tunnel& tunnel) -> task<void>
            {
                // The reset of the request stream cancels the handler; shielded, its calls still report why the
                // tunnel ended.
                auto idle = wait_for_cancellation(this_context());
                (void)co_await as_result(std::move(idle));
                closed_first = !tunnel.is_open();
                auto receive = shield(failure_of(tunnel.receive()));
                received = co_await std::move(receive);
                auto wait = shield(failure_of(tunnel.wait_for_configuration()));
                waited = co_await std::move(wait);
                handled = true;
            };
            http::router routes;
            routes.mount("/.well-known/masque/ip", proxy::connect_ip(std::move(options)));
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    auto transport = co_await quic::connect(io, config.client, listener.local_endpoint(), "localhost");
                    http3::connection client(std::move(transport), "localhost");
                    auto request = connect_ip_request("/.well-known/masque/ip/*/*/");
                    auto tunnel = co_await client.open_tunnel(std::move(request));
                    const auto invalid = empty_address_request();
                    co_await tunnel.write_all(as_bytes(invalid));
                    while (!handled)
                    {
                        co_await io.sleep_for(5ms);
                    }
                    CHECK(closed_first);
                    CHECK(received == std::errc::protocol_error);
                    CHECK(waited == std::errc::protocol_error);
                    tunnel.close();
                    co_await client.close_gracefully();
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
TEST_CASE("CONNECT-IP reports a malformed capsule at every call after it, over HTTP/2")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto certs = test::certificates();
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h2"};
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            proxy::chain route({"https://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.trust = &trust;
            pace::channel<bool> ready(io, 1);
            const auto routes = malformed_capsule_proxy(ready);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http2::serve(listener, security, routes); });
                    co_await check_malformed_end(io, route, ready, false);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP3) || (defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS))
namespace
{
// How the proxy of setup_end_proxy() ends a tunnel right after its 2xx response.
enum class setup_end
{
    malformed_capsule,
    oversized_datagram,
    // A malformed capsule, then the end of the tunnel before the client observes capsules: an oversized DATAGRAM
    // capsule in the same write, or the end of the stream.
    malformed_then_oversized,
    malformed_then_finish,
    reset,
    finish
};

// A DATAGRAM capsule longer than any HTTP Datagram.
std::string oversized_datagram_capsule()
{
    std::string bytes;
    http::append_varint(bytes, http::datagram_capsule);
    http::append_varint(bytes, std::uint64_t{1} << 32);
    bytes.append("data");
    return bytes;
}

http::router setup_end_proxy(const setup_end& mode)
{
    http::router routes;
    routes.mount(
        "/.well-known/masque/ip",
        [&mode](http::request, http::body_reader&, http::body_writer& writer) -> task<void>
        {
            const auto how = mode;
            http::response head{};
            head.headers.push_back({"Capsule-Protocol", "?1"});
            auto tunnel = co_await writer.accept_tunnel(std::move(head));
            if (how == setup_end::reset)
            {
                tunnel.close();
                co_return;
            }
            std::string bytes;
            if (how != setup_end::finish && how != setup_end::oversized_datagram)
            {
                bytes = empty_address_request();
            }
            if (how == setup_end::oversized_datagram || how == setup_end::malformed_then_oversized)
            {
                bytes += oversized_datagram_capsule();
            }
            if (!bytes.empty())
            {
                co_await tunnel.write_all(as_bytes(bytes));
            }
            if (how == setup_end::finish || how == setup_end::malformed_then_finish)
            {
                co_await tunnel.shutdown_write();
            }
            std::array<std::byte, 32> buffer{};
            while (true)
            {
                auto read = co_await as_result(tunnel.read_some(buffer));
                if (!read || !read.value())
                {
                    break;
                }
            }
        }
    );
    return routes;
}

// connect_ip() returns a tunnel that ended during its setup, as it does over HTTP/2, rather than failing the MTU check;
// its calls report how it ended and none waits for ever.
task<void> check_setup_ends(proxy::chain& route, setup_end& mode)
{
    for (const auto how :
         {setup_end::malformed_capsule,
          setup_end::oversized_datagram,
          setup_end::malformed_then_oversized,
          setup_end::malformed_then_finish})
    {
        mode = how;
        auto tunnel = co_await route.connect_ip();
        auto receive = tunnel.receive();
        const auto received = co_await failure_of(std::move(receive));
        CHECK(received == std::errc::protocol_error);
        CHECK_FALSE(tunnel.is_open());
        auto wait = tunnel.wait_for_configuration();
        const auto waited = co_await failure_of(std::move(wait));
        CHECK(waited == std::errc::protocol_error);
        tunnel.close();
    }

    mode = setup_end::finish;
    auto finished = co_await route.connect_ip();
    auto finished_receive = finished.receive();
    const auto end = co_await as_result(std::move(finished_receive));
    CHECK((end && !end.value().has_value()));
    auto finished_wait = finished.wait_for_configuration();
    const auto finished_waited = co_await failure_of(std::move(finished_wait));
    CHECK(finished_waited == std::errc::connection_aborted);
    CHECK_FALSE(finished.is_open());
    finished.close();

    // A reset can overtake the response; if it does not, the tunnel it ended still answers every call.
    mode = setup_end::reset;
    auto reset_connect = route.connect_ip();
    auto reset = co_await as_result(std::move(reset_connect));
    if (!reset)
    {
        CHECK(reset.error() != std::errc::message_size);
        co_return;
    }
    auto& reset_tunnel = reset.value();
    auto reset_receive = reset_tunnel.receive();
    const auto reset_end = co_await as_result(std::move(reset_receive));
    CHECK_FALSE((reset_end && reset_end.value().has_value()));
    auto reset_wait = reset_tunnel.wait_for_configuration();
    const auto reset_waited = co_await failure_of(std::move(reset_wait));
    CHECK(reset_waited);
    CHECK_FALSE(reset_tunnel.is_open());
    reset_tunnel.close();
}
} // namespace
#endif

#ifdef PACE_HAS_HTTP3
TEST_CASE("CONNECT-IP over HTTP/3 returns a tunnel that ended right after its response")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            proxy::chain route({"masque://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            setup_end mode = setup_end::finish;
            const auto routes = setup_end_proxy(mode);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    co_await check_setup_ends(route, mode);
                    group.cancel();
                }
            );
        }
    );
}
#endif

#if defined(PACE_HAS_HTTP2) && defined(PACE_HAS_TLS)
TEST_CASE("CONNECT-IP over HTTP/2 returns a tunnel that ended right after its response")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            auto listener = tcp::listen(io, {"127.0.0.1", 0});
            const auto certs = test::certificates();
            tls::config security,
                trust{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
            pace::tls::use_certificate_chain(
                security,
                (certs / "localhost.pem").string(),
                (certs / "localhost-key.pem").string()
            );
            security.alpn = {"h2"};
            pace::tls::load_verify_file(trust, (certs / "ca.pem").string());
            proxy::chain route({"https://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.trust = &trust;
            setup_end mode = setup_end::finish;
            const auto routes = setup_end_proxy(mode);
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http2::serve(listener, security, routes); });
                    co_await check_setup_ends(route, mode);
                    group.cancel();
                }
            );
        }
    );
}
#endif

TEST_CASE("CONNECT-IP capsules refuse IDs that do not fit in a variable-length integer")
{
    namespace wire = proxy::ip_wire;
    const auto limit = std::uint64_t{1} << 62;
    const auto ip = prefix("192.0.2.2");
    const std::vector<proxy::ip_address_request> requested{{limit - 1, ip}};
    CHECK(wire::parse_request(wire::encode_request(requested)) == requested);
    const std::vector<proxy::ip_assignment> assigned{{limit - 1, ip}};
    CHECK(wire::parse_assign(wire::encode_assign(assigned)) == assigned);
    // Truncated to 62 bits, 2^62 would read back as 0 and 2^62 + 1 as 1.
    for (const auto id : {limit, limit + 1})
    {
        CHECK_THROWS_AS(wire::encode_request({{id, ip}}), std::invalid_argument);
        CHECK_THROWS_AS(wire::encode_assign({{id, ip}}), std::invalid_argument);
    }
}

#ifdef PACE_HAS_HTTP3
namespace
{
// Whether `work` throws std::invalid_argument: a named coroutine, as a try block around a co_await inside a coroutine
// lambda does not compile on MSVC.
task<bool> throws_invalid_argument(task<void> work)
{
    try
    {
        co_await std::move(work);
    }
    catch (const std::invalid_argument&)
    {
        co_return true;
    }
    co_return false;
}
} // namespace

TEST_CASE("CONNECT-IP tunnels refuse a whole batch with an ID above 2^62 - 1 and use none of its IDs")
{
    pace::run(
        [](io_context& io) -> task<void>
        {
            quic_configs config;
            quic::listener listener(io, {"127.0.0.1", 0}, config.server);
            proxy::connect_ip_options options;
            options.authorize = [](const proxy::ip_access_request&) { return true; };
            std::vector<proxy::ip_address_request> requested;
            options.handle = [&requested](proxy::ip_tunnel& tunnel) -> task<void>
            {
                while (requested.empty())
                {
                    co_await tunnel.wait_for_configuration();
                    requested = tunnel.take_address_requests();
                }
                while (co_await tunnel.receive())
                {
                }
            };
            http::router routes;
            routes.mount("/.well-known/masque/ip", proxy::connect_ip(std::move(options)));
            proxy::chain route({"masque://127.0.0.1:" + std::to_string(listener.local_endpoint().port)});
            route.quic_trust = &config.client;
            co_await with_task_group(
                {.deadline = deadline::after(10s)},
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn([&] { return http3::serve(listener, routes); });
                    auto tunnel = co_await route.connect_ip();
                    const auto limit = std::uint64_t{1} << 62;
                    const auto any4 = prefix("0.0.0.0/32");
                    const auto any6 = prefix("::/128");
                    // The valid IDs 1 and 2 come before the one out of range: neither may count as used.
                    std::vector<proxy::ip_address_request> first{{1, any4}, {limit, any4}};
                    auto first_call = tunnel.request_addresses(std::move(first));
                    CHECK(co_await throws_invalid_argument(std::move(first_call)));
                    std::vector<proxy::ip_address_request> second{{2, any6}, {limit + 1, any4}};
                    auto second_call = tunnel.request_addresses(std::move(second));
                    CHECK(co_await throws_invalid_argument(std::move(second_call)));
                    std::vector<proxy::ip_assignment> assigned{{0, prefix("192.0.2.9")}, {limit, prefix("192.0.2.2")}};
                    auto assign_call = tunnel.assign(std::move(assigned));
                    CHECK(co_await throws_invalid_argument(std::move(assign_call)));
                    CHECK(tunnel.peer_addresses().empty());

                    std::vector<proxy::ip_address_request> valid{{1, any4}, {2, any6}, {limit - 1, any4}};
                    const auto expected = valid;
                    co_await tunnel.request_addresses(std::move(valid));
                    while (requested.empty())
                    {
                        co_await io.sleep_for(5ms);
                    }
                    CHECK(requested == expected);
                    tunnel.close();
                    group.cancel();
                }
            );
        }
    );
}
#endif
