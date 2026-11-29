#include <pace/net/tcp.hpp>
#include <pace/runtime/run.hpp>
#include <pace/tls/session.hpp>

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>

#include <openssl/evp.h>

namespace
{
using namespace pace;

struct options
{
    bool server = false, ipv6 = false, writes_first = false, shuts_down = false;
    bool check_close = false, expect_miss = false, verify = false;
    std::optional<bool> hrr;
    bool early_disabled = false, expect_ech = false, resume_writes_first = false, ticket_early = false;
    bool no_initial_early = false;
    std::optional<bool> resume_early;
    std::string expect_sni;
    crypto::buffer ech_config;
    unsigned resume_count = 0;
    std::uint16_t port{};
    std::uint64_t id{};
    std::string key, chain, root, hostname = "localhost";
    tls::config configuration;
};

crypto::buffer decode64(std::string input)
{
    if (input.empty() || input.size() % 4 || input.size() > 131072)
    {
        throw std::invalid_argument("invalid base64 length");
    }
    crypto::buffer result(input.size());
    int size = EVP_DecodeBlock(
        result.data(),
        reinterpret_cast<const std::uint8_t*>(input.data()),
        static_cast<int>(input.size())
    );
    if (size < 0)
    {
        throw std::invalid_argument("invalid base64 data");
    }
    while (input.ends_with('='))
    {
        input.pop_back();
        --size;
    }
    if (size < 0)
    {
        throw std::invalid_argument("invalid base64 padding");
    }
    result.resize(size);
    return result;
}

std::string load(const std::string& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
    {
        throw std::runtime_error("cannot read BoGo fixture " + path);
    }
    return {std::istreambuf_iterator<char>(input), {}};
}

task<void> exchange(io_context& io, const options& o, tls::config& cfg, bool resuming)
{
    tcp::stream socket(io);
    co_await socket.connect({o.ipv6 ? "::1" : "127.0.0.1", o.port});
    std::array<std::byte, 8> id;
    for (unsigned i = 0; i < 8; ++i)
    {
        id[i] = std::byte(o.id >> (8 * i));
    }
    co_await socket.write_all(id);
    auto session = o.server ? tls::session::server(cfg) : tls::session::client(cfg, o.hostname);
    if (!o.server)
    {
        auto hello = session.start();
        co_await socket.write_all(std::as_bytes(std::span(hello)));
    }
    const crypto::bytes first(reinterpret_cast<const std::uint8_t*>("hello"), 5);
    if (!o.server && resuming && o.resume_writes_first)
    {
        auto early = session.write_early(first);
        co_await socket.write_all(std::as_bytes(std::span(early)));
    }
    bool handshake_done = false;
    std::array<std::byte, 16384> input;
    while (!session.peer_closed())
    {
        auto size = co_await socket.read_some(input);
        if (!size)
        {
            if (!handshake_done || o.check_close)
            {
                throw std::runtime_error("premature EOF from runner");
            }
            co_return;
        }
        auto result = session.receive({reinterpret_cast<const std::uint8_t*>(input.data()), size});
        auto send = [&](crypto::buffer data) -> task<void>
        {
            if (!data.empty())
            {
                co_await socket.write_all(std::as_bytes(std::span(data)));
            }
        };
        co_await send(std::move(result.outbound));
        if (!result.early_data.empty())
        {
            for (auto& octet : result.early_data)
            {
                octet ^= 0xff;
            }
            co_await send(
                session.connected() ? session.write(result.early_data) : session.write_early_response(result.early_data)
            );
        }
        if (!handshake_done && session.connected())
        {
            handshake_done = true;
            if ((resuming && o.resume_early && session.early_data_accepted() != *o.resume_early)
                || (!resuming && o.no_initial_early && (session.resumed() || session.early_data_accepted())))
            {
                throw std::runtime_error("unexpected 0-RTT status");
            }
            if (o.expect_ech && !session.ech_accepted())
            {
                throw std::runtime_error("expected ECH");
            }
            if (o.hrr && *o.hrr != session.hello_retried())
            {
                throw std::runtime_error("unexpected HelloRetryRequest status");
            }
            if (o.early_disabled && (cfg.max_early_data || session.early_data_accepted()))
            {
                throw std::runtime_error("expected disabled early data");
            }
            if (resuming && session.resumed() == o.expect_miss)
            {
                throw std::runtime_error("unexpected resumption status");
            }
            if (o.writes_first)
            {
                co_await send(session.write(crypto::bytes(reinterpret_cast<const std::uint8_t*>("hello"), 5)));
            }
            if (o.shuts_down)
            {
                co_await send(session.close_notify());
            }
        }
        for (auto& octet : result.application)
        {
            octet ^= 0xff;
        }
        if (!result.application.empty())
        {
            co_await send(session.write(result.application));
        }
    }
    if (!o.shuts_down)
    {
        auto close = session.close_notify();
        co_await socket.write_all(std::as_bytes(std::span(close)));
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        options o;
        auto& cfg = o.configuration;
        for (int i = 1; i < argc; ++i)
        {
            std::string_view arg(argv[i]);
            auto value = [&]() -> std::string
            {
                if (++i >= argc)
                {
                    throw std::invalid_argument("missing BoGo flag argument");
                }
                return argv[i];
            };
            if (arg == "-is-handshaker-supported")
            {
                std::cout << "No\n";
                return 0;
            }
            if (arg == "-port")
            {
                o.port = static_cast<std::uint16_t>(std::stoul(value()));
            }
            else if (arg == "-shim-id")
            {
                o.id = std::stoull(value());
            }
            else if (arg == "-ipv6")
            {
                o.ipv6 = true;
            }
            else if (arg == "-server")
            {
                o.server = true;
            }
            else if (arg == "-key-file")
            {
                o.key = value();
            }
            else if (arg == "-cert-file")
            {
                o.chain = value();
            }
            else if (arg == "-trust-cert")
            {
                o.root = value();
            }
            else if (arg == "-verify-peer")
            {
                o.verify = true;
            }
            else if (arg == "-host-name")
            {
                o.hostname = value();
            }
            else if (arg == "-expect-early-data-reason")
            {
                if (value() != "disabled")
                {
                    return 89;
                }
                o.early_disabled = true;
            }
            else if (arg == "-enable-early-data")
            {
                cfg.max_early_data = 16384;
            }
            else if (arg == "-on-resume-shim-writes-first")
            {
                o.resume_writes_first = true;
            }
            else if (arg == "-expect-ticket-supports-early-data")
            {
                o.ticket_early = true;
            }
            else if (arg == "-on-resume-expect-accept-early-data")
            {
                o.resume_early = true;
            }
            else if (arg == "-on-resume-expect-reject-early-data")
            {
                o.resume_early = false;
            }
            else if (arg == "-on-initial-expect-early-data-reason")
            {
                if (value() != "no_session_offered")
                {
                    return 89;
                }
                o.no_initial_early = true;
            }
            else if (arg == "-on-resume-expect-early-data-reason")
            {
                if (value() != "accept")
                {
                    return 89;
                }
                o.resume_early = true;
            }
            else if (arg == "-on-retry-expect-early-data-reason")
            {
                if (value() != "peer_declined")
                {
                    return 89;
                }
                o.resume_early = false;
            }
            else if (arg == "-expect-hrr" || arg == "-expect-no-hrr")
            {
                o.hrr = arg == "-expect-hrr";
            }
            else if (arg == "-expect-no-session-id")
            { /* The native implementation uses stateless tickets exclusively. */
            }
            else if (arg == "-async")
            { /* Every exchange already uses PACE asynchronous socket I/O. */
            }
            else if (arg == "-pace-group")
            {
                cfg.key_exchange_group = static_cast<crypto::group>(std::stoul(value()));
            }
            else if (arg == "-pace-tls13-cipher")
            {
                auto id = std::stoul(value());
                if (id < 0x1301 || id > 0x1303)
                {
                    throw std::invalid_argument("invalid TLS 1.3 suite");
                }
                cfg.tls13_cipher = std::array{
                    crypto::cipher::aes_128_gcm,
                    crypto::cipher::aes_256_gcm,
                    crypto::cipher::chacha20_poly1305
                }[id - 0x1301];
            }
            else if (arg == "-ech-config-list")
            {
                cfg.ech_configs = decode64(value());
            }
            else if (arg == "-expect-ech-accept")
            {
                o.expect_ech = true;
            }
            else if (arg == "-expect-server-name")
            {
                o.expect_sni = value();
            }
            else if (arg == "-ech-server-config")
            {
                o.ech_config = decode64(value());
            }
            else if (arg == "-ech-is-retry-config")
            {
                if (value() != "1")
                {
                    return 89;
                }
            }
            else if (arg == "-ech-server-key")
            {
                auto key = decode64(value());
                if (key.size() != 32)
                {
                    return 89;
                }
                cfg.decryption_keys.push_back(std::make_shared<tls::ech_key>(o.ech_config, std::span(key).first<32>()));
            }
            else if (arg == "-resume-count")
            {
                o.resume_count = std::stoul(value());
            }
            else if (arg == "-expect-session-miss")
            {
                o.expect_miss = true;
            }
            else if (arg == "-shim-writes-first")
            {
                o.writes_first = true;
            }
            else if (arg == "-shim-shuts-down")
            {
                o.shuts_down = true;
            }
            else if (arg == "-check-close-notify")
            {
                o.check_close = true;
            }
            else if (arg == "-min-version" || arg == "-max-version")
            {
                auto version = std::stoul(value());
                if (version != 0x303 && version != 0x304)
                {
                    return 89;
                }
                if (arg == "-min-version" && version == 0x304)
                {
                    cfg.version = tls::protocol_version::tls13;
                }
                if (arg == "-max-version" && version == 0x303)
                {
                    cfg.version = tls::protocol_version::tls12;
                }
            }
            else
            {
                std::cerr << "Unimplemented BoGo flag " << arg << '\n';
                return 89;
            }
        }
        if (o.server)
        {
            auto key = load(o.key);
            cfg.identity = std::make_shared<crypto::credentials>(
                crypto::certificates_from_pem(load(o.chain)),
                crypto::bytes(reinterpret_cast<const std::uint8_t*>(key.data()), key.size())
            );
            cfg.tickets = std::make_shared<tls::ticket_keys>();
            if (!o.expect_sni.empty())
            {
                cfg.select_identity = [&](std::string_view sni, crypto::bytes)
                {
                    if (sni != o.expect_sni)
                    {
                        throw std::runtime_error("unexpected server name");
                    }
                    return cfg.identity;
                };
            }
        }
        else
        {
            cfg.insecure_skip_verify = !o.verify;
            if (o.verify)
            {
                auto store = std::make_shared<crypto::trust_store>(false);
                for (auto& cert : crypto::certificates_from_pem(load(o.root)))
                {
                    store->add_root(cert);
                }
                cfg.trust = store;
            }
            cfg.on_ticket = [&](auto ticket)
            {
                if (o.ticket_early && !ticket->max_early_data)
                {
                    throw std::runtime_error("ticket missing early data allowance");
                }
                cfg.resume = std::move(ticket);
            };
        }
        if (!o.port || (o.server && o.verify))
        {
            return 89;
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                for (unsigned n = 0; n <= o.resume_count; ++n)
                {
                    co_await exchange(io, o, cfg, n != 0);
                }
            }
        );
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
