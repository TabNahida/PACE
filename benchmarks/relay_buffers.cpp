// One process per observation. TCP origin -> relay -> TCP/TLS/QUIC client.
#include <pace/net/relay.hpp>
#include <pace/quic/connection.hpp>
#include <pace/runtime.hpp>
#include <pace/tls/stream.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iostream>
#include <string>
#include <vector>

namespace
{
using namespace pace;
using clock_type = std::chrono::steady_clock;

struct experiment
{
    std::string protocol, policy;
    unsigned concurrency, mib;
    relay_options options;
    tls::config server, client;
    channel<async_event*> ready;
    std::size_t writes = 0, active = 0, peak = 0;
    unsigned remaining;
    clock_type::time_point start;
    std::clock_t cpu{};

    experiment(io_context& io, char** args)
        : protocol(args[1])
        , policy(args[2])
        , concurrency(std::stoul(args[3]))
        , mib(std::stoul(args[4]))
        , ready(io, concurrency)
        , remaining(concurrency)
    {
        if ((concurrency != 1 && concurrency != 8) || !mib)
        {
            throw std::invalid_argument("invalid transfer size");
        }
        if (policy == "grow")
        {
            options.b_to_a.maximum = 65536;
        }
        else if (policy == "frame")
        {
            options.b_to_a = {16384 - 7, 65536 - 7};
        }
        else if (policy != "fixed")
        {
            throw std::invalid_argument("invalid policy");
        }
        server.identity =
            crypto::credentials::from_pem_files("tests/certs/localhost.pem", "tests/certs/localhost-key.pem");
        client.trust = crypto::trust_store(crypto::trust_roots::none).with_roots_from_pem_file("tests/certs/ca.pem");
    }

    task<void> before_write(relay_direction direction, std::size_t)
    {
        if (direction == relay_direction::b_to_a)
        {
            ++writes;
        }
        co_return;
    }

    void complete()
    {
        if (--remaining)
        {
            return;
        }
        const auto wall = std::chrono::duration<double>(clock_type::now() - start).count();
        const double seconds = double(std::clock() - cpu) / CLOCKS_PER_SEC;
        const double total = double(concurrency) * mib;
        std::cout << pace::to_string(this_context().backend()) << ',' << protocol << ',' << policy << ',' << concurrency
                  << ',' << mib << ',' << total / wall << ',' << writes / total << ',' << seconds * 100 / wall << ','
                  << seconds * 1000 / total << ',' << peak << '\n';
    }
};

// The upstream read span exposes the actual download capacity. The upload
// buffer is the fixed 16 KiB pool slot, held until the client finishes.
struct origin
{
    tcp::stream& socket;
    experiment& run;
    std::size_t reserved = 0;

    task<std::size_t> read_some(std::span<std::byte> data)
    {
        run.active -= reserved;
        reserved = 16384 + std::max<std::size_t>(16384, data.size());
        run.active += reserved;
        run.peak = std::max(run.peak, run.active);
        return socket.read_some(data);
    }

    task<void> write_all(std::span<const std::byte> data)
    {
        return socket.write_all(data);
    }

    task<void> shutdown_write()
    {
        return socket.shutdown_write();
    }

    void close() noexcept
    {
        socket.close();
    }

    io_context& context() const noexcept
    {
        return socket.context();
    }
};

struct observer
{
    experiment& run;

    task<void> before_write(relay_direction direction, std::size_t n)
    {
        return run.before_write(direction, n);
    }
};

task<void> produce(tcp::stream& peer, unsigned mib)
{
    const std::string block(65536, 'x');
    for (std::size_t i = 0; i < 16ULL * mib; ++i)
    {
        co_await peer.write_all(as_bytes(block));
    }
    std::array<std::byte, 1> end;
    if (co_await peer.read_some(end))
    {
        throw std::runtime_error("unexpected upload");
    }
    co_await peer.shutdown_write();
}

template <class Stream>
task<void> transfer(experiment& run, Stream& consumer, Stream& outbound)
{
    auto& io = this_context();
    auto listener = tcp::listen(io, {"127.0.0.1", 0});
    auto source = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
    auto upstream = co_await listener.accept();
    origin input{upstream, run};
    std::vector<std::byte> buffer(65536);
    async_event go(io);
    (void)run.ready.try_send(&go);
    co_await go.wait();
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            auto pump = group.spawn(relay(outbound, input, run.options, observer{run}));
            auto writer = group.spawn(produce(source, run.mib));
            const auto size = 1048576ULL * run.mib;
            for (std::size_t received = 0; received < size;)
            {
                auto n = co_await consumer.read_some(buffer);
                if (!n || n > size - received
                    || !std::ranges::all_of(std::span(buffer).first(n), [](auto b) { return b == std::byte{'x'}; }))
                {
                    throw std::runtime_error("download mismatch");
                }
                received += n;
            }
            run.active -= input.reserved;
            input.reserved = 0;
            run.complete();
            co_await consumer.shutdown_write();
            if (co_await consumer.read_some(buffer))
            {
                throw std::runtime_error("unexpected tail");
            }
            auto result = co_await std::move(pump);
            if (result.b_to_a != size || result.a_to_b)
            {
                throw std::runtime_error("relay counters");
            }
            co_await std::move(writer);
        }
    );
}

task<void> download(experiment& run)
{
    auto& io = this_context();
    if (run.protocol == "quic")
    {
        quic::listener listener(io, {"127.0.0.1", 0}, run.server);
        quic::connection client(io, run.client);
        co_await client.connect(listener.local_endpoint(), "localhost");
        auto server = co_await listener.accept();
        auto in = co_await client.open_stream();
        co_await in.write_all(as_bytes("r"));
        auto out = co_await server.accept_stream();
        (void)co_await read_exact(out, 1);
        co_await transfer(run, in, out);
        co_await out.drain();
        co_return;
    }
    auto listener = tcp::listen(io, {"127.0.0.1", 0});
    if (run.protocol == "tcp")
    {
        auto in = co_await tcp::connect(listener.local_endpoint(), {.context = &io});
        auto out = co_await listener.accept();
        co_await transfer(run, in, out);
    }
    else if (run.protocol == "tls")
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                auto pending = group.spawn(tls::connect(listener.local_endpoint(), "localhost", {.tls = &run.client}));
                auto out = co_await tls::accept(co_await listener.accept(), run.server);
                auto in = co_await std::move(pending);
                co_await transfer(run, in, out);
            }
        );
    }
    else
    {
        throw std::invalid_argument("invalid transport");
    }
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 5)
    {
        std::cerr << "pace_relay_buffers tcp|tls|quic fixed|grow|frame 1|8 MiB-per-download\n";
        return 2;
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            experiment sample(io, argv);
            co_await with_task_group(
                [&](task_group& tasks) -> task<void>
                {
                    for (unsigned i = 0; i < sample.concurrency; ++i)
                    {
                        (void)tasks.spawn(download(sample));
                    }
                    std::vector<async_event*> gates;
                    for (unsigned i = 0; i < sample.concurrency; ++i)
                    {
                        gates.push_back((co_await sample.ready.receive()).value());
                    }
                    sample.cpu = std::clock();
                    sample.start = clock_type::now();
                    for (unsigned i = 0; i < sample.concurrency; ++i)
                    {
                        gates[i]->set();
                    }
                    co_await tasks.join();
                }
            );
        }
    );
}
