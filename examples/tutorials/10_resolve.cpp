#include <pace/dns.hpp>
#include <pace/runtime.hpp>

#include <iostream>

int main()
{
    try
    {
        pace::run(
            []() -> pace::task<void>
            {
                const auto result = co_await pace::dns::async_resolve("127.0.0.1");
                for (const auto& address : result.addresses)
                {
                    std::cout << address.text << '\n';
                }
            }
        );
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
