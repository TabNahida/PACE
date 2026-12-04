#include <pace/net.hpp>

#include <iostream>

int main()
{
    try
    {
        auto reply = pace::tcp::exchange({"127.0.0.1", 9090}, pace::as_bytes("ping"), 4);
        std::cout << pace::as_string_view(reply) << '\n';
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
