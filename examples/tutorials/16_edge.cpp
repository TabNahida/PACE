#include <pace/pace.hpp>

using namespace pace;

task<void> connect_local(http::request request, http::body_reader&, http::body_writer& writer)
{
    proxy::access_request access{request.connection->peer.value(), {}, proxy::command::connect, {"127.0.0.1", 9000}};
    if (access.source.address != "127.0.0.1" || request.target != "127.0.0.1:9000")
    {
        co_await writer.start(http::text("", 403), 0);
        co_return;
    }

    auto origin = co_await tcp::connect(tcp::endpoint{access.target.host, access.target.port});
    auto tunnel = co_await writer.accept_tunnel();
    (void)co_await relay(tunnel, origin, {.idle_timeout = std::chrono::seconds(30)});
}

int main()
{
    run(
        [](io_context& io) -> task<void>
        {
            http::router api, events, edge, forward;
            api.mount("/", gateway::reverse_proxy("/", {"http://127.0.0.1:9000"}));
            events.mount("/socket", gateway::reverse_proxy("/socket", {"http://127.0.0.1:9092"}));
            edge.host("api.example.test", std::move(api));
            edge.host("*.events.example.test", std::move(events));
            edge.get("/", [] { return http::text("No virtual host matched\n", 404); });
            forward.add("CONNECT", "/", connect_local);

            tcp::listener gateway(
                io,
                {"127.0.0.1", 8080},
                {.proxy_protocol = tcp::proxy_protocol_options{{"127.0.0.1/32"}}}
            );
            tcp::listener connect_proxy(io, {"127.0.0.1", 8081});
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(http1::serve(gateway, edge));
                    (void)group.spawn(http1::serve(connect_proxy, forward));
                    co_await group.join();
                }
            );
        }
    );
}
