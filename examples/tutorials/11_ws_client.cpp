#include <pace/runtime.hpp>
#include <pace/websocket.hpp>

#include <iostream>

pace::task<void> exchange()
{
    std::vector<std::string> protocols{"echo"};
    auto socket =
        co_await pace::websocket::connect({"127.0.0.1", 9092}, "localhost:9092", "/echo", std::move(protocols));
    co_await socket.send_text("Hello from PACE");
    const auto reply = co_await socket.receive();
    const auto* text = reply ? std::get_if<std::string>(&reply->payload) : nullptr;
    if (text == nullptr || *text != "Hello from PACE")
    {
        throw std::runtime_error("WebSocket echo mismatch");
    }
    std::cout << *text << '\n';
    if (!co_await socket.close_gracefully())
    {
        throw std::runtime_error("WebSocket close timed out");
    }
}

int main()
{
    try
    {
        pace::run(exchange);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
