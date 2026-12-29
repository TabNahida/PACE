// TLS 1.3 post-handshake client authentication (RFC 8446 section 4.6.2): the extension, the exchange in both
// roles, its limits (TLS 1.3 over TCP, never HTTP/2) and the alerts for malformed or forged answers.
#include <pace/net/tcp.hpp>
#include <pace/tls/session.hpp>
#include <pace/tls/stream.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/handshake_fields.hpp"
#include "tls/record.hpp"

#include <fstream>
#include <iterator>
#include <optional>
#include <string>

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
using namespace pace::tls;
using wire::alert_description;

std::string fixture(const char* name)
{
    std::ifstream in(pace::test::certificates() / name, std::ios::binary);
    REQUIRE(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}

std::shared_ptr<const credentials> load_credentials(const std::string& chain, const std::string& key_file)
{
    const auto key = fixture(key_file.c_str());
    return std::make_shared<credentials>(
        certificates_from_pem(fixture(chain.c_str())),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
}

std::shared_ptr<const credentials> client_identity()
{
    const auto key = fixture("client-ecdsa-key.pem");
    const auto pem = fixture("client-ecdsa.pem") + fixture("client-ca.pem");
    return std::make_shared<credentials>(
        certificates_from_pem(pem),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
}

// A client that offers post-handshake authentication with the ECDSA client certificate.
config client_config()
{
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("ca.pem")).front());
    config result;
    result.trust = std::move(trust);
    result.identity = client_identity();
    result.post_handshake_auth = true;
    result.alpn = {"http/1.1"};
    result.tls13_ciphers = {cipher::aes_128_gcm};
    return result;
}

// A server that may request client certificates issued by the client CA.
config server_config()
{
    config result;
    result.identity = load_credentials("localhost.pem", "localhost-key.pem");
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("client-ca.pem")).front());
    result.trust = std::move(trust);
    result.post_handshake_auth = true;
    result.alpn = {"http/1.1"};
    result.tls13_ciphers = {cipher::aes_128_gcm};
    return result;
}

template <class Call>
std::optional<alert_description> alert_of(Call call)
{
    try
    {
        call();
    }
    catch (const alert_error& error)
    {
        return error.description();
    }
    return std::nullopt;
}

buffer joined(bytes first, bytes second)
{
    buffer result(first.begin(), first.end());
    result.insert(result.end(), second.begin(), second.end());
    return result;
}

// A connected pair and both application traffic secrets from the key logs, so that a test can forge records.
struct connected_pair
{
    buffer client_secret, server_secret;
    session client, server;

    explicit connected_pair(config cc = client_config(), config sc = server_config())
        : client(session::client(logging(std::move(cc), "CLIENT_TRAFFIC_SECRET_0 ", client_secret), "localhost"))
        , server(session::server(logging(std::move(sc), "SERVER_TRAFFIC_SECRET_0 ", server_secret)))
    {
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        REQUIRE(client.connected());
        REQUIRE(server.connected());
    }

    connected_pair(const connected_pair&) = delete;
    connected_pair& operator=(const connected_pair&) = delete;

private:
    static config logging(config settings, std::string_view label, buffer& secret)
    {
        settings.key_log = [label, &secret](std::string_view line)
        {
            if (line.starts_with(label))
            {
                secret = pace::test::hex(line.substr(line.rfind(' ') + 1));
            }
        };
        return settings;
    }
};

// Handshake records protected with a peer's traffic secret, as that peer would send them from sequence number 0.
struct forger
{
    record_protection protection;

    explicit forger(bytes secret)
        : protection(record_protection::tls13(cipher::aes_128_gcm, direction::encrypt, secret))
    {
    }

    buffer handshake(std::uint8_t type, bytes body)
    {
        return protection.seal(content_type::handshake, wire::framed(type, body));
    }
};

// The Certificate body of an answer with `context` and a DER chain.
buffer certificate_body(bytes context, const certificate_chain& chain)
{
    buffer entries;
    for (const auto& certificate : chain)
    {
        wire::vector(entries, 3, certificate);
        wire::vector(entries, 2, {});
    }
    buffer body;
    wire::vector(body, 1, context);
    wire::vector(body, 3, entries);
    return body;
}

