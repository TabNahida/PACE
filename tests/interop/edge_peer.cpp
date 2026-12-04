#include <pace/gateway.hpp>
#include <pace/http1.hpp>
#include <pace/http2.hpp>
#include <pace/net.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/run.hpp>

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
constexpr std::string_view rpc_path = "/grpc.testing.TestService/FullDuplexCall";
const std::string empty_message(5, '\0');

task<void> serve_rpc(http::request request, http::body_reader& reader, http::body_writer& writer)
{
    if (request.header("content-type") != "application/grpc")
    {
        throw std::runtime_error("unexpected gRPC request type");
    }
    http::response response;
    response.content_type = "application/grpc";
    co_await writer.start(std::move(response));
    std::size_t pending = 0;
    while (true)
    {
        const auto bytes = co_await reader.read();
        if (bytes.empty())
        {
            break;
        }
        if (bytes.find_first_not_of('\0') != std::string::npos)
        {
            throw std::runtime_error("expected empty protobuf messages");
        }
        pending += bytes.size();
        while (pending >= empty_message.size())
        {
            pending -= empty_message.size();
            co_await writer.write(empty_message);
        }
    }
    if (pending)
    {
        throw std::runtime_error("truncated gRPC frame");
    }
    http::header_map trailers{{"grpc-status", "0"}};
    co_await writer.finish(std::move(trailers));
}

task<void> call_rpc(io_context& io, std::uint16_t port)
{
    tcp::endpoint address{"127.0.0.1", port};
    http2::connection client(co_await tcp::connect(address), "127.0.0.1:" + std::to_string(port));
    unsigned sent = 0, received = 0;
    channel<bool> next(io, 1);
    http2::request_stream stream{
        [&]() -> task<std::string>
        {
            if (sent)
            {
                (void)co_await next.receive();
            }
            co_return sent++ < 3 ? empty_message : std::string{};
        },
        [&](const http::response& head, http::body_reader& reader) -> task<void>
        {
            if (head.status != 200 || head.content_type != "application/grpc")
            {
                throw std::runtime_error("unexpected gRPC response head");
            }
            std::size_t pending = 0;
            while (true)
            {
                const auto bytes = co_await reader.read();
                if (bytes.empty())
                {
                    break;
                }
                if (bytes.find_first_not_of('\0') != std::string::npos)
                {
                    throw std::runtime_error("expected empty protobuf messages");
                }
                pending += bytes.size();
                if (pending == empty_message.size())
                {
                    ++received;
                    pending = 0;
                    (void)next.try_send(true);
                }
                if (pending > empty_message.size())
                {
                    throw std::runtime_error("multiple gRPC responses without a request");
                }
            }
        },
        {}
    };
    http::request request{
        .method = "POST",
        .target = std::string(rpc_path),
        .version = {},
        .headers = {{"Content-Type", "application/grpc"}, {"TE", "trailers"}},
        .body = {}
    };
    const auto result = co_await client.request(std::move(request), std::move(stream));
    if (received != 3 || result.trailers.get("grpc-status") != "0")
    {
        throw std::runtime_error("unexpected gRPC responses or trailers");
    }
    co_await client.close_gracefully();
}

task<void> serve(io_context& io, std::string_view mode, std::uint16_t upstream)
{
    tcp::listen_options options;
    if (mode == "proxy-receiver")
    {
        options.proxy_protocol.emplace().trusted_sources = {"127.0.0.0/8"};
    }
    tcp::listener listener(io, {"127.0.0.1", 0}, options);
    std::cout << listener.local_endpoint().port << std::endl;
    http::router routes;
    if (mode == "grpc-server")
    {
        routes.post(std::string(rpc_path), serve_rpc);
        co_await http2::serve(listener, routes);
    }
    else if (mode == "proxy-receiver")
    {
        routes.get(
            "/",
            [](http::request request)
            {
                const auto& peer = request.connection->peer.value();
                return http::text(peer.address + ":" + std::to_string(peer.port));
            }
        );
        co_await http1::serve(listener, routes);
    }
    else
    {
        const auto format = mode == "proxy-send-v1" ? proxy_protocol::version::v1 : proxy_protocol::version::v2;
        routes.mount(
            "/",
            gateway::reverse_proxy(
                "/",
                {"http://127.0.0.1:" + std::to_string(upstream)},
                {.upstream_proxy_protocol = format}
            )
        );
        co_await http1::serve(listener, routes);
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string_view mode = argc >= 2 ? argv[1] : "";
        const auto port = static_cast<std::uint16_t>(argc == 3 ? std::stoi(argv[2]) : 0);
        if (mode == "grpc-client" && port != 0)
        {
            pace::run([&](pace::io_context& io) { return with_deadline(deadline::after(5s), call_rpc(io, port)); });
        }
        else if (
            mode == "grpc-server" || mode == "proxy-receiver"
            || ((mode == "proxy-send-v1" || mode == "proxy-send-v2") && port != 0)
        )
        {
            pace::run([&](pace::io_context& io) { return serve(io, mode, port); });
        }
        else
        {
            throw std::invalid_argument("unknown edge interop mode or missing port");
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
