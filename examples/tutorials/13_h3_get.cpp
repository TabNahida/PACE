#include <pace/http3.hpp>

#include <iostream>

int main()
{
    auto reply = pace::http3::get("https://127.0.0.1:9443/health");
    std::cout << reply.status << " " << reply.body;
}