// The context of a PACE server's first post-handshake request.
buffer first_context()
{
    return pace::test::bytes_of(0, 0, 0, 0, 0, 0, 0, 1);
}

// The extension types of a ClientHello handshake message.
std::vector<std::uint16_t> hello_extensions(bytes message)
{
    wire::reader frame(message);
    REQUIRE(frame.integer(1) == 1);
    wire::reader body(frame.vector(3));
    body.take(2 + 32);
    body.vector(1);
    body.vector(2);
    body.vector(1);
    wire::reader extensions(body.vector(2));
    std::vector<std::uint16_t> result;
    while (!extensions.empty())
    {
        result.push_back(static_cast<std::uint16_t>(extensions.integer(2)));
        extensions.vector(2);
    }
    return result;
}

bool offers_post_handshake_auth(bytes message)
{
    const auto types = hello_extensions(message);
    return std::ranges::find(types, std::uint16_t{49}) != types.end();
}
} // namespace

TEST_CASE("post-handshake authentication verifies a client certificate requested after the handshake")
{
    auto cc = client_config();
    auto sc = server_config();
    sc.tickets = std::make_shared<ticket_keys>();
    unsigned tickets = 0;
    cc.on_ticket = [&](auto) { ++tickets; };
    unsigned requests = 0;
    const auto identity = cc.identity;
    cc.identity.reset();
    cc.select_client_identity = [&](const client_certificate_request& request)
    {
        ++requests;
        CHECK(request.authorities.empty());
        CHECK(request.certificate_types.empty());
        CHECK(std::ranges::find(request.signature_algorithms, 0x0403) != request.signature_algorithms.end());
        CHECK_FALSE(request.signature_algorithms_cert.empty());
        return identity;
    };
    connected_pair pair(cc, sc);
    auto& client = pair.client;
    auto& server = pair.server;
    CHECK(tickets > 0);
    CHECK(requests == 0);
    CHECK(server.post_handshake_auth_available());
    CHECK_FALSE(server.client_certificate_pending());
    CHECK(server.peer_certificates().empty());
    CHECK_FALSE(server.peer_verified());

    const auto request = server.request_client_certificate();
    CHECK(server.client_certificate_pending());
    CHECK_FALSE(server.post_handshake_auth_available());
    CHECK_THROWS_AS((void)server.request_client_certificate(), std::logic_error);
    // The server keeps writing while it waits, and the client sends data before its answer.
    const auto ping = pace::test::bytes_of(1, 2, 3);
    const auto data = client.write(ping);
    auto answer = client.receive(joined(request, server.write(ping)));
    CHECK(requests == 1);
    CHECK(answer.application == ping);
    auto received = server.receive(joined(data, answer.outbound));
    CHECK(received.application == ping);
    CHECK(received.outbound.empty());
    CHECK_FALSE(server.client_certificate_pending());
    CHECK(server.peer_verified());
    CHECK(server.peer_certificates() == identity->chain());
    const auto parameters = server.negotiated();
    CHECK(parameters.has_value());
    CHECK_FALSE(parameters.value_or(negotiated_parameters{}).peer_signature); // Only the initial handshake is reported.
    CHECK(server.post_handshake_auth_available());

    // A second exchange uses a new context, and a KeyUpdate in each direction before it changes the secret that
    // finishes it.
    CHECK(client.receive(server.key_update(true)).outbound.empty());
    const auto second = server.request_client_certificate();
    auto client_update = client.key_update(false);
    answer = client.receive(second);
    CHECK(requests == 2);
    received = server.receive(joined(client_update, answer.outbound));
    CHECK_FALSE(server.client_certificate_pending());
    CHECK(server.peer_certificates() == identity->chain());
    CHECK(server.receive(client.write(ping)).application == ping);
    CHECK(client.receive(server.write(ping)).application == ping);
}

