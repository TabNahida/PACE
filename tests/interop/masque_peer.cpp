#include <pace/http3.hpp>
#include <pace/proxy.hpp>
#include <pace/runtime/run.hpp>

#include <charconv>
#include <filesystem>
#include <iostream>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
constexpr std::string_view payload = "masque interoperability";

proxy::address target_address(std::string_view value)
{
    constexpr std::string_view loopback = "127.0.0.1:";
    if (!value.starts_with(loopback))
    {
        throw std::invalid_argument("interop target must be on IPv4 loopback");
    }
    value.remove_prefix(loopback.size());
    std::uint16_t port{};
    const auto end = value.data() + value.size();
    const auto converted = std::from_chars(value.data(), end, port);
    if (!port || converted.ec != std::errc{} || converted.ptr != end)
    {
        throw std::invalid_argument("invalid interop target port");
    }
    return {"127.0.0.1", port};
}

task<void> server(io_context& io, std::filesystem::path certs, proxy::address target)
{
    tls::config config;
    config.alpn = {"h3"};
    config.identity = pace::crypto::credentials::from_pem_files(
        (certs / "localhost.pem").string(),
        (certs / "localhost-key.pem").string()
    );
    auto listener = quic::listen(io, {"127.0.0.1", 0}, config);
    proxy::connect_udp_options options;
    options.authorize = [target = std::move(target)](const proxy::access_request& req)
    { return proxy::access_decision{.allow = req.target == target}; };
    std::cout << listener.local_endpoint().port << std::endl;
    co_await http3::serve(listener, proxy::connect_udp(std::move(options)));
}

task<void> client(std::filesystem::path certs, std::string authority, proxy::address target)
{
    tls::config config;
    config.alpn = {"h3"};
    config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file((certs / "ca.pem").string());
    proxy::chain route({"masque://" + authority});
    route.quic_trust = &config;
    auto tunnel = co_await route.associate(target);
    if (!tunnel.uses_quic_datagrams())
    {
        throw std::runtime_error("interop expected QUIC DATAGRAM");
    }
    for (unsigned attempt = 0; attempt < 4; ++attempt)
    {
        (void)co_await tunnel.send_to(as_bytes(payload), target);
        try
        {
            const auto response = co_await with_deadline(deadline::after(250ms), tunnel.receive_from());
            if (as_string_view(response.data) != payload)
            {
                throw std::runtime_error("unexpected UDP echo");
            }
            co_return;
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::timed_out)
            {
                throw;
            }
        }
    }
    throw std::runtime_error("no DATAGRAM echo after four sends");
}
} // namespace

int main(int argc, const char* argv[])
{
    try
    {
        if (argc == 4 && std::string_view(argv[1]) == "server")
        {
            pace::run([&](pace::io_context& io) { return server(io, argv[2], target_address(argv[3])); });
        }
        else if (argc == 5 && std::string_view(argv[1]) == "client")
        {
            pace::run(
                [&](pace::io_context&)
                {
                    return pace::with_deadline(
                        pace::deadline::after(5s),
                        client(argv[2], argv[3], target_address(argv[4]))
                    );
                }
            );
        }
        else
        {
            throw std::invalid_argument("usage: pace_masque_peer (server CERTS TARGET | client CERTS PROXY TARGET)");
        }
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
