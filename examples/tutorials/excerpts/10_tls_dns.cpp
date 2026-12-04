// The excerpts of tutorial chapter 10 (docs/tutorial/10-tls-and-dns.md), compiled by scripts/check_snippets.py.
#include <pace/dns.hpp>
#include <pace/runtime.hpp>
#include <pace/tls.hpp>

#include <iostream>

void configure_trust()
{
    // [doc:tutorial-tls-config]
    pace::tls::config server_config, client_config;
    pace::tls::use_certificate_chain(server_config, "tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    pace::tls::load_verify_file(client_config, "tests/certs/ca.pem");
    server_config.alpn = {"pace-demo"};
    client_config.alpn = {"pace-demo"};
    // [doc:end]
}

pace::task<void> server(pace::tcp::stream accepted_tcp_stream, const pace::tls::config& server_config)
{
    // [doc:tutorial-tls-accept]
    auto connection = co_await pace::tls::accept(std::move(accepted_tcp_stream), server_config);
    co_await pace::write(connection, "Hello over verified TLS!\n");
    co_await connection.close_gracefully();
    // [doc:end]
}

pace::task<void> client(pace::tcp::endpoint endpoint, const pace::tls::config& client_config)
{
    // [doc:tutorial-tls-connect]
    auto connection = co_await pace::tls::connect(endpoint, "localhost", {.tls = &client_config});
    auto message = co_await pace::read_exact(connection, 25);
    std::cout << pace::as_string_view(message);
    co_await connection.close_gracefully();
    // [doc:end]
}

pace::task<void> dns_over_tls()
{
    // [doc:tutorial-dns-over-tls]
    pace::dns::resolver resolver(
        pace::this_context(),
        {.servers = {"192.0.2.53"}, .upstream = pace::dns::dns_over_tls("resolver.example")}
    );
    auto result = co_await resolver.resolve("service.example.", pace::dns::family::ipv4);
    // [doc:end]
    (void)result;
}
