#include <pace/http1.hpp>
#include <pace/proxy.hpp>

int main()
{
    pace::proxy::chain route({"socks5h://127.0.0.1:1080"});
    auto response = pace::http1::get("http://127.0.0.1:8080/", {}, {}, {.proxy = &route});
    return response.status == 200 ? 0 : 1;
}
