#include <pace/net.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<void> echo(pace::tcp::stream socket)
{
    try
    {
        auto message = co_await pace::read_exact(socket, 4);
        co_await pace::write(socket, std::move(message));
    }
    catch (const std::system_error& error)
    {
        std::cerr << "connection: " << error.what() << '\n';
    }
}

pace::task<void> serve()
{
    auto listener = pace::tcp::listen({"127.0.0.1", 9090});
    for (;;)
    {
        pace::this_context().spawn(echo(co_await listener.accept()));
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
