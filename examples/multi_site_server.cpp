// Two sites behind one http::app: HTTP/1.1 and HTTP/2 over TLS with a certificate per site chosen by SNI, HTTP/3
// with Alt-Svc where the build has it, and a cleartext port that redirects to https. Ctrl+C (SIGINT) or SIGTERM
// stops it gracefully; SIGHUP reloads the certificate files.
//
//   xmake run multi_site_server [certificate-directory]
//   curl --cacert tests/certs/sni-ca.pem --resolve a.example:8443:127.0.0.1 https://a.example:8443/
//   curl -i --resolve b.example:8080:127.0.0.1 http://b.example:8080/path
//
// The default certificates are PACE's public test fixtures (tests/certs/README.md): never deploy them.
#include <pace/gateway.hpp>

#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>

int main(int argc, char** argv)
{
    try
    {
        const std::filesystem::path certificates = argc > 1 ? argv[1] : "tests/certs";
        constexpr std::uint16_t http_port = 8080;
        constexpr std::uint16_t https_port = 8443;

        pace::http::app app;
        // The default site answers hosts no site claims; its certificate answers handshakes without a known SNI.
        app.certificate(certificates / "localhost.pem", certificates / "localhost-key.pem");
        app.get("/", [] { return pace::http::text("default site\n"); });
        app.site({"a.example", "*.a.example"})
            .certificate(certificates / "a.example.pem", certificates / "a.example-key.pem")
            .get(
                "/",
                [](pace::http::request request) { return pace::http::text("a.example over " + request.version + "\n"); }
            );
        app.site({"b.example"})
            .certificate(certificates / "b.example.pem", certificates / "b.example-key.pem")
            .get(
                "/",
                [](pace::http::request request) { return pace::http::text("b.example over " + request.version + "\n"); }
            );

        app.listen(
            {"127.0.0.1", http_port},
            {.https_redirect = pace::http::https_redirect_options{.port = https_port}}
        );
        pace::http::tls_listen_options secure;
#ifdef PACE_HAS_HTTP3
        secure.http3 = pace::http::http3_listen_options{};
#endif
        app.listen_tls({"127.0.0.1", https_port}, std::move(secure));

        app.run({
            .on_listening =
                [](std::span<const pace::tcp::endpoint> bound)
            {
                for (const auto& endpoint : bound)
                {
                    std::cout << "listening on " << endpoint.address << ':' << endpoint.port << '\n';
                }
            },
            .on_reload =
                [](std::exception_ptr error)
            {
                try
                {
                    if (error)
                    {
                        std::rethrow_exception(error);
                    }
                    std::cout << "certificates reloaded\n";
                }
                catch (const std::exception& failure)
                {
                    std::cerr << "certificate reload failed, keeping the previous ones: " << failure.what() << '\n';
                }
            },
        });
        std::cout << "stopped\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
