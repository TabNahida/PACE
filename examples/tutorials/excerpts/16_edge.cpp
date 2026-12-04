// The excerpts of tutorial chapter 16 (docs/tutorial/16-edge-gateway.md), compiled by scripts/check_snippets.py.
#include <pace/pace.hpp>

using namespace pace;

void stream_rpc()
{
    // [doc:tutorial-edge-h2-upstream]
    http::router api;
    api.mount("/rpc", gateway::reverse_proxy("/rpc", {"h2://127.0.0.1:9443"}));
    // [doc:end]
}

task<void> serve(tcp::listener& gateway, http::router& edge)
{
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            // [doc:tutorial-edge-socks]
            proxy::server_options socks;
            socks.authorize = [](const proxy::access_request& request)
            {
                return proxy::access_decision{
                    .allow = request.cmd == proxy::command::connect && request.target.host == "127.0.0.1"
                };
            };
            (void)group.spawn(gateway::serve_gateway(gateway, edge, {}, socks));
            // [doc:end]
            co_await group.join();
        }
    );
}
