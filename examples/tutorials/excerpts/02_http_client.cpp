// The excerpts of tutorial chapter 2 (docs/tutorial/02-http-client.md), compiled by scripts/check_snippets.py.
// [doc:tutorial-http-client-reuse]
#include <pace/http_client.hpp>

pace::task<void> read_pages(pace::io_context& io, std::string origin)
{
    pace::http::client client(io);
    auto first = co_await client.get(origin + "/first");
    auto second = co_await client.get(origin + "/second");
}

// [doc:end]

#include <pace/net.hpp>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <utility>

void send_a_body()
{
    // [doc:tutorial-http-client-post]
    auto reply = pace::http::post("http://127.0.0.1:8080/echo", "hello", "text/plain");
    // [doc:end]
    std::cout << reply.status << " " << reply.body;
}

void choose_a_timeout()
{
    // [doc:tutorial-http-client-timeout]
    auto reply = pace::http::get("http://127.0.0.1:8080/health", {.timeout = std::chrono::seconds(2)});
    // [doc:end]
    std::cout << reply.status << " " << reply.body;
}

void use_another_method()
{
    // [doc:tutorial-http-client-fetch]
    pace::http::request request;
    request.method = "HEAD";
    auto reply = pace::http::fetch("http://127.0.0.1:8080/health", std::move(request));
    // [doc:end]
    std::cout << reply.status << " " << reply.body;
}

void reach_https()
{
    // [doc:tutorial-http-client-https]
    auto reply = pace::http::get("https://example.com/");
    // [doc:end]
    std::cout << reply.status << " " << reply.body;
}

void exchange_tcp()
{
    // [doc:tutorial-http-client-tcp]
    auto reply = pace::tcp::exchange({"127.0.0.1", 9090}, pace::as_bytes("ping"), 4);
    // [doc:end]
    std::cout << pace::as_string_view(reply);
}

void exchange_udp()
{
    // [doc:tutorial-http-client-udp]
    auto packet = pace::udp::exchange({"127.0.0.1", 9091}, pace::as_bytes("hello"));
    if (packet.truncated)
    {
        throw std::runtime_error("UDP reply truncated");
    }
    // [doc:end]
    std::cout << pace::as_string_view(packet.data);
}

void move_to_async()
{
    // [doc:tutorial-http-client-async]
    pace::run(
        []() -> pace::task<void>
        {
            auto reply = co_await pace::http::async_get("http://127.0.0.1:8080/health");
            std::cout << reply.body;
        }
    );
    // [doc:end]
}

// [doc:tutorial-http-client-stream]
#include <pace/http1.hpp>

#include <iostream>

pace::task<void> download(pace::http1::connection& connection)
{
    pace::http::request_stream flow;
    flow.receive = [](const pace::http::response&, pace::http::body_reader& reader) -> pace::task<void>
    {
        for (auto part = co_await reader.read(); !part.empty(); part = co_await reader.read())
        {
            std::cout << part;
        }
    };
    pace::http::request get{.method = "GET", .target = "/", .headers = {{"Host", "localhost"}}};
    auto reply = co_await connection.request(std::move(get), std::move(flow));
    std::cout << "HTTP " << reply.status << '\n';
}

// [doc:end]
