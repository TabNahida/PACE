#include <pace/net.hpp>

#include <iostream>

int main()
{
    try
    {
        auto packet = pace::udp::exchange({"127.0.0.1", 9091}, pace::as_bytes("Hello, UDP!"));
        if (packet.truncated)
        {
            throw std::runtime_error("UDP reply truncated");
        }
        std::cout << pace::as_string_view(packet.data) << '\n';
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
