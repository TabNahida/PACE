#include <pace/runtime.hpp>
#include <pace/webtransport.hpp>

#include <array>
#include <iostream>
#include <string>

pace::task<void> talk()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    auto session = co_await pace::webtransport::connect("https://127.0.0.1:9095/echo", {.tls = &trust});

    auto stream = co_await session.open_stream();
    co_await stream.write_all(pace::as_bytes("Hello over WebTransport"));
    stream.finish_write();
    std::string reply;
    std::array<std::byte, 1024> buffer{};
    while (const auto count = co_await stream.read_some(buffer))
    {
        reply += pace::as_string_view(std::span(buffer).first(count));
    }
    std::cout << reply << '\n';

    (void)co_await session.send_datagram(pace::as_bytes("ping"));
    if (const auto datagram = co_await session.receive_datagram())
    {
        std::cout << "datagram: " << pace::as_string_view(*datagram) << '\n';
    }
    co_await session.close(0, "bye");
    (void)co_await session.closed();
}

int main()
{
    try
    {
        pace::run(talk);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
