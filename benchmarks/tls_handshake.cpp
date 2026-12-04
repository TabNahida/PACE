#include <pace/runtime/run.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/tls.hpp>

#if defined(PACE_BENCH_LIBSSL)
#include "tls/protocol_driver.hpp"
#endif

#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>

namespace
{
using namespace pace;
using clock_type = std::chrono::steady_clock;
constexpr unsigned iterations = 200;
constexpr unsigned bulk_size = 32U * 1024 * 1024;
constexpr unsigned record_size = 16U * 1024;

enum class operation
{
    full,
    resumed,
    bulk
};

struct parameters
{
    const char* certificate;
    const char* group;
    const char* cipher;
    operation mode;
};

struct settings
{
#if defined(PACE_BENCH_LIBSSL)
    tls::context client{tls::role::client, tls::trust_source::application};
    tls::context server{tls::role::server};
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> ticket{nullptr, SSL_SESSION_free};
#else
    tls::config client{.trust = std::make_shared<crypto::trust_store>(pace::crypto::trust_roots::none)};
    tls::config server;
    std::shared_ptr<const tls::session_ticket> ticket;
#endif

    settings(const std::filesystem::path& directory, const parameters& test)
    {
        const auto chain = (directory / (std::string(test.certificate) + ".pem")).string();
        const auto key = (directory / (std::string(test.certificate) + "-key.pem")).string();
        const auto roots = (directory / "ca.pem").string();
#if defined(PACE_BENCH_LIBSSL)
        const bool resumption = test.mode == operation::resumed;
        client.load_verify_file(roots);
        server.use_certificate_chain(chain, key);
        tls::tls_driver::benchmark_tls13(client, test.group, test.cipher, resumption);
        tls::tls_driver::benchmark_tls13(server, test.group, test.cipher, resumption);
#else
        tls::load_verify_file(client, roots);
        tls::use_certificate_chain(server, chain, key);
        const bool hybrid = std::string_view(test.group) == "X25519MLKEM768";
        client.version = server.version = tls::protocol_version::tls13;
        client.hybrid = server.hybrid = hybrid;
        client.key_exchange_group = server.key_exchange_group =
            hybrid ? crypto::named_group::x25519_mlkem768 : crypto::named_group::x25519;
        client.tls13_cipher = server.tls13_cipher = std::string_view(test.cipher) == "TLS_AES_128_GCM_SHA256"
                                                        ? crypto::cipher::aes_128_gcm
                                                        : crypto::cipher::chacha20_poly1305;
        if (test.mode == operation::resumed)
        {
            server.tickets = std::make_shared<tls::ticket_keys>();
            client.on_ticket = [this](auto value) { ticket = std::move(value); };
        }
#endif
    }

    tls::stream connect_on(io_context& io)
    {
#if !defined(PACE_BENCH_LIBSSL)
        client.resume = ticket;
#endif
        tls::stream result(io, client);
        result.set_no_delay();
#if defined(PACE_BENCH_LIBSSL)
        if (ticket)
        {
            tls::tls_driver::benchmark_resume(result, ticket.get());
        }
#endif
        return result;
    }

    void consume_ticket([[maybe_unused]] tls::stream& stream)
    {
#if defined(PACE_BENCH_LIBSSL)
        ticket.reset(tls::tls_driver::benchmark_ticket(stream));
#endif
        if (!ticket)
        {
            throw std::runtime_error("TLS peer did not provide a resumable session");
        }
    }
};

bool resumed(const tls::stream& stream)
{
#if defined(PACE_BENCH_LIBSSL)
    return tls::tls_driver::benchmark_resumed(stream);
#else
    return stream.resumed();
#endif
}

task<void> server(tcp::listener& listener, const settings& config, operation mode)
{
    const auto connections = mode == operation::bulk ? 1U : iterations + 1;
    for (unsigned i = 0; i < connections; ++i)
    {
        auto socket = co_await listener.accept();
        socket.set_no_delay();
        tls::stream stream(std::move(socket), config.server);
        co_await stream.handshake();
        if (resumed(stream) != (i != 0 && mode == operation::resumed))
        {
            throw std::runtime_error("unexpected server resumption state");
        }
        if (mode == operation::bulk)
        {
            std::array<std::byte, record_size> input{};
            std::size_t total = 0;
            while (total < bulk_size)
            {
                auto n = co_await stream.read_some(input);
                if (!n)
                {
                    throw std::runtime_error("unexpected bulk EOF");
                }
                total += n;
            }
        }
        const std::array ack{std::byte{1}};
        co_await stream.write_all(ack);
        co_await stream.shutdown(std::chrono::seconds(2));
    }
}

task<double> client(io_context& io, tcp::endpoint endpoint, settings& config, operation mode)
{
    const auto connections = mode == operation::bulk ? 1U : iterations + 1;
    clock_type::duration elapsed{};
    for (unsigned i = 0; i < connections; ++i)
    {
        auto started = clock_type::now();
        auto stream = config.connect_on(io);
        co_await stream.connect(endpoint, "localhost");
        if (resumed(stream) != (i != 0 && mode == operation::resumed))
        {
            throw std::runtime_error("unexpected client resumption state");
        }
        if (mode == operation::bulk)
        {
            started = clock_type::now();
            const std::array<std::byte, record_size> payload{};
            for (unsigned n = 0; n < bulk_size; n += payload.size())
            {
                co_await stream.write_all(payload);
            }
        }
        std::array<std::byte, 1> ack{};
        if (co_await stream.read_some(ack) != 1 || ack[0] != std::byte{1})
        {
            throw std::runtime_error("missing TLS benchmark acknowledgement");
        }
        if (mode == operation::resumed)
        {
            config.consume_ticket(stream);
        }
        if (mode == operation::bulk || i != 0)
        {
            elapsed += clock_type::now() - started;
        }
        co_await stream.shutdown(std::chrono::seconds(2));
    }
    co_return (mode == operation::bulk ? bulk_size / 1048576. : iterations)
        / std::chrono::duration<double>(elapsed).count();
}

void measure(const std::filesystem::path& directory, const parameters& test)
{
    settings config(directory, test);
    const double value = pace::run(
        [&](io_context& io) -> task<double>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            co_return co_await with_task_group(
                {.deadline = deadline::after(std::chrono::seconds(30))},
                [&](task_group& group) -> task<double>
                {
                    (void)group.spawn(server(listener, config, test.mode));
                    co_return co_await client(io, listener.local_endpoint(), config, test.mode);
                }
            );
        }
    );
    const auto mode = test.mode == operation::bulk ? "bulk" : test.mode == operation::resumed ? "resumed" : "full";
    std::cout << test.certificate << ',' << test.group << ',' << test.cipher << ',' << mode << ',' << value << '\n';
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
        constexpr auto aes = "TLS_AES_128_GCM_SHA256";
        constexpr auto chacha = "TLS_CHACHA20_POLY1305_SHA256";
        std::cout << "certificate,group,cipher,operation,connections_per_second_or_MiB_per_second\n";
        for (const auto* certificate : {"localhost", "rsa"})
        {
            for (const auto* group : {"X25519", "X25519MLKEM768"})
            {
                for (auto mode : {operation::full, operation::resumed})
                {
                    measure(argv[1], {certificate, group, aes, mode});
                }
            }
        }
        for (const auto* cipher : {aes, chacha})
        {
            measure(argv[1], {"localhost", "X25519", cipher, operation::bulk});
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
