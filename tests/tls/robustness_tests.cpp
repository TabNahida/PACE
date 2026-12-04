// How PACE TLS bounds what an unauthenticated or misbehaving peer can make it hold, compute or accept: hello size
// limits, ECH after HelloRetryRequest, discarded early data and message consistency.
#include <pace/tls/session.hpp>
#include "crypto/hex.hpp"
#include "support/pace_test.hpp"
#include "tls/handshake_fields.hpp"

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

config client_config()
{
    auto trust = std::make_shared<trust_store>(trust_roots::none);
    trust->add_root(certificates_from_pem(fixture("ca.pem")).front());
    config result;
    result.trust = std::move(trust);
    return result;
}

config server_config()
{
    auto key = fixture("localhost-key.pem");
    config result;
    result.identity = std::make_shared<credentials>(
        certificates_from_pem(fixture("localhost.pem")),
        bytes(reinterpret_cast<const std::byte*>(key.data()), key.size())
    );
    return result;
}

// The alert a call fails with, or nothing when it succeeds.
template <class Call>
std::optional<alert_description> alert_of(Call call)
{
    try
    {
        call();
    }
    catch (const wire::protocol_error& error)
    {
        return error.description;
    }
    return std::nullopt;
}

// A ClientHello's parts, with its cipher suites and extensions in order.
struct parsed_hello
{
    buffer random;     // legacy_version and random.
    buffer session_id; // With its length.
    std::vector<std::uint16_t> suites;
    buffer compression; // With its length.
    std::vector<std::pair<std::uint16_t, buffer>> extensions;

    explicit parsed_hello(bytes message)
    {
        wire::reader frame(message);
        REQUIRE(frame.integer(1) == 1);
        wire::reader body(frame.vector(3));
        frame.end();
        random = wire::copy(body.take(2 + 32));
        wire::vector(session_id, 1, body.vector(1));
        wire::reader list(body.vector(2));
        while (!list.empty())
        {
            suites.push_back(static_cast<std::uint16_t>(list.integer(2)));
        }
        wire::vector(compression, 1, body.vector(1));
        wire::reader entries(body.vector(2));
        body.end();
        while (!entries.empty())
        {
            const auto type = static_cast<std::uint16_t>(entries.integer(2));
            extensions.emplace_back(type, wire::copy(entries.vector(2)));
        }
    }

    buffer* find(std::uint16_t type)
    {
        for (auto& [id, value] : extensions)
        {
            if (id == type)
            {
                return &value;
            }
        }
        return nullptr;
    }

    // Inserts before pre_shared_key, which must stay last.
    void insert(std::uint16_t type, buffer value)
    {
        auto at = extensions.end();
        if (!extensions.empty() && extensions.back().first == 41)
        {
            --at;
        }
        extensions.emplace(at, type, std::move(value));
    }

    [[nodiscard]] buffer message() const
    {
        buffer body = random;
        wire::append(body, session_id);
        buffer list;
        for (auto suite : suites)
        {
            wire::integer(list, 2, suite);
        }
        wire::vector(body, 2, list);
        wire::append(body, compression);
        list.clear();
        for (const auto& [type, value] : extensions)
        {
            wire::extension(list, type, value);
        }
        wire::vector(body, 2, list);
        return wire::framed(1, body);
    }
};

// Plaintext handshake records carrying `message`.
buffer plaintext_records(bytes message)
{
    buffer result;
    while (!message.empty())
    {
        const auto piece = message.first(std::min<std::size_t>(message.size(), 16384));
        wire::append(result, pace::test::bytes_of(22, 3, 1));
        wire::vector(result, 2, piece);
        message = message.subspan(piece.size());
    }
    return result;
}

// `hello` grown to exactly `size` bytes with unknown cipher suites and extensions, which a server ignores.
buffer padded_hello(bytes hello, std::size_t size)
{
    parsed_hello parsed(hello);
    auto need = size - hello.size();
    REQUIRE(need >= 8);
    const auto suites = std::min<std::size_t>((need - 8) / 2, 32767 - parsed.suites.size());
    parsed.suites.insert(parsed.suites.end(), suites, std::uint16_t{0xfefe});
    need -= 2 * suites;
    for (std::uint16_t type = 0x7a00; need > 0; ++type)
    {
        const auto take = need <= 60004 ? need : (need - 60004 >= 4 ? 60004 : need - 4);
        parsed.insert(type, buffer(take - 4));
        need -= take;
    }
    auto result = parsed.message();
    REQUIRE(result.size() == size);
    return result;
}
} // namespace

TEST_CASE("TLS caps a ClientHello and a ServerHello at 128 KiB on the session and engine paths")
{
    // A session rejects an oversized hello as soon as its header arrives, before buffering the body.
    auto header = pace::test::bytes_of(22, 3, 1, 0, 8, 1, 2, 0, 1);
    header.resize(5 + 8);
    auto server = session::server(server_config());
    CHECK(alert_of([&] { (void)server.receive(header); }).has_value());
    auto client = session::client(client_config(), "localhost");
    (void)client.start();
    header[2] = std::byte{3}; // A client takes only TLS 1.2 record versions from the server.
    header[5] = std::byte{2};
    CHECK(alert_of([&] { (void)client.receive(header); }).has_value());

    // A well-formed ClientHello just over the cap fails on both paths; one at the cap is still served.
    auto small = client_config();
    small.groups = {named_group::x25519}; // Room for padding: a hello's suites and extensions take 64 KiB each.
    auto engine_client = handshake13::client(small, "localhost");
    const auto hello = engine_client.start().data;
    for (const std::size_t size : {std::size_t{128} * 1024 + 1, std::size_t{128} * 1024})
    {
        CAPTURE(size);
        const auto large = padded_hello(hello, size);
        auto engine = handshake13::server(server_config());
        auto tcp = session::server(server_config());
        if (size > std::size_t{128} * 1024)
        {
            CHECK(alert_of([&] { (void)engine.receive(encryption_level::initial, large); }).has_value());
            CHECK(alert_of([&] { (void)tcp.receive(plaintext_records(large)); }).has_value());
        }
        else
        {
            CHECK_FALSE(engine.receive(encryption_level::initial, large).empty());
            CHECK_FALSE(tcp.receive(plaintext_records(large)).outbound.empty());
        }
    }
}

TEST_CASE("a TLS server decrypts an ECH ClientHello once and still opens the second one after HRR")
{
    std::array<std::byte, 32> secret{};
    random_bytes(secret);
    const ech_keys keys{std::make_shared<ech_key>(7, "public.example", 64, secret)};
    auto cc = client_config();
    cc.ech_configs = ech_config_list(keys);
    for (bool retry : {false, true})
    {
        CAPTURE(retry);
        auto sc = server_config();
        sc.decryption_keys = keys;
        if (retry)
        {
            sc.groups = {named_group::p256}; // The client's first key shares are X25519 and the hybrid group.
        }
        auto client = session::client(cc, "localhost");
        auto server = session::server(sc);
        auto flight = client.start();
        for (int i = 0; i < 5 && !flight.empty(); ++i)
        {
            flight = client.receive(server.receive(flight).outbound).outbound;
        }
        CHECK(client.connected());
        CHECK(server.connected());
        CHECK(client.ech_accepted());
    }
}
