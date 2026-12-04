// HTTP/0.9 and HTTP/3 endpoints for the QUIC Interop Runner.
#include <pace/http3/protocol.hpp>
#include <pace/quic.hpp>
#include <pace/runtime.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace
{
using namespace pace;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

using peer = quic::connection;

std::string env(const char* name, const char* fallback)
{
    const auto value = std::getenv(name);
    return value ? value : fallback;
}

fs::path filename(const std::string& target)
{
    if (!target.starts_with('/') || target.size() < 2 || target.size() > 256
        || target.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.", 1)
               != target.npos
        || target == "/." || target == "/..")
    {
        throw std::invalid_argument("invalid interop file name");
    }
    return target.substr(1);
}

std::ifstream source(const std::string& target)
{
    std::ifstream file(fs::path(env("WWW", "/www")) / filename(target), std::ios::binary);
    if (!file)
    {
        throw std::runtime_error("requested interop file missing");
    }
    return file;
}

std::ofstream destination(const std::string& target)
{
    std::ofstream file;
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.open(fs::path(env("DOWNLOADS", "/downloads")) / filename(target), std::ios::binary);
    return file;
}

task<void> respond(quic::stream stream)
{
    std::array<char, 16384> bytes;
    std::string request;
    while (!request.ends_with("\r\n"))
    {
        auto count = co_await stream.read_some(as_writable_bytes(bytes));
        if (!count || count + request.size() > 512)
        {
            throw std::invalid_argument("invalid HQ request");
        }
        request.append(bytes.data(), count);
    }
    if (!request.starts_with("GET "))
    {
        throw std::invalid_argument("expected HQ GET");
    }
    auto file = source(request.substr(4, request.size() - 6));
    while (file)
    {
        file.read(bytes.data(), bytes.size());
        if (file.gcount())
        {
            co_await stream.write_all(std::as_bytes(std::span(bytes).first(file.gcount())));
        }
    }
    if (!file.eof())
    {
        throw std::runtime_error("interop file read failed");
    }
    co_await stream.shutdown_write();
    co_await stream.drain();
}

task<void> serve_hq(peer client)
{
    try
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                for (;;)
                {
                    (void)group.spawn(respond(co_await client.accept_stream()));
                }
            }
        );
    }
    catch (const std::system_error& e)
    {
        if (e.code() != std::errc::connection_aborted && e.code() != std::errc::operation_canceled)
        {
            std::cerr << e.what() << '\n';
        }
    }
}

task<void> serve(tls::config cfg, quic::transport_options transport, udp::endpoint local, bool h3)
{
    auto& io = this_context();
    if (h3)
    {
        quic::listener server(io, local, cfg, transport);
        co_await http3::serve(
            server,
            [](http::request request) -> task<http::response>
            {
                auto file = source(request.target);
                http::response reply;
                reply.body.assign(std::istreambuf_iterator<char>(file), {});
                co_return reply;
            }
        );
    }
    else
    {
        quic::listener server(io, local, cfg, transport);
        const auto test = env("TESTCASE", "");
        if (test == "connectionmigration")
        {
            const auto preferred = env(local.address == "::" ? "PREFERRED_IPV6" : "PREFERRED_IPV4", "");
            if (!preferred.empty())
            {
                server.set_preferred_address({preferred, 0});
            }
        }
        while (server.is_open())
        {
            try
            {
                io.spawn(serve_hq(co_await server.accept()));
            }
            catch (const std::system_error& e)
            {
                std::cerr << e.what() << '\n';
            }
        }
    }
}

task<void> download(quic::stream stream, std::string target, bool early, peer& connection, bool& update)
{
    if (!early)
    {
        auto request = "GET " + target + "\r\n";
        co_await stream.write_all(as_bytes(request));
    }
    co_await stream.shutdown_write();
    auto file = destination(target);
    std::array<char, 16384> buffer;
    while (auto n = co_await stream.read_some(as_writable_bytes(buffer)))
    {
        file.write(buffer.data(), n);
        if (update && connection.can_update_keys())
        {
            connection.update_keys();
            update = false;
        }
    }
    file.close();
}

task<void> fetch(
    tls::config tls,
    udp::endpoint remote,
    std::string host,
    std::vector<std::string> paths,
    const std::string& test,
    bool resumed
)
{
    auto cfg = tls;
    // qlog goes to QLOGDIR when the runner sets it.
    quic::transport_options transport{.qlog = quic::trace::qlog{}};
    cfg.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file(
        (fs::path(env("CERTS", "/certs")) / "ca.pem").string()
    );
    if (test == "v2")
    {
        transport.versions = {pace::quic::version::v2, pace::quic::version::v1};
        transport.initial_version = pace::quic::version::v1;
    }
    const auto handshake_timeout = test == "multiconnect" ? 90s : 30s;
    transport.handshake_timeout = handshake_timeout;
    if (test == "multiconnect")
    {
        transport.idle_timeout = handshake_timeout;
    }
    if (test == "http3")
    {
        peer client(this_context(), cfg, transport);
        co_await client.connect(remote, host);
        std::vector<http::request> requests;
        for (auto& path : paths)
        {
            requests.push_back({.method = "GET", .target = path});
        }
        auto replies = co_await http3::async_exchange(std::move(client), host, std::move(requests));
        for (std::size_t i = 0; i < paths.size(); ++i)
        {
            if (replies.at(i).status != 200)
            {
                throw std::runtime_error("HTTP/3 download failed");
            }
            auto out = destination(paths[i]);
            out.write(replies[i].body.data(), replies[i].body.size());
            out.close();
        }
        co_return;
    }
    peer client(this_context(), cfg, transport);
    std::vector<quic::stream> early;
    if (resumed && test == "zerortt")
    {
        std::vector<std::vector<std::byte>> requests;
        for (auto& path : paths)
        {
            const auto request = "GET " + path + "\r\n";
            const auto bytes = as_bytes(request);
            requests.emplace_back(bytes.begin(), bytes.end());
        }
        early = co_await client.connect_early_batch(remote, host, std::move(requests), quic::early_fin::finish);
        if (early.empty())
        {
            throw std::runtime_error("no 0-RTT request accepted");
        }
    }
    else
    {
        co_await client.connect(remote, host);
    }
    for (auto preferred : client.preferred_addresses())
    {
        auto local = client.local_endpoint();
        if (local.family != preferred.family)
        {
            local = {preferred.family == address_family::ipv4 ? "0.0.0.0" : "::", 0};
        }
        auto migration = co_await as_result(client.migrate(local, preferred));
        if (migration)
        {
            break;
        }
        if (migration.error() != std::errc::timed_out)
        {
            throw std::system_error(migration.error());
        }
    }
    if (resumed && !client.resumed())
    {
        throw std::runtime_error("session did not resume");
    }
    bool update = test == "keyupdate";
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            for (std::size_t i = 0; i < paths.size(); ++i)
            {
                const bool sent = i < early.size();
                auto stream = sent ? std::move(early[i]) : co_await client.open_stream();
                (void)group.spawn(download(std::move(stream), paths[i], sent, client, update));
            }
        }
    );
    if (update)
    {
        throw std::runtime_error("key update did not occur");
    }
    client.close();
}

