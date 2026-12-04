#include <pace/http2/protocol.hpp>
#include <pace/http3/protocol.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

// Cooperative application concurrency on one reactor. The artificial timer
// models independent asynchronous work; it is not CPU parallelism or a ranking
// against another HTTP implementation. Every response is checked before timing
// is reported. TCP_NODELAY is enabled on both TCP/TLS peers.
namespace
{
using clock_type = std::chrono::steady_clock;

struct options
{
    std::string protocol = "h2";
    unsigned handlers = 8, streams = 16, delay_ms = 10, batches = 5, body_bytes = 1024;
    unsigned rtt_ms = 0, h2_window = 0, header_fields = 0;
    std::filesystem::path certs = std::filesystem::path(__FILE__).parent_path().parent_path() / "tests/certs";
};

unsigned number(const std::string& text, unsigned limit)
{
    std::size_t used = 0;
    const auto value = std::stoul(text, &used);
    if (used != text.size() || value > limit)
    {
        throw std::invalid_argument("invalid number");
    }
    return static_cast<unsigned>(value);
}

options parse(int argc, char** argv)
{
    options result;
    for (int i = 1; i < argc; i += 2)
    {
        if (i + 1 == argc)
        {
            throw std::invalid_argument("options require values");
        }
        const std::string key = argv[i], value = argv[i + 1];
        if (key == "--protocol")
        {
            result.protocol = value;
        }
        else if (key == "--handlers")
        {
            result.handlers = number(value, 10000);
        }
        else if (key == "--streams")
        {
            result.streams = number(value, 10000);
        }
        else if (key == "--delay-ms")
        {
            result.delay_ms = number(value, 1000);
        }
        else if (key == "--batches")
        {
            result.batches = number(value, 1000);
        }
        else if (key == "--body-bytes")
        {
            result.body_bytes = number(value, 1024 * 1024);
        }
        else if (key == "--rtt-ms")
        {
            result.rtt_ms = number(value, 1000);
        }
        else if (key == "--h2-window")
        {
            result.h2_window = number(value, INT32_MAX);
        }
        else if (key == "--header-fields")
        {
            result.header_fields = number(value, 64);
        }
        else if (key == "--certs")
        {
            result.certs = value;
        }
        else
        {
            throw std::invalid_argument("unknown option: " + key);
        }
    }
    if (!result.handlers || !result.streams || !result.batches
        || (result.protocol != "h2" && result.protocol != "h2tls" && result.protocol != "h3")
        || ((result.rtt_ms || result.h2_window) && result.protocol != "h2")
        || (result.h2_window && result.h2_window < 65535) || (result.header_fields && result.protocol != "h3"))
    {
        throw std::invalid_argument("invalid configuration");
    }
    return result;
}

struct run_state
{
    pace::io_context io;
    const options& config;
    unsigned active = 0, peak = 0, complete = 0;

    explicit run_state(const options& value)
        : config(value)
    {
    }

    pace::task<pace::http::response> handle(pace::http::request request)
    {
        peak = std::max(peak, ++active);
        if (config.delay_ms)
        {
            co_await io.sleep_for(std::chrono::milliseconds(config.delay_ms));
        }
        --active;
        const auto index = number(request.target.substr(1), config.streams);
        pace::http::response response{.body = std::string(config.body_bytes, static_cast<char>('a' + index % 26))};
        for (unsigned field = 0; field < config.header_fields; ++field)
        {
            auto key = header_name(field);
            const auto value = request.header(key);
            if (value != header_value(field))
            {
                throw std::runtime_error("invalid request field");
            }
            response.headers.push_back({std::move(key), std::string(value)});
        }
        co_return response;
    }

    static std::string header_name(unsigned field)
    {
        return "x-benchmark-field-" + std::to_string(field);
    }

    static std::string header_value(unsigned field)
    {
        return "https://example.test/reusable/header/" + std::to_string(field) + "?token=0123456789abcdef0123456789";
    }

    std::vector<pace::http::request> requests() const
    {
        std::vector<pace::http::request> batch(config.streams);
        for (unsigned i = 0; i < config.streams; ++i)
        {
            batch[i].method = "GET";
            batch[i].target = "/" + std::to_string(i);
            for (unsigned field = 0; field < config.header_fields; ++field)
            {
                batch[i].headers.push_back({header_name(field), header_value(field)});
            }
        }
        return batch;
    }