TEST_CASE("a client without a certificate declines post-handshake authentication")
{
    auto cc = client_config();
    cc.identity.reset();
    {
        connected_pair pair(cc);
        const auto answer = pair.client.receive(pair.server.request_client_certificate()).outbound;
        CHECK_FALSE(answer.empty());
        CHECK(pair.server.receive(answer).outbound.empty());
        CHECK_FALSE(pair.server.client_certificate_pending());
        CHECK(pair.server.peer_certificates().empty());
        CHECK_FALSE(pair.server.peer_verified());
    }
    {
        connected_pair pair(cc);
        const auto answer =
            pair.client.receive(pair.server.request_client_certificate(client_authentication::require)).outbound;
        CHECK(alert_of([&] { (void)pair.server.receive(answer); }) == alert_description::certificate_required);
        CHECK_FALSE(pair.server.take_pending_alert().empty());
    }
    {
        // The latest answer counts: a declined request replaces an earlier certificate.
        bool send = true;
        cc = client_config();
        const auto identity = cc.identity;
        cc.select_client_identity = [&](const auto&) { return send ? identity : nullptr; };
        connected_pair pair(cc);
        (void)pair.server.receive(pair.client.receive(pair.server.request_client_certificate()).outbound);
        REQUIRE(pair.server.peer_verified());
        send = false;
        (void)pair.server.receive(pair.client.receive(pair.server.request_client_certificate()).outbound);
        CHECK_FALSE(pair.server.peer_verified());
        CHECK(pair.server.peer_certificates().empty());
    }
}

TEST_CASE("post-handshake authentication needs both sides, TLS 1.3 over TCP and a protocol other than h2")
{
    auto available = [](config cc, config sc)
    {
        connected_pair pair(std::move(cc), std::move(sc));
        const bool result = pair.server.post_handshake_auth_available();
        if (!result)
        {
            CHECK_THROWS_AS((void)pair.server.request_client_certificate(), std::logic_error);
        }
        CHECK_FALSE(pair.client.post_handshake_auth_available());
        return result;
    };
    CHECK(available(client_config(), server_config()));
    auto cc = client_config();
    cc.post_handshake_auth = false;
    CHECK_FALSE(available(cc, server_config()));
    auto sc = server_config();
    sc.post_handshake_auth = false;
    CHECK_FALSE(available(client_config(), sc));
    cc = client_config();
    sc = server_config();
    cc.alpn = sc.alpn = {"h2"};
    CHECK_FALSE(available(cc, sc));
    cc.alpn = {"h2", "http/1.1"};
    sc.alpn = {"http/1.1"};
    CHECK(available(cc, sc));

    // TLS 1.2 has no post-handshake authentication.
    cc = client_config();
    sc = server_config();
    cc.tls13_ciphers.clear();
    sc.tls13_ciphers.clear();
    cc.version = sc.version = protocol_version::tls12;
    {
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        REQUIRE(server.connected());
        CHECK_FALSE(server.post_handshake_auth_available());
        CHECK_THROWS_AS((void)server.request_client_certificate(), std::logic_error);
    }

    // A request needs a policy that can ask, and the server a way to verify what it receives.
    {
        connected_pair pair;
        CHECK_THROWS_AS(
            (void)pair.server.request_client_certificate(client_authentication::none),
            std::invalid_argument
        );
        CHECK(pair.server.post_handshake_auth_available());
        CHECK_THROWS_AS((void)pair.client.request_client_certificate(), std::logic_error);
    }
    sc = server_config();
    sc.trust.reset();
    CHECK_THROWS_AS((void)session::server(sc), std::invalid_argument);
    sc.insecure_skip_verify = true;
    CHECK_NOTHROW((void)session::server(sc));

    // After close_notify in either direction there is nothing left to authenticate.
    {
        connected_pair pair;
        (void)pair.server.receive(pair.client.close_notify());
        CHECK_FALSE(pair.server.post_handshake_auth_available());
        CHECK_THROWS_AS((void)pair.server.request_client_certificate(), std::logic_error);
    }
}

