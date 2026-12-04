// Linux: SSL_CERT_FILE names a bundle that does not exist, so the platform has no trust roots.
// Exercises CA verification when only application roots are available.
#include <pace/tls/stream.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace
{
// Before any context loads the shared platform roots.
const bool without_platform_roots = ::setenv("SSL_CERT_FILE", "/nonexistent/pace-trust-roots.pem", 1) == 0;

using pace::test::require;

struct finished
{
    pace::io_context& io;
    unsigned count = 0;

    void arrive()
    {
        if (++count == 2)
        {
            io.stop();
        }
    }
};

template <class Stream>
pace::task<void> read_exact(Stream& stream, std::span<char> bytes)
{
    while (!bytes.empty())
    {
        const auto count = co_await stream.read_some(pace::as_writable_bytes(bytes));
        require(count != 0, "early EOF in trust failure regression");
        bytes = bytes.subspan(count);
    }
}

pace::task<void> server(
    pace::tcp::listener& listener,
    const pace::tls::config& configuration,
    bool starttls,
    bool should_accept,
    finished& done
)
{
    auto transport = co_await listener.accept();
    if (starttls)
    {
        std::array<char, 10> command{};
        co_await read_exact(transport, command);
        require(std::string_view(command.data(), command.size()) == "STARTTLS\r\n", "bad STARTTLS command");
        co_await transport.write_all(pace::as_bytes("220 ready\r\n"));
    }
    pace::tls::stream stream(std::move(transport), configuration);
    bool accepted = false;
    try
    {
        co_await stream.handshake();
        accepted = true;
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::protocol_error && !stream.is_open(), "unexpected server failure");
    }
    require(accepted == should_accept, "unexpected server trust decision");
    if (accepted)
    {
        co_await stream.write_all(pace::as_bytes("verified"));
        co_await stream.close_gracefully();
    }
    done.arrive();
}

pace::task<void> client(
    pace::io_context& io,
    pace::tcp::endpoint endpoint,
    std::filesystem::path fixtures,
    std::string ca,
    std::string name,
    bool starttls,
    bool should_accept,
    finished& done
)
{
    pace::tcp::stream transport(io);
    if (starttls)
    {
        co_await transport.connect(endpoint);
        co_await transport.write_all(pace::as_bytes("STARTTLS\r\n"));
        std::array<char, 11> ready{};
        co_await read_exact(transport, ready);
        require(std::string_view(ready.data(), ready.size()) == "220 ready\r\n", "bad STARTTLS reply");
    }
    auto stream = [&]
    {
        pace::tls::config config{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
        if (!ca.empty())
        {
            std::ifstream input(fixtures / ca, std::ios::binary);
            require(static_cast<bool>(input), "missing trust regression fixture");
            const std::string pem{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            pace::tls::load_verify_pem(config, pem);
        }
        return pace::tls::stream(std::move(transport), config, pace::tls::role::client);
    }(); // Config and PEM have both been destroyed before the handshake.
    bool accepted = false;
    try
    {
        if (starttls)
        {
            co_await stream.handshake(name);
        }
        else
        {
            co_await stream.connect(endpoint, name);
        }
        accepted = true;
    }
    catch (const std::system_error& error)
    {
        require(error.code() == std::errc::protocol_error && !stream.is_open(), "unexpected client failure");
    }
    require(accepted == should_accept, "application trust bypassed chain/hostname verification");
    if (accepted)
    {
        std::array<char, 8> bytes{};
        co_await read_exact(stream, bytes);
        require(std::string_view(bytes.data(), bytes.size()) == "verified", "wrong authenticated payload");
        co_await stream.close_gracefully();
    }
    done.arrive();
}

void run_case(
    const std::filesystem::path& fixtures,
    bool starttls,
    std::string ca,
    std::string name,
    bool should_accept
)
{
    CAPTURE(ca);
    CAPTURE(name);
    CAPTURE(should_accept);
    pace::io_context io;
    pace::tls::config config;
    pace::tls::use_certificate_chain(
        config,
        (fixtures / "localhost.pem").string(),
        (fixtures / "localhost-key.pem").string()
    );
    pace::tcp::listener listener(io, {"127.0.0.1", 0});
    finished done{io};
    io.spawn(server(listener, config, starttls, should_accept, done));
    io.spawn(client(io, listener.local_endpoint(), fixtures, ca, name, starttls, should_accept, done));
    io.run();
    require(done.count == 2, "trust failure regression did not finish both peers");
}

std::filesystem::path fixtures()
{
    return pace::test::certificates();
}
} // namespace

TEST_CASE("system trust fails when the platform has no trust roots")
{
    require(without_platform_roots, "SSL_CERT_FILE override");
    bool failed = false;
    try
    {
        (void)pace::crypto::trust_store::system_default();
    }
    catch (const std::system_error&)
    {
        failed = true;
    }
    require(failed, "system trust loaded roots from a missing bundle");
}

TEST_CASE("application trust still verifies chain and host name without platform roots")
{
    // Consulting the platform roots would throw, so these handshakes prove that they were not used.
    for (bool starttls : {false, true})
    {
        CAPTURE(starttls);
        run_case(fixtures(), starttls, "ca.pem", "localhost", true);
        run_case(fixtures(), starttls, "ca.pem", "wrong.example", false);
        run_case(fixtures(), starttls, "sni-ca.pem", "localhost", false);
        run_case(fixtures(), starttls, "", "localhost", false);
    }
}