    void record(const std::vector<pace::http::response>& replies, clock_type::time_point begin, unsigned trial)
    {
        const auto elapsed = std::chrono::duration<double, std::milli>(clock_type::now() - begin).count();
        if (replies.size() != config.streams || active || peak > config.handlers)
        {
            throw std::runtime_error("invalid concurrency");
        }
        for (unsigned i = 0; i < replies.size(); ++i)
        {
            if (replies[i].status != 200
                || replies[i].body != std::string(config.body_bytes, static_cast<char>('a' + i % 26)))
            {
                throw std::runtime_error("invalid response");
            }
            for (unsigned field = 0; field < config.header_fields; ++field)
            {
                if (replies[i].headers.get(header_name(field)) != header_value(field))
                {
                    throw std::runtime_error("invalid response field");
                }
            }
        }
        std::cout << config.protocol << ',' << config.handlers << ',' << config.streams << ',' << config.delay_ms << ','
                  << config.body_bytes << ',' << trial << ',' << elapsed << ',' << peak << ",true\n";
        peak = 0;
        ++complete;
    }
};
#ifdef PACE_HAS_HTTP2
pace::http2::limits h2_limits(const options& config)
{
    pace::http2::limits bounds;
    bounds.max_concurrent_streams = config.streams;
    bounds.max_requests_per_connection = static_cast<std::size_t>(config.streams) * config.batches;
    bounds.max_concurrent_handlers = config.handlers;
    if (config.h2_window)
    {
        bounds.initial_stream_receive_window = config.h2_window;
        bounds.connection_receive_window = config.h2_window;
    }
    return bounds;
}

template <class Stream>
pace::task<void> h2_serve(Stream stream, run_state& state)
{
    try
    {
        co_await pace::http2::serve_connection(
            std::move(stream),
            [&](pace::http::request request) { return state.handle(std::move(request)); },
            {.bounds = h2_limits(state.config)}
        );
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

pace::task<void> tcp_accept(pace::tcp::listener& listener, run_state& state)
{
    try
    {
        for (;;)
        {
            auto stream = co_await listener.accept();
            stream.set_no_delay();
            state.io.spawn(h2_serve(std::move(stream), state));
        }
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

struct relay_chunk
{
    std::string bytes;
    clock_type::time_point ready;
};

pace::task<void> queue_relay(
    pace::tcp::stream& source,
    pace::channel<relay_chunk>& queue,
    std::chrono::microseconds delay
)
{
    for (;;)
    {
        std::string bytes(64 * 1024, '\0');
        const auto size = co_await source.read_some(pace::as_writable_bytes(bytes));
        if (size == 0)
        {
            queue.close();
            co_return;
        }
        bytes.resize(size);
        co_await queue.send({std::move(bytes), clock_type::now() + delay});
    }
}

pace::task<void> write_relay(pace::tcp::stream& destination, pace::channel<relay_chunk>& queue)
{
    while (auto chunk = co_await queue.receive())
    {
        const auto remaining = chunk->ready - clock_type::now();
        if (remaining > clock_type::duration::zero())
        {
            co_await destination.context().sleep_for(remaining);
        }
        co_await destination.write_all(pace::as_bytes(chunk->bytes));
    }
    co_await destination.shutdown_write();
}

pace::task<void> delay_relay(pace::tcp::listener& listener, pace::tcp::endpoint origin, unsigned rtt_ms)
{
    try
    {
        auto client = co_await listener.accept();
        auto server = co_await pace::tcp::connect(origin);
        client.set_no_delay();
        server.set_no_delay();
        const auto delay = std::chrono::microseconds{1000} * rtt_ms / 2;
        pace::channel<relay_chunk> requests(listener.context(), 128), responses(listener.context(), 128);
        co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<void>
            {
                (void)group.spawn(queue_relay(client, requests, delay));
                (void)group.spawn(queue_relay(server, responses, delay));
                (void)group.spawn(write_relay(server, requests));
                co_await write_relay(client, responses);
            }
        );
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

pace::task<void> tcp_client(pace::tcp::endpoint endpoint, run_state& state)
{
    pace::tcp::stream transport(state.io);
    transport.set_no_delay();
    co_await transport.connect(endpoint);
    pace::http2::connection connection(std::move(transport), "localhost", h2_limits(state.config));
    for (unsigned trial = 0; trial < state.config.batches; ++trial)
    {
        auto requests = state.requests();
        const auto begin = clock_type::now();
        auto replies = co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<std::vector<pace::http::response>>
            {
                std::vector<pace::join_handle<pace::http::response>> pending;
                pending.reserve(requests.size());
                for (auto& request : requests)
                {
                    pending.push_back(group.spawn(connection.request(std::move(request))));
                }
                std::vector<pace::http::response> result;
                result.reserve(pending.size());
                for (auto& reply : pending)
                {
                    auto response = co_await std::move(reply);
                    result.push_back(std::move(response));
                }
                co_return result;
            }
        );
        state.record(replies, begin, trial);
    }
    co_await connection.close_gracefully();
    state.io.stop();
}
#ifdef PACE_HAS_TLS
pace::task<void> tls_serve(pace::tls::stream stream, run_state& state)
{
    co_await stream.handshake();
    co_await h2_serve(std::move(stream), state);
}

pace::task<void> tls_accept(pace::tcp::listener& listener, const pace::tls::config& config, run_state& state)
{
    try
    {
        for (;;)
        {
            auto stream = co_await listener.accept();
            stream.set_no_delay();
            state.io.spawn(tls_serve(pace::tls::stream(std::move(stream), config), state));
        }
    }
    catch (const std::system_error& error)
    {
        if (error.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}

pace::task<void> tls_client(pace::tcp::endpoint endpoint, const pace::tls::config& config, run_state& state)
{
    for (unsigned trial = 0; trial < state.config.batches; ++trial)
    {
        pace::tls::stream stream(state.io, config);
        stream.set_no_delay();
        co_await stream.connect(endpoint, "localhost");
        auto requests = state.requests();
        const auto begin = clock_type::now();
        const auto replies = co_await pace::http2::async_exchange(
            std::move(stream),
            "localhost",
            std::move(requests),
            h2_limits(state.config)
        );
        state.record(replies, begin, trial);
    }
    state.io.stop();
}
#endif
#endif
#ifdef PACE_HAS_HTTP3
pace::task<void> h3_client(pace::udp::endpoint endpoint, const pace::tls::config& config, run_state& state)
{
    pace::http3::limits bounds;
    bounds.max_concurrent_streams = state.config.streams;
    bounds.max_requests_per_connection = state.config.streams;
    bounds.max_concurrent_handlers = state.config.handlers;
    bounds.max_requests_per_connection = static_cast<std::size_t>(state.config.streams) * state.config.batches;
    pace::quic::connection transport(state.io, config);
    co_await transport.connect(endpoint, "localhost");
    pace::http3::connection connection(std::move(transport), "localhost", bounds);
    for (unsigned trial = 0; trial < state.config.batches; ++trial)
    {
        auto requests = state.requests();
        const auto begin = clock_type::now();
        auto replies = co_await pace::with_task_group(
            [&](pace::task_group& group) -> pace::task<std::vector<pace::http::response>>
            {
                std::vector<pace::join_handle<pace::http::response>> pending;
                pending.reserve(requests.size());
                for (auto& request : requests)
                {
                    pending.push_back(group.spawn(connection.request(std::move(request))));
                }
                std::vector<pace::http::response> result;
                result.reserve(pending.size());
                for (auto& reply : pending)
                {
                    result.push_back(co_await std::move(reply));
                }
                co_return result;
            }
        );
        state.record(replies, begin, trial);
    }
    connection.close();
    state.io.stop();
}
#endif
void run(const options& config)
{
    run_state state(config);
    std::cout << "protocol,handlers,streams,handler_delay_ms,body_bytes,trial,batch_ms,peak_handlers,validated\n"
              << std::fixed << std::setprecision(6);
#ifdef PACE_HAS_HTTP2
    if (config.protocol == "h2")
    {
        pace::tcp::listener listener(state.io, {"127.0.0.1", 0});
        state.io.spawn(tcp_accept(listener, state));
        auto target = listener.local_endpoint();
        std::optional<pace::tcp::listener> relay;
        if (config.rtt_ms)
        {
            relay.emplace(state.io, pace::tcp::endpoint{"127.0.0.1", 0});
            state.io.spawn(delay_relay(*relay, target, config.rtt_ms));
            target = relay->local_endpoint();
        }
        state.io.spawn(tcp_client(std::move(target), state));
        state.io.run();
    }
#ifdef PACE_HAS_TLS
    else if (config.protocol == "h2tls")
    {
        pace::tls::config server,
            client{.trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none)};
        pace::tls::use_certificate_chain(
            server,
            (config.certs / "localhost.pem").string(),
            (config.certs / "localhost-key.pem").string()
        );
        pace::tls::load_verify_file(client, (config.certs / "ca.pem").string());
        server.alpn = {"h2"};
        client.alpn = {"h2"};
        pace::tcp::listener listener(state.io, {"127.0.0.1", 0});
        state.io.spawn(tls_accept(listener, server, state));
        state.io.spawn(tls_client(listener.local_endpoint(), client, state));
        state.io.run();
    }
#endif
#endif
#ifdef PACE_HAS_HTTP3
    if (config.protocol == "h3")
    {
        pace::tls::config server, client;
        server.identity = pace::crypto::credentials::from_pem_files(
            (config.certs / "localhost.pem").string(),
            (config.certs / "localhost-key.pem").string()
        );
        client.trust =
            pace::crypto::trust_store::system_default()->with_roots_from_pem_file((config.certs / "ca.pem").string());
        server.alpn = {"h3"};
        client.alpn = {"h3"};
        pace::quic::listener listener(state.io, {"127.0.0.1", 0}, server);
        pace::http3::limits bounds;
        bounds.max_concurrent_streams = config.streams;
        bounds.max_requests_per_connection = static_cast<std::size_t>(config.streams) * config.batches;
        bounds.max_concurrent_handlers = config.handlers;
        state.io.spawn(
            pace::http3::serve(
                listener,
                [&](pace::http::request request) { return state.handle(std::move(request)); },
                {.bounds = bounds}
            )
        );
        state.io.spawn(h3_client(listener.local_endpoint(), client, state));
        state.io.run();
    }
#endif
    if (state.complete != config.batches)
    {
        throw std::runtime_error("protocol not enabled or incomplete run");
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        run(parse(argc, argv));
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
