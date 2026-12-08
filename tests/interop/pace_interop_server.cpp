// One PACE process that exposes every enabled server-side protocol for external interop peers
// (curl, h2spec, h3spec, openssl s_client, websocket clients...). tests/interop/run_interop.py
// starts it, reads the endpoint map from the first line of stdout, and drives the peers.
//
//     pace_interop_server <certificate directory>
//
// The first stdout line is JSON such as {"http1": 40001, "h2c": 40002, "h2": 40003, ...}. The
// process serves until it is killed or stdin reaches EOF.
//
// Every HTTP endpoint answers:
//     GET  /              200 "hello from PACE\n"
//     POST /echo          200 with the request body
//     GET  /status/<n>    status n with an empty body
//     anything else       404

#include <pace/net/tcp.hpp>
#include <pace/runtime/runtime.hpp>
#ifdef PACE_HAS_HTTP1
#include <pace/gateway.hpp>
#include <pace/http1/protocol.hpp>
#endif
#ifdef PACE_HAS_HTTP2
#include <pace/http2/protocol.hpp>
#endif
#ifdef PACE_HAS_HTTP3
#include <pace/http3/protocol.hpp>
#include <pace/quic/connection.hpp>
#endif
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif
#ifdef PACE_HAS_WEBSOCKET
#include <pace/websocket/stream.hpp>
#endif

#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>

#include <fstream>
#include <iterator>
#endif