TEST_CASE("only a TCP client with post_handshake_auth offers the extension")
{
    auto cc = client_config();
    CHECK(offers_post_handshake_auth(handshake13::client(cc, "localhost").start().data));
    cc.post_handshake_auth = false;
    CHECK_FALSE(offers_post_handshake_auth(handshake13::client(cc, "localhost").start().data));
    // RFC 9001 section 4.4: QUIC has no post-handshake authentication.
    cc = client_config();
    cc.alpn = {"h3"};
    CHECK_FALSE(offers_post_handshake_auth(handshake13::client(cc, "localhost", {}).start().data));

    // A ClientHello template positions the extension. With the flag it must be empty; without it, the template's
    // entry is sent as given, as in 1.0, and the client declines every request.
    auto layout = *fingerprints::firefox();
    // This build may not decode the codecs the browser offers.
    std::erase_if(
        layout.extensions,
        [](const auto& entry) { return entry.type == extension_type::compress_certificate; }
    );
    cc = client_config();
    cc.alpn = {"h2", "http/1.1"};
    cc.fingerprint = std::make_shared<client_hello_template>(layout);
    CHECK_THROWS_AS((void)handshake13::client(cc, "localhost"), std::invalid_argument);
    layout.extensions.insert(layout.extensions.begin(), {.type = extension_type::post_handshake_auth});
    cc.fingerprint = std::make_shared<client_hello_template>(layout);
    CHECK(offers_post_handshake_auth(handshake13::client(cc, "localhost").start().data));
    cc.post_handshake_auth = false;
    CHECK(offers_post_handshake_auth(handshake13::client(cc, "localhost").start().data));
    layout.extensions.front().data = pace::test::bytes_of(0);
    cc.fingerprint = std::make_shared<client_hello_template>(layout);
    CHECK(offers_post_handshake_auth(handshake13::client(cc, "localhost").start().data));
    cc.post_handshake_auth = true;
    CHECK_THROWS_AS((void)handshake13::client(cc, "localhost"), std::invalid_argument);
}

TEST_CASE("a template that lists post_handshake_auth without the flag declines every request")
{
    auto layout = *fingerprints::firefox();
    std::erase_if(
        layout.extensions,
        [](const auto& entry) { return entry.type == extension_type::compress_certificate; }
    );
    layout.extensions.insert(layout.extensions.begin(), {.type = extension_type::post_handshake_auth});
    auto cc = client_config();
    cc.alpn = {"h2", "http/1.1"};
    cc.post_handshake_auth = false;
    cc.fingerprint = std::make_shared<client_hello_template>(layout);
    unsigned selections = 0;
    cc.select_client_identity = [&](const auto&)
    {
        ++selections;
        return client_identity();
    };
    auto sc = server_config();
    sc.alpn = {"http/1.1"};
    connected_pair pair(cc, sc);
    REQUIRE(pair.server.post_handshake_auth_available());
    const auto answer = pair.client.receive(pair.server.request_client_certificate()).outbound;
    CHECK(pair.server.receive(answer).outbound.empty());
    CHECK_FALSE(pair.server.client_certificate_pending());
    CHECK(pair.server.peer_certificates().empty());
    CHECK(selections == 0);
}

TEST_CASE("under insecure_skip_verify a certificate is accepted but not reported as verified")
{
    auto sc = server_config();
    sc.trust.reset();
    sc.insecure_skip_verify = true;
    connected_pair pair(client_config(), sc);
    (void)pair.server.receive(pair.client.receive(pair.server.request_client_certificate()).outbound);
    CHECK(pair.server.peer_certificates() == client_identity()->chain());
    CHECK_FALSE(pair.server.peer_verified());
    // The stream returns true here: the policy accepted the certificate. See the stream test below.
}

