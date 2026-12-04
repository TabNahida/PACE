#include <pace/proxy.hpp>

int main()
{
    pace::run(
        [](pace::io_context& io) -> pace::task<void>
        {
            auto listener = pace::tcp::listen(io, {"127.0.0.1", 1080});
            pace::proxy::server_options options;
            options.authorize = [](const pace::proxy::access_request& req)
            {
                return pace::proxy::access_decision{
                    .allow = req.cmd == pace::proxy::command::connect
                             && req.target == pace::proxy::address{"127.0.0.1", 8080}
                };
            };
            co_await pace::proxy::serve(listener, std::move(options));
        }
    );
}