#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace
{
#if defined(PACE_HAS_HTTP1) || defined(PACE_HAS_HTTP2) || defined(PACE_HAS_HTTP3)
pace::task<pace::http::response> respond(pace::http::request request)
{
    pace::http::response response;
    if (request.target == "/" && (request.method == "GET" || request.method == "HEAD"))
    {
        response.body = "hello from PACE\n";
    }
    else if (request.target == "/echo" && request.method == "POST")
    {
        response.body = std::move(request.body);
    }
    else if (request.target.starts_with("/status/"))
    {
        try
        {
            response.status = std::stoi(request.target.substr(8));
        }
        catch (const std::exception&)
        {
            response.status = 400;
        }
    }
    else
    {
        response.status = 404;
        response.body = "not found\n";
    }
    co_return response;
}
#endif

#if defined(PACE_HAS_TLS) && defined(PACE_HAS_HTTP1)
pace::task<void> native_https(pace::tcp::listener& listener, pace::tls::config cfg)
{
    for (;;)
    {
        auto socket = co_await listener.accept();
        listener.context().spawn(
            [](pace::tcp::stream socket, pace::tls::config cfg) -> pace::task<void>
            {
                try
                {
                    pace::tls::stream stream(std::move(socket), cfg);
                    co_await stream.handshake();
                    co_await pace::http1::serve_connection(
                        std::move(stream),
                        [](pace::http::request req) -> pace::task<pace::http::response>
                        { co_return co_await respond(std::move(req)); }
                    );
                }
                catch (const std::exception& e)
                {
                    std::cerr << "Native HTTPS peer: " << e.what() << '\n';
                }
            }(std::move(socket), cfg)
        );
    }
}
#endif

#ifdef PACE_HAS_TLS
// TLS 1.3 post-handshake authentication: a request for /secret asks for a client certificate after the request has
// arrived (tlsfuzzer's --pha-as-reply), answers 200 when one verified and 403 otherwise; any other path answers 200.
pace::task<void> native_pha(
    pace::tcp::listener& listener,
    pace::tls::config cfg,
    pace::tls::client_authentication policy
)
{
    for (;;)
    {
        auto socket = co_await listener.accept();
        listener.context().spawn(
            [](pace::tcp::stream socket,
               pace::tls::config cfg,
               pace::tls::client_authentication policy) -> pace::task<void>
            {
                try
                {
                    pace::tls::stream stream(std::move(socket), std::move(cfg));
                    co_await stream.handshake();
                    std::string head;
                    std::array<char, 4096> buffer{};
                    while (head.find("\r\n\r\n") == std::string::npos)
                    {
                        const auto count = co_await stream.read_some(pace::as_writable_bytes(std::span(buffer)));
                        if (!count || head.size() + count > 8192)
                        {
                            co_return;
                        }
                        head.append(buffer.data(), count);
                    }
                    std::string status = "200 OK", body = "hello from PACE\n";
                    if (head.starts_with("GET /secret"))
                    {
                        const bool verified = stream.post_handshake_auth_available()
                                              && co_await stream.request_client_certificate(policy);
                        status = verified ? "200 OK" : "403 Forbidden";
                        body = verified ? "client certificate verified\n" : "no client certificate\n";
                    }
                    co_await pace::write(
                        stream,
                        "HTTP/1.0 " + status + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body
                    );
                    co_await stream.close_gracefully(std::chrono::seconds(1));
                }
                catch (const std::exception& e)
                {
                    std::cerr << "Native PHA peer: " << e.what() << '\n';
                }
            }(std::move(socket), cfg, policy)
        );
    }
}

// Raw TLS echo: one handshake, then echo bytes until the peer closes.
pace::task<void> tls_echo(pace::tcp::listener& listener, const pace::tls::config& configuration)
{
    while (true)
    {
        auto transport = co_await listener.accept();
        auto session = [](pace::tcp::stream transport, const pace::tls::config& configuration) -> pace::task<void>
        {
            try
            {
                auto stream = co_await pace::tls::accept(std::move(transport), configuration);
                char buffer[16 * 1024];
                while (const auto read = co_await stream.read_some(pace::as_writable_bytes(std::span<char>(buffer))))
                {
                    co_await stream.write_all(pace::as_bytes(std::string_view(buffer, read)));
                }
                co_await stream.close_gracefully();
            }
            catch (const std::exception&)
            {
            }
        };
        listener.context().spawn(session(std::move(transport), configuration));
    }
}
#endif

#ifdef PACE_HAS_WEBSOCKET
pace::task<void> websocket_echo(pace::tcp::listener& listener)
{
    while (true)
    {
        auto transport = co_await listener.accept();
        auto session = [](pace::tcp::stream transport) -> pace::task<void>
        {
            try
            {
                auto socket = co_await pace::websocket::accept(std::move(transport));
                while (auto message = co_await socket.receive())
                {
                    co_await socket.send(std::move(*message));
                }
            }
            catch (const std::exception&)
            {
            }
        };
        listener.context().spawn(session(std::move(transport)));
    }
}
#endif
} // namespace

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3)
    {
        std::cerr << "usage: pace_interop_server <certificate directory> [output test ECHConfigList]\n";
        return 2;
    }
    try
    {
        const std::filesystem::path certs(argv[1]);
        const auto certificate = (certs / "localhost.pem").string();
        const auto key = (certs / "localhost-key.pem").string();
        pace::io_context io;
        std::map<std::string, unsigned> ports;
        std::vector<std::unique_ptr<pace::tcp::listener>> listeners;
        [[maybe_unused]] auto listen = [&](const std::string& name)
        {
            listeners.push_back(std::make_unique<pace::tcp::listener>(io, pace::tcp::endpoint{"127.0.0.1", 0}));
            ports[name] = listeners.back()->local_endpoint().port;
            return std::ref(*listeners.back());
        };

#ifdef PACE_HAS_HTTP1
        io.spawn(pace::http1::serve(listen("http1"), respond));
#ifdef PACE_HAS_TLS
        auto load = [](const std::string& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                throw std::runtime_error("cannot read interop fixture");
            }
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        auto private_key = load(key);
        pace::tls::config native;
        native.identity = std::make_shared<pace::crypto::credentials>(
            pace::crypto::certificates_from_pem(load(certificate)),
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(private_key.data()), private_key.size())
        );
        native.alpn = {"http/1.1"};
        native.tickets = std::make_shared<pace::tls::ticket_keys>();
        io.spawn(native_https(listen("native_https"), native));
        if (argc == 3)
        {
            // The all-zero private key is public and only used by these loopback test peers.
            native.decryption_keys = {
                std::make_shared<pace::tls::ech_key>(1, "public.example", 64, std::array<std::byte, 32>{})
            };
            auto list = pace::tls::ech_config_list(native.decryption_keys);
            std::ofstream output(argv[2], std::ios::binary);
            output.write(reinterpret_cast<const char*>(list.data()), list.size());
            if (!output)
            {
                throw std::runtime_error("cannot write test ECHConfigList");
            }
            native.select_identity = [identity = native.identity](std::string_view name, std::span<const std::byte>)
            { return name == "localhost" ? identity : nullptr; };
            for (auto [name, suite] :
                 {std::pair{"native_ech_aes128", pace::crypto::cipher::aes_128_gcm},
                  {"native_ech_aes256", pace::crypto::cipher::aes_256_gcm},
                  {"native_ech_chacha", pace::crypto::cipher::chacha20_poly1305}})
            {
                auto restricted = native;
                restricted.tls13_ciphers = {suite};
                io.spawn(native_https(listen(name), std::move(restricted)));
            }
            io.spawn(native_https(listen("native_ech_https"), std::move(native)));
        }