TEST_CASE("a server rejects malformed or forged post-handshake authentication answers")
{
    const auto chain = client_identity()->chain();
    auto request = [](connected_pair& pair)
    {
        (void)pair.server.request_client_certificate();
        return forger(pair.client_secret);
    };
    // A context the server did not send.
    {
        connected_pair pair;
        auto client = request(pair);
        const auto record = client.handshake(11, certificate_body(pace::test::bytes_of(9), chain));
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::illegal_parameter);
    }
    // CertificateVerify or Finished before the Certificate.
    for (std::uint8_t type : {15, 20})
    {
        connected_pair pair;
        auto client = request(pair);
        const auto record = client.handshake(type, pace::test::bytes_of(4, 3, 0, 0));
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::unexpected_message);
    }
    // A chain the server does not trust.
    {
        connected_pair pair;
        auto client = request(pair);
        const auto server_chain = load_credentials("localhost.pem", "localhost-key.pem")->chain();
        const auto record = client.handshake(11, certificate_body(first_context(), server_chain));
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::bad_certificate);
        CHECK(pair.server.peer_certificates().empty());
    }
    // A signature that does not verify, and a scheme the server did not offer.
    for (std::uint16_t scheme : {0x0403, 0x0201})
    {
        connected_pair pair;
        auto client = request(pair);
        auto records = client.handshake(11, certificate_body(first_context(), chain));
        CHECK_NOTHROW((void)pair.server.receive(records));
        CHECK(pair.server.client_certificate_pending());
        buffer verify;
        wire::integer(verify, 2, scheme);
        wire::vector(verify, 2, buffer(72, std::byte{1}));
        records = client.handshake(15, verify);
        CHECK(
            alert_of([&] { (void)pair.server.receive(records); })
            == (scheme == 0x0403 ? alert_description::decrypt_error : alert_description::illegal_parameter)
        );
        CHECK(pair.server.peer_certificates().empty());
    }
    // A Finished that does not match the transcript.
    {
        connected_pair pair;
        auto client = request(pair);
        auto records = client.handshake(11, certificate_body(first_context(), {}));
        wire::append(records, client.handshake(20, buffer(32)));
        CHECK(alert_of([&] { (void)pair.server.receive(records); }) == alert_description::decrypt_error);
    }
    // RFC 8446 section 4.6.2: no KeyUpdate between the Certificate and the Finished.
    {
        connected_pair pair;
        auto client = request(pair);
        auto records = client.handshake(11, certificate_body(first_context(), chain));
        wire::append(records, client.handshake(24, pace::test::bytes_of(0)));
        CHECK(alert_of([&] { (void)pair.server.receive(records); }) == alert_description::unexpected_message);
    }
    // An answer nobody asked for.
    {
        connected_pair pair;
        forger client(pair.client_secret);
        const auto record = client.handshake(11, certificate_body({}, {}));
        CHECK(alert_of([&] { (void)pair.server.receive(record); }) == alert_description::unexpected_message);
    }
}

TEST_CASE("a server buffers a client Certificate above 128 KiB only after a post-handshake CertificateRequest")
{
    // A Certificate header that claims 200 KiB, and a few body bytes.
    const auto large = pace::test::bytes_of(11, 0x03, 0x20, 0x00, 0, 0, 0, 0);
    {
        connected_pair pair;
        (void)pair.server.request_client_certificate();
        forger client(pair.client_secret);
        CHECK_NOTHROW((void)pair.server.receive(client.protection.seal(content_type::handshake, large)));
        CHECK(pair.server.client_certificate_pending());
    }
    {
        connected_pair pair;
        forger client(pair.client_secret);
        CHECK(
            alert_of([&] { (void)pair.server.receive(client.protection.seal(content_type::handshake, large)); })
            == alert_description::decode_error
        );
    }
}

TEST_CASE("a client answers post-handshake CertificateRequests only when it offered and not on HTTP/2")
{
    buffer request_body;
    wire::vector(request_body, 1, pace::test::bytes_of(7, 7));
    buffer algorithms;
    wire::integer(algorithms, 2, 0x0403);
    buffer list;
    wire::vector(list, 2, algorithms);
    buffer extensions;
    wire::extension(extensions, 13, list);
    wire::vector(request_body, 2, extensions);

    auto cc = client_config();
    auto sc = server_config();
    cc.post_handshake_auth = false;
    {
        connected_pair pair(cc, sc);
        const auto record = forger(pair.server_secret).handshake(13, request_body);
        CHECK(alert_of([&] { (void)pair.client.receive(record); }) == alert_description::unexpected_message);
    }
    cc = client_config();
    cc.alpn = sc.alpn = {"h2"};
    {
        connected_pair pair(cc, sc);
        const auto record = forger(pair.server_secret).handshake(13, request_body);
        CHECK(alert_of([&] { (void)pair.client.receive(record); }) == alert_description::unexpected_message);
    }
    cc.alpn = sc.alpn = {"http/1.1"};
    {
        // A request without signature_algorithms is missing_extension.
        connected_pair pair(cc, sc);
        buffer bare;
        wire::vector(bare, 1, {});
        wire::vector(bare, 2, {});
        const auto record = forger(pair.server_secret).handshake(13, bare);
        CHECK(alert_of([&] { (void)pair.client.receive(record); }) == alert_description::missing_extension);
    }
    {
        // A valid request with its own context gets Certificate, CertificateVerify and Finished in records.
        connected_pair pair(cc, sc);
        const auto answer = pair.client.receive(forger(pair.server_secret).handshake(13, request_body)).outbound;
        CHECK(answer.size() > 3 * (5 + 16));
        CHECK(pair.client.connected());
    }
}

