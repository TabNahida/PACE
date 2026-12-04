#include <pace/http/router.hpp>
#include <pace/http3.hpp>
#include <pace/runtime/task_group.hpp>

#include <filesystem>

namespace
{
using namespace std::chrono_literals;

struct configuration
{
    pace::tls::config server;
    pace::tls::config client;

    configuration()
    {
        const auto cert = std::filesystem::path(__FILE__).parent_path().parent_path() / "certs";
        server.identity = pace::crypto::credentials::from_pem_files(
            (cert / "localhost.pem").string(),
            (cert / "localhost-key.pem").string()
        );
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((cert / "ca.pem").string());
        server.alpn = {"h3"};
        client.alpn = {"h3"};
    }
};

pace::task<void> exercise(pace::quic::listener& listener, const configuration& configs, std::string_view input)
{
    try
    {
        co_await pace::with_task_group(
            {.deadline = pace::deadline::after(500ms)},
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(
                    [&]() -> pace::task<void>
                    {
                        auto conn = co_await listener.accept();
                        pace::http3::limits bounds;
                        bounds.max_body_bytes = 16384;
                        bounds.max_header_bytes = 4096;
                        auto handle = pace::http::make_handler([](pace::http::request request)
                                                               { return pace::http::text(std::move(request.body)); });
                        co_await pace::http3::serve_connection(std::move(conn), std::move(handle), {.bounds = bounds});
                    }
                );
                auto peer = co_await pace::quic::connect(
                    listener.context(),
                    configs.client,
                    listener.local_endpoint(),
                    "localhost",
                    {.handshake_timeout = 250ms}
                );
                std::vector<pace::quic::stream> streams;
                for (unsigned kind = 0; kind < 4 && !input.empty(); ++kind)
                {
                    const auto length = kind == 3 ? input.size() : static_cast<unsigned char>(input.front());
                    if (kind != 3)
                    {
                        input.remove_prefix(1);
                    }
                    auto data = input.substr(0, length);
                    input.remove_prefix(data.size());
                    if (data.empty())
                    {
                        continue;
                    }
                    auto stream = co_await peer.open_stream(
                        kind == 3 ? pace::quic::stream_type::bidirectional : pace::quic::stream_type::unidirectional
                    );
                    co_await stream.write_all(pace::as_bytes(data));
                    if (kind == 3)
                    {
                        stream.finish_write();
                    }
                    streams.push_back(std::move(stream));
                }
                for (auto& stream : streams)
                {
                    co_await stream.drain();
                }
                co_await listener.context().yield();
                peer.close();
                group.cancel();
            }
        );
    }
    catch (const pace::http::protocol_error&)
    {
    }
    catch (const std::system_error&)
    {
    }
    listener.context().stop();
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (!size || size > 32768)
    {
        return 0;
    }
    static const configuration configs;
    pace::io_context io;
    pace::quic::listener listener(io, {"127.0.0.1", 0}, configs.server);
    io.spawn(exercise(listener, configs, {reinterpret_cast<const char*>(data), size}));
    io.run();
    return 0;
}
