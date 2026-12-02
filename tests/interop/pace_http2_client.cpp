#include <pace/http2.hpp>

#include <chrono>
#include <exception>
#include <iostream>

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        std::cerr << "usage: pace_http2_client <url> <expected body without newline>\n";
        return 2;
    }
    try
    {
        const auto response = pace::http2::get(argv[1], {.timeout = std::chrono::seconds(5)});
        if (response.status != 200 || response.version != "HTTP/2" || response.body != std::string(argv[2]) + '\n')
        {
            std::cerr << response.version << ' ' << response.status << ": " << response.body << '\n';
            return 1;
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
