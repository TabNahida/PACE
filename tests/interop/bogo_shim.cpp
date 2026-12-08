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
    bool no_initial_early = false, no_tls12 = false, no_tls13 = false, send_sni = false;
    std::optional<tls::client_authentication> client_auth;
    std::optional<bool> resume_early;
    std::string expect_sni;
    std::vector<std::byte> ech_config;
    unsigned resume_count = 0;
    std::uint16_t port{};
    std::uint64_t id{};
    std::string key, chain, root, hostname = "localhost";
    tls::config configuration;
};

std::vector<std::byte> decode64(std::string input)
{
    if (input.empty() || input.size() % 4 || input.size() > 131072)
    {
        throw std::invalid_argument("invalid base64 length");
    }
    std::vector<std::byte> result(input.size());
    int size = EVP_DecodeBlock(
        reinterpret_cast<unsigned char*>(result.data()),
        reinterpret_cast<const unsigned char*>(input.data()),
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
    const std::span<const std::byte> first(reinterpret_cast<const std::byte*>("hello"), 5);
    // Early data beyond the ticket's allowance follows the handshake, as with BoringSSL's SSL_write.
    std::span<const std::byte> after_handshake;
    if (!o.server && resuming && o.resume_writes_first)
    {
        const auto early_size = std::min<std::size_t>(first.size(), session.early_write_capacity());
        auto early = session.write_early(first.first(early_size));
        after_handshake = first.subspan(early_size);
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
        tls::session_output result;
        std::exception_ptr failure;
        try
        {
            result = session.receive({reinterpret_cast<const std::byte*>(input.data()), size});
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        if (failure)
        {
            // Report the failure to the runner with the alert PACE chose, as a real endpoint does.
            auto alert = session.take_pending_alert();
            if (!alert.empty())
            {
                co_await socket.write_all(std::as_bytes(std::span(alert)));
                // Read until the runner closes, so that closing with its later records unread does not reset the
                // connection before it reads the alert.
                try
                {
                    co_await socket.shutdown_write();
                    while (co_await socket.read_some(input))
                    {
                    }
                }
                catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the alert is already sent.
                {
                }
            }
            std::rethrow_exception(failure);
        }
        auto send = [&](std::vector<std::byte> data) -> task<void>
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
                octet ^= std::byte{0xff};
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
            if (!after_handshake.empty())
            {
                co_await send(session.write(after_handshake));
            }
            if (o.writes_first)
            {
                co_await send(
                    session.write(std::span<const std::byte>(reinterpret_cast<const std::byte*>("hello"), 5))
                );
            }
            if (o.shuts_down)
            {
                co_await send(session.close_notify());
            }
        }
        for (auto& octet : result.application)
        {
            octet ^= std::byte{0xff};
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
                o.send_sni = true;
            }
            else if (arg == "-select-alpn")
            {
                cfg.alpn = {value()};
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
            else if (arg == "-curves")
            {
                const auto group = std::stoul(value());
                if (group != 23 && group != 24 && group != 29 && group != 0x11ec)
                {
                    return 89;
                }
                cfg.groups.push_back(static_cast<crypto::named_group>(group));
            }
            else if (arg == "-tls13-ciphers")
            {
                const auto id = std::stoul(value());
                if (id < 0x1301 || id > 0x1303)
                {
                    return 89;
                }
                cfg.tls13_ciphers.push_back(
                    std::array{
                        crypto::cipher::aes_128_gcm,
                        crypto::cipher::aes_256_gcm,
                        crypto::cipher::chacha20_poly1305
                    }[id - 0x1301]
                );
            }
            else if (arg == "-no-tls1" || arg == "-no-tls11")
            { /* PACE never negotiates TLS 1.0 or 1.1. */
            }
            else if (arg == "-no-tls12" || arg == "-no-tls13")
            {
                (arg == "-no-tls12" ? o.no_tls12 : o.no_tls13) = true;
            }
            else if (arg == "-require-any-client-certificate")
            {
                o.client_auth = tls::client_authentication::require;
            }
            else if (arg == "-advertise-alpn")
            {
                // A wire-format protocol list: each name follows its one-byte length.
                const auto list = value();
                for (std::size_t at = 0; at < list.size();)
                {
                    const std::size_t size = static_cast<unsigned char>(list[at]);
                    if (!size || at + 1 + size > list.size())
                    {
                        return 89;
                    }
                    cfg.alpn.push_back(list.substr(at + 1, size));
                    at += 1 + size;
                }
            }
            else if (arg == "-ocsp-response")
            {
                cfg.ocsp_staple = decode64(value());
            }
            else if (arg == "-pace-group")
            {
                cfg.groups = {static_cast<crypto::named_group>(std::stoul(value()))};
            }
            else if (arg == "-pace-tls13-cipher")
            {
                auto id = std::stoul(value());
                if (id < 0x1301 || id > 0x1303)
                {
                    throw std::invalid_argument("invalid TLS 1.3 suite");
                }
                cfg.tls13_ciphers = {std::array{
                    crypto::cipher::aes_128_gcm,
                    crypto::cipher::aes_256_gcm,
                    crypto::cipher::chacha20_poly1305
                }[id - 0x1301]};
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
        if (o.no_tls12 && o.no_tls13)
        {
            return 89;
        }
        if (o.no_tls12 || o.no_tls13)
        {
            cfg.version = o.no_tls12 ? tls::protocol_version::tls13 : tls::protocol_version::tls12;
        }
        if (o.server && (o.verify || o.client_auth))
        {
            // BoringSSL's -verify-peer asks for a certificate; the shim's verification callback accepts any chain.
            cfg.client_auth = o.client_auth.value_or(tls::client_authentication::request);
            cfg.verify_peer = [](const crypto::certificate_chain&) { return true; };
        }
        if (o.server || !o.chain.empty())
        {
            cfg.identity = crypto::credentials::from_pem_files(o.chain, o.key);
        }
        if (o.server)
        {
            cfg.tickets = std::make_shared<tls::ticket_keys>();
            if (!o.expect_sni.empty())
            {
                cfg.select_identity = [&](std::string_view sni, std::span<const std::byte>)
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
            if (!o.send_sni)
            {
                // As the BoringSSL shim: SNI only with -host-name. "localhost" stays the verified name.
                cfg.server_name = "";
            }
            if (o.verify)
            {
                auto store = std::make_shared<crypto::trust_store>(pace::crypto::trust_roots::none);
                for (auto& cert : crypto::certificates_from_pem(load(o.root)))
                {
                    store->add_root(cert);
                }
                cfg.trust = store;
            }
            cfg.on_ticket = [&](auto ticket)
            {
                if (o.ticket_early && !ticket->max_early_data())
                {
                    throw std::runtime_error("ticket missing early data allowance");
                }
                cfg.resume = std::move(ticket);
            };
        }
        if (!o.port)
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