task<void> fetch_connections(
    const tls::config& tls,
    const udp::endpoint& remote,
    const std::string& host,
    const std::vector<std::string>& paths,
    std::size_t& next
)
{
    while (next < paths.size())
    {
        std::vector<std::string> one{paths[next++]};
        co_await fetch(tls, remote, host, std::move(one), "multiconnect", false);
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const auto test = env("TESTCASE", "handshake");
        const bool server = env("ROLE", "client") == "server";
        const std::array<std::string_view, 12> supported{
            "handshake",
            "transfer",
            "chacha20",
            "retry",
            "resumption",
            "zerortt",
            "http3",
            "multiconnect",
            "v2",
            "ecn",
            "keyupdate",
            "connectionmigration"
        };
        if (std::ranges::find(supported, test) == supported.end())
        {
            return 127;
        }
        if (argc < 2 || (!server && argc < 5))
        {
            throw std::invalid_argument("expected port [numeric-address hostname /file ...]");
        }
        const auto port = std::stoul(argv[1]);
        if (!port || port > 65535)
        {
            throw std::invalid_argument("invalid port");
        }
        tls::config tls;
        tls.alpn = {test == "http3" ? "h3" : "hq-interop"};
        // Use a common key share that fits the ClientHello in one QUIC Initial.
        tls.groups = {crypto::named_group::x25519};
        if (test == "chacha20")
        {
            tls.tls13_ciphers = {crypto::cipher::chacha20_poly1305};
        }
        if (const auto path = std::getenv("SSLKEYLOGFILE"))
        {
            auto log = std::make_shared<std::ofstream>(path, std::ios::app);
            tls.key_log = [log](std::string_view line) { *log << line << std::endl; };
        }
        if (test == "zerortt")
        {
            tls.max_early_data = 65536;
        }
        if (server)
        {
            tls.tickets = std::make_shared<tls::ticket_keys>();
            auto cfg = tls;
            quic::transport_options transport{
                .handshake_timeout = test == "multiconnect" ? 90s : 30s,
                .qlog = quic::trace::qlog{}
            };
            if (test == "multiconnect")
            {
                transport.idle_timeout = 90s;
            }
            auto certs = fs::path(env("CERTS", "/certs"));
            cfg.identity =
                pace::crypto::credentials::from_pem_files((certs / "cert.pem").string(), (certs / "priv.key").string());
            transport.require_retry = test == "retry";
            if (test == "v2")
            {
                transport.versions = {pace::quic::version::v2, pace::quic::version::v1};
            }
            io_context io;
            for (auto address : {"0.0.0.0", "::"})
            {
                io.spawn(serve(cfg, transport, {address, static_cast<std::uint16_t>(port)}, test == "http3"));
            }
            io.run();
        }
        else
        {
            udp::endpoint remote{argv[2], static_cast<std::uint16_t>(port)};
            std::string host = argv[3];
            std::vector<std::string> paths(argv + 4, argv + argc);
            std::shared_ptr<const tls::session_ticket> ticket;
            tls.on_ticket = [&](auto value) { ticket = std::move(value); };
            run(
                [&](io_context&) -> task<void>
                {
                    if (test == "resumption" || test == "zerortt")
                    {
                        if (paths.size() < 2)
                        {
                            throw std::invalid_argument("resumption needs multiple requests");
                        }
                        std::vector<std::string> first{paths.front()};
                        co_await fetch(tls, remote, host, std::move(first), test, false);
                        paths.erase(paths.begin());
                        if (!ticket)
                        {
                            throw std::runtime_error("missing session ticket");
                        }
                        tls.resume = ticket;
                        co_await fetch(tls, remote, host, std::move(paths), test, true);
                    }
                    else if (test == "multiconnect")
                    {
                        constexpr std::size_t concurrency = 8;
                        std::size_t next = 0;
                        co_await with_task_group(
                            [&](task_group& group) -> task<void>
                            {
                                for (std::size_t i = 0; i < std::min(concurrency, paths.size()); ++i)
                                {
                                    (void)group.spawn(fetch_connections(tls, remote, host, paths, next));
                                }
                                co_return;
                            }
                        );
                    }
                    else
                    {
                        co_await fetch(tls, remote, host, std::move(paths), test, false);
                    }
                }
            );
        }
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
