#include <pace/http_client.hpp>
#include <pace/proxy.hpp>

int main()
{
    return pace::run(
        [](pace::io_context& io) -> pace::task<int>
        {
            pace::proxy::chain route({"socks5h://127.0.0.1:1080"});
            pace::http::client client(io, {.proxy = route});
            auto response = co_await client.get("http://127.0.0.1:8080/");
            co_return response.status == 200 ? 0 : 1;
        }
    );
}