#endif
#endif
#ifdef PACE_HAS_HTTP2
#ifdef PACE_HAS_HTTP1
        io.spawn(pace::gateway::serve_gateway(listen("h2c"), respond));
#else
        io.spawn(pace::http2::serve(listen("h2c"), respond));
#endif
#endif
#ifdef PACE_HAS_TLS
        std::vector<std::unique_ptr<pace::tls::config>> contexts;
        auto server_context = [&](std::vector<std::string> alpn)
        {
            contexts.push_back(std::make_unique<pace::tls::config>());
            pace::tls::use_certificate_chain(*contexts.back(), certificate, key);
            if (!alpn.empty())
            {
                contexts.back()->alpn = alpn;
            }
            return std::cref(*contexts.back());
        };
        io.spawn(tls_echo(listen("tls_echo"), server_context({})));
        {
            // Client certificates for post-handshake authentication chain to client-ca.pem when the directory has
            // one; otherwise any certificate within its validity period is accepted.
            pace::tls::config pha;
            pace::tls::use_certificate_chain(pha, certificate, key);
            pha.post_handshake_auth = true;
            pha.tickets = std::make_shared<pace::tls::ticket_keys>();
            if (std::filesystem::exists(certs / "client-ca.pem"))
            {
                pace::tls::load_verify_file(pha, certs / "client-ca.pem");
            }
            else
            {
                pha.verify_peer = [](const pace::crypto::certificate_chain&) { return true; };
            }
            io.spawn(native_pha(listen("native_pha"), pha, pace::tls::client_authentication::request));
            io.spawn(native_pha(listen("native_pha_required"), pha, pace::tls::client_authentication::require));
        }
#ifdef PACE_HAS_HTTP1
        io.spawn(pace::http1::serve(listen("https1"), server_context({"http/1.1"}), respond));
#endif
#ifdef PACE_HAS_HTTP2
#ifdef PACE_HAS_HTTP1
        io.spawn(pace::gateway::serve_gateway(listen("h2"), respond, {.tls = &server_context({"h2"}).get()}));
#else
        io.spawn(pace::http2::serve(listen("h2"), server_context({"h2"}), respond));
#endif
#endif
#endif
#ifdef PACE_HAS_WEBSOCKET
        io.spawn(websocket_echo(listen("websocket")));
#endif
#ifdef PACE_HAS_HTTP3
        pace::tls::config quic_context;
        quic_context.identity = pace::crypto::credentials::from_pem_files(certificate, key);
        quic_context.alpn = {"h3"};
        auto quic_listener = pace::quic::listen(io, {"127.0.0.1", 0}, quic_context);
        ports["h3"] = quic_listener.local_endpoint().port;
        io.spawn(pace::http3::serve(quic_listener, respond));
#endif

        std::string line = "{";
        for (const auto& [name, port] : ports)
        {
            line += (line.size() > 1 ? ", \"" : "\"") + name + "\": " + std::to_string(port);
        }
        std::cout << line << "}" << std::endl;

        // Stop when the runner closes stdin, so a killed runner never leaves a server behind.
        std::thread stdin_watch(
            [&io]
            {
                while (std::getchar() != EOF)
                {
                }
                io.stop();
            }
        );
        stdin_watch.detach();
        io.run();
    }
    catch (const std::exception& error)
    {
        std::cerr << "pace_interop_server: " << error.what() << '\n';
        return 1;
    }
}
