#include <pace/runtime.hpp>
#include <pace/websocket.hpp>

#include <iostream>

pace::task<void> serve()
{
    auto listener = pace::tcp::listen({"127.0.0.1", 9092});
    std::vector<std::string> protocols{"echo"};
    auto socket = co_await pace::websocket::accept(
        co_await listener.accept(),
        std::move(protocols),
        [](const auto& request) { return request.target == "/echo"; }
    );
    while (auto message = co_await socket.receive())
    {
        co_await socket.send(std::move(*message));
    }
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
