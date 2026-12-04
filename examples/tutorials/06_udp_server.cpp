#include <pace/net.hpp>

#include <iostream>

pace::task<void> serve()
{
    auto socket = pace::udp::bind({"127.0.0.1", 9091});
    for (;;)
    {
        auto packet = co_await socket.receive();
        if (!packet.truncated)
        {
            co_await socket.send(packet.data, packet.sender);
        }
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