TEST_CASE("records that arrive during a stream's request stay records for read_record and block detach")
{
    pace::io_context io;
    auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
    auto server = [&]() -> pace::task<void>
    {
        auto sc = server_config();
        sc.trust.reset();
        sc.insecure_skip_verify = true;
        stream secure(co_await listener.accept(), std::move(sc));
        co_await secure.handshake();
        // The client wrote "one" and "two" as two records before it read the request.
        pace::test::require(co_await secure.request_client_certificate(), "accepted under insecure_skip_verify");
        pace::test::require(!secure.peer_verified(), "not verified under insecure_skip_verify");
        bool refused = false;
        try
        {
            (void)co_await secure.detach();
        }
        catch (const std::logic_error&)
        {
            refused = true;
        }
        pace::test::require(refused, "detach with held records");
        auto first = co_await secure.read_record();
        auto second = co_await secure.read_record();
        pace::test::require(first && pace::as_string_view(*first) == "one", "first held record");
        pace::test::require(second && pace::as_string_view(*second) == "two", "second held record");
        co_await pace::write(secure, "ok");
        auto [socket, unread] = co_await secure.detach();
        pace::test::require(unread.empty(), "nothing left after the held records");
        socket.close();
    };
    auto client = [&]() -> pace::task<void>
    {
        auto secure = co_await pace::tls::connect(io, client_config(), listener.local_endpoint(), "localhost");
        co_await pace::write(secure, "one");
        co_await pace::write(secure, "two");
        auto reply = co_await pace::read_exact(secure, 2);
        pace::test::require(pace::as_string_view(reply) == "ok", "reply after the held records");
        io.stop();
    };
    io.spawn(server());
    io.spawn(client());
    io.run();
}

TEST_CASE("a TLS stream server requests a client certificate after reading a request")
{
    for (bool present : {true, false})
    {
        CAPTURE(present);
        pace::io_context io;
        auto listener = pace::tcp::listen(io, {"127.0.0.1", 0});
        auto server = [&]() -> pace::task<void>
        {
            stream secure(co_await listener.accept(), server_config());
            co_await secure.handshake();
            pace::test::require(secure.post_handshake_auth_available(), "client offered PHA");
            auto request = co_await pace::read_exact(secure, 14);
            pace::test::require(pace::as_string_view(request) == "GET /secret\r\n\r", "request");
            const bool verified = co_await secure.request_client_certificate();
            pace::test::require(verified == present, "PHA result");
            pace::test::require(secure.peer_verified() == present, "peer_verified after PHA");
            // The byte the client wrote before its answer is still readable.
            auto rest = co_await pace::read_exact(secure, 1);
            pace::test::require(pace::as_string_view(rest) == "\n", "data before the answer");
            co_await pace::write(secure, verified ? "200" : "403");
            co_await secure.close_gracefully();
        };
        auto client = [&]() -> pace::task<void>
        {
            auto cc = client_config();
            if (!present)
            {
                cc.identity.reset();
            }
            auto secure = co_await pace::tls::connect(io, std::move(cc), listener.local_endpoint(), "localhost");
            co_await pace::write(secure, "GET /secret\r\n\r");
            co_await pace::write(secure, "\n");
            auto status = co_await pace::read_exact(secure, 3);
            pace::test::require(pace::as_string_view(status) == (present ? "200" : "403"), "response");
            std::array<std::byte, 1> eof{};
            pace::test::require(co_await secure.read_some(eof) == 0, "close_notify");
            io.stop();
        };
        io.spawn(server());
        io.spawn(client());
        io.run();
    }
}
