#include <pace/http1.hpp>
#include <pace/http_client.hpp>

#include <iostream>
#include <stdexcept>
#include <string>

// The server is HTTP/1 on purpose: it answers with chunked framing and a trailer.
pace::task<pace::http::response> hello(pace::http::request request)
{
    pace::http::response result;
    result.body = "Hello from " + request.target + "\n";
    result.chunked = true;
    result.trailers.push_back({"X-Example", "complete"});
    co_return result;
}

pace::task<void> use_http(pace::io_context& io, pace::tcp::endpoint endpoint)
{
    // The unified client reads the origin from the URL and keeps the connection for its next request there.
    pace::http::client client(io);
    const auto url = "http://" + endpoint.address + ":" + std::to_string(endpoint.port) + "/PACE";
    const auto response = co_await client.get(url);
    if (response.status != 200 || response.body != "Hello from /PACE\n" || response.trailers.size() != 1)
    {
        throw std::runtime_error("HTTP client response mismatch");
    }
    std::cout << response.body;
    client.close();
    io.stop();
}

int main()
{
    try
    {
        pace::io_context io;
        pace::tcp::listener listener(io, {"127.0.0.1", 0});
        io.spawn(pace::http1::serve(listener, hello));
        io.spawn(use_http(io, listener.local_endpoint()));
        io.run();
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
