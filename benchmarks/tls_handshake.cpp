// Compile this same source against v0.6.1 without PACE_HAS_NATIVE_TLS for the baseline.
#include <pace/tls.hpp>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace
{
using namespace pace;
using clock_type = std::chrono::steady_clock;
#ifdef PACE_HAS_NATIVE_TLS
using config = tls::config;
#else
using config = tls::context;
#endif
constexpr unsigned iterations = 200;
constexpr std::size_t bulk = 32u << 20;

struct counted
{
    tcp::stream socket;
    std::size_t* writes;

    io_context& context() const noexcept
    {
        return socket.context();
    }

    void close() noexcept
    {
        socket.close();
    }
#ifdef PACE_HAS_NATIVE_TLS
    task<std::size_t> read_some(std::span<std::byte> out)
    {
        return socket.read_some(out);
    }

    task<void> write_all(std::span<const std::byte> data)
    {
        *writes += data.size();
        return socket.write_all(data);
    }

    task<void> shutdown_write()
    {
        return socket.shutdown_write();
    }
#else
    task<std::size_t> read_some(std::span<char> out)
    {
        return socket.read_some(out);
    }

    task<void> write_all(std::string_view data)
    {
        *writes += data.size();
        return socket.write_all(data);
    }
#endif
};

struct stats
{
    std::size_t handshake_bytes = 0;
    double rate = 0, throughput = 0;
};

task<void> server(tcp::listener& listener, const config& sc, stats& result)
{
    for (unsigned i = 0; i <= iterations; ++i)
    {
        std::size_t sent = 0;
        auto socket = co_await listener.accept();
        socket.set_no_delay();
        counted wire{std::move(socket), &sent};
#ifdef PACE_HAS_NATIVE_TLS
        auto stream = tls::native_stream<counted>::server(std::move(wire), sc);
#else
        tls::stream stream(std::move(wire), sc);
#endif
        co_await stream.handshake();
        if (i != iterations)
        {
            result.handshake_bytes += sent;
        }
        else
        {
            std::array<std::byte, 16384> input;
            std::size_t total = 0;
            while (total < bulk)
            {
                auto n = co_await stream.read_some(input);
                if (!n)
                {
                    throw std::runtime_error("unexpected benchmark EOF");
                }
                total += n;
            }
        }
        std::array<std::byte, 1> ack{std::byte{1}};
        co_await stream.write_all(ack);
    }
}

task<void> client(io_context& io, tcp::endpoint endpoint, const config& cc, stats& result)
{
    auto started = clock_type::now();
    for (unsigned i = 0; i <= iterations; ++i)
    {
        std::size_t sent = 0;
        tcp::stream socket(io);
        co_await socket.connect(endpoint);
        socket.set_no_delay();
        counted wire{std::move(socket), &sent};
#ifdef PACE_HAS_NATIVE_TLS
        auto stream = tls::native_stream<counted>::client(std::move(wire), cc, "localhost");
        co_await stream.handshake();
#else
        tls::stream stream(std::move(wire), cc);
        co_await stream.handshake("localhost");
#endif
        if (i != iterations)
        {
            result.handshake_bytes += sent;
        }
        else
        {
            started = clock_type::now();
            std::array<std::byte, 16384> payload{};
            for (std::size_t n = 0; n < bulk; n += payload.size())
            {
                co_await stream.write_all(payload);
            }
        }
        std::array<std::byte, 1> ack{};
        if (co_await stream.read_some(ack) != 1 || ack[0] != std::byte{1})
        {
            throw std::runtime_error("benchmark ack");
        }
        auto seconds = std::chrono::duration<double>(clock_type::now() - started).count();
        if (i + 1 == iterations)
        {
            result.rate = iterations / seconds;
        }
        if (i == iterations)
        {
            result.throughput = (bulk / 1048576.) / seconds;
        }
    }
    io.stop();
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        std::cerr << "usage: pace_tls_bench <fixture directory>\n";
        return 2;
    }
    try
    {
        std::filesystem::path dir(argv[1]);
        auto run_case = [&](std::string_view name, const config& cc, const config& sc)
        {
            io_context io;
            tcp::listener listener(io, {"127.0.0.1", 0});
            stats result;
            io.spawn(server(listener, sc, result));
            io.spawn(client(io, listener.local_endpoint(), cc, result));
            io.run();
            std::cout << name << "," << result.rate << "," << double(result.handshake_bytes) / iterations << ","
                      << result.throughput << '\n';
        };
        std::cout << "mode,connections_per_second,mean_handshake_wire_bytes,bulk_MiB_per_second\n";
#ifdef PACE_HAS_NATIVE_TLS
        auto read = [&](const char* name)
        {
            std::ifstream in(dir / name, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        config cc, sc;
        auto key = read("localhost-key.pem");
        sc.identity = std::make_shared<crypto::credentials>(
            crypto::certificates_from_pem(read("localhost.pem")),
            crypto::bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size())
        );
        auto trust = std::make_shared<crypto::trust_store>(false);
        trust->add_root(crypto::certificates_from_pem(read("ca.pem")).front());
        cc.trust = trust;
        cc.version = sc.version = tls::protocol_version::tls13;
        cc.hybrid = sc.hybrid = false;
        run_case("native-x25519", cc, sc);
        cc.hybrid = sc.hybrid = true;
        run_case("native-x25519mlkem768", cc, sc);
#else
        config cc(tls::role::client, tls::trust_source::application), sc(tls::role::server);
        cc.load_verify_file((dir / "ca.pem").string());
        sc.use_certificate_chain((dir / "localhost.pem").string(), (dir / "localhost-key.pem").string());
        run_case("v0.6.1-default", cc, sc);
#endif
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
