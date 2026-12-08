#include <pace/http3.hpp>
#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

#include <array>
#include <iostream>

// Echo the client's first stream and first datagram, then wait for the client to close the session.
pace::task<void> echo(pace::webtransport::session& session)
{
    auto stream = co_await session.accept_stream();
    std::array<std::byte, 1024> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        co_await stream.write_all(std::span(buffer).first(count));
    }
    stream.finish_write();
    if (const auto datagram = co_await session.receive_datagram())
    {
        (void)co_await session.send_datagram(*datagram);
    }
    const auto how = co_await session.closed();
    std::cout << "session closed with code " << how.code << ": " << how.message << '\n';
}

pace::task<void> serve()
{
    pace::tls::config security;
    security.identity =
        pace::crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
    security.alpn = {"h3"};
    auto listener = pace::quic::listen({"127.0.0.1", 9095}, security);
    pace::http::router routes;
    routes.add("CONNECT", "/echo", pace::webtransport::accept_handler(echo));
    pace::http3::server_options options;
    options.webtransport = true;
    co_await pace::http3::serve_connection(co_await listener.accept(), routes, options);
}

int main()
{
    try
    {
        pace::run(serve);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
