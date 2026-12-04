// The excerpts of tutorial chapter 13 (docs/tutorial/13-quic-and-http3.md), compiled by scripts/check_snippets.py.
// [doc:tutorial-quic-shared-port]
#include <pace/quic/custom_policies.hpp>
#include <pace/runtime.hpp>

#include <algorithm>
#include <array>
#include <span>

struct shared_udp : pace::quic::default_policies
{
    using packet_io = pace::quic::io::injected;
};

pace::task<void> serve_shared(pace::io_context& io, const pace::tls::config& server_config)
{
    auto port = pace::udp::bind(io, {"127.0.0.1", 9094});
    pace::quic::basic_listener<shared_udp> listener(io, server_config, pace::quic::io::injected::share(port));

    std::array<std::byte, 65536> bytes{};
    for (;;)
    {
        auto packet = co_await port.receive_from(bytes);
        if (packet.truncated)
        {
            continue;
        }
        auto payload = std::span(bytes).first(packet.size);
        if (std::ranges::equal(payload, pace::as_bytes("plain echo")))
        {
            co_await port.send_to(payload, packet.sender);
        }
        else
        {
            listener.inject(payload, packet.sender);
        }
    }
}

// [doc:end]

#include <pace/http.hpp>
#include <pace/http3.hpp>
#include <pace/quic.hpp>

#include <iostream>
#include <string>

void configure(pace::io_context& io)
{
    // [doc:tutorial-quic-config]
    pace::tls::config server_config, client_config;
    server_config.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    client_config.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    server_config.alpn = {"pace-demo"};
    client_config.alpn = {"pace-demo"};
    auto listener = pace::quic::listen(io, {"127.0.0.1", 0}, server_config);
    // [doc:end]
}

pace::task<void> client(const pace::tls::config& client_config, pace::udp::endpoint endpoint)
{
    // [doc:tutorial-quic-client]
    auto connection = co_await pace::quic::connect(client_config, endpoint, "localhost");
    auto stream = co_await connection.open_stream();
    co_await pace::write(stream, "hello");
    stream.finish_write();
    // [doc:end]
}

pace::task<void> server(pace::quic::listener& listener)
{
    auto connection = co_await listener.accept();
    auto stream = co_await connection.accept_stream();
    // [doc:tutorial-quic-server]
    std::array<char, 64> bytes{};
    std::string request;
    while (auto count = co_await stream.read_some(pace::as_writable_bytes(bytes)))
    {
        request.append(bytes.data(), count);
    }
    co_await stream.write_all(pace::as_bytes("Hello over verified QUIC!\n"));
    stream.finish_write();
    // [doc:end]
}

void serve_http3(pace::io_context& io, pace::quic::listener& listener)
{
    // [doc:tutorial-http3-serve]
    pace::http::router app;
    app.get("/health", [](pace::http::request) { return pace::http::response{.body = "ok"}; });
    io.spawn(pace::http3::serve(listener, app));
    // [doc:end]
}

pace::task<void> http3_client(const pace::tls::config& client_config, pace::udp::endpoint endpoint)
{
    // [doc:tutorial-http3-client]
    auto connection = co_await pace::quic::connect(client_config, endpoint, "localhost");
    const auto reply = co_await pace::http3::async_get(std::move(connection), "localhost", "/health");
    std::cout << reply.status << " " << reply.body << '\n';
    // [doc:end]
}
