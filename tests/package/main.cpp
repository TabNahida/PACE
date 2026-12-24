// Links one entry point of every enabled module, so a missing or misordered library fails the build.
#include <pace/pace.hpp>
// Releases up to 1.0.0-beta.3 install no version header; a package built from this checkout must have it.
#if defined(PACE_PACKAGE_CURRENT) || __has_include(<pace/version.hpp>)
#include <pace/version.hpp>
#define PACE_PACKAGE_HAS_VERSION
#endif

#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>

#ifdef PACE_TEST_MSVC_PROXY
static_assert(_MSVC_LANG > 202002L && _M_X64 && _MSC_VER == 1952);
#if !defined(_DLL) || defined(_DEBUG)
#error Expected the release DLL runtime (/MD)
#endif
#endif

#ifdef PACE_TEST_CXX23
static_assert(__cplusplus > 202002L, "the application must use a newer language mode than the package");
#endif

int main()
{
#ifdef PACE_EXPECTED_PROFILE
    if (pace::to_string(pace::default_resource_profile()) != PACE_EXPECTED_PROFILE)
    {
        return 1;
    }
    pace::io_context reduced({}, pace::resource_profile::low_memory);
    if (reduced.profile() != pace::resource_profile::low_memory)
    {
        return 1;
    }
#endif
#ifdef PACE_TEST_MSVC_PROXY
    // Link and enter the optimized forward coroutine without relying on an external upstream.
    pace::gateway::reverse_proxy proxy("/api", {"h2c://127.0.0.1:80"});
    pace::http::request miss{.method = "GET", .target = "/outside", .version = "HTTP/1.1", .body = {}};
    if (pace::run(proxy(std::move(miss))).status != 404)
    {
        return 1;
    }
#endif
    int steps = 0;
    pace::run(
        [&]() -> pace::task<void>
        {
            co_await pace::yield();
            ++steps;
        }
    );
    pace::http::router routes;
#ifdef PACE_HAS_HTTP1
    pace::http::router host_routes;
    host_routes.get("/", [] { return pace::http::text("ok"); });
    routes.host("example.test", std::move(host_routes));
#else
    routes.get("/", [] { return pace::http::text("ok"); });
#endif
    pace::http::request request{.method = "GET", .target = "/", .version = {}, .body = {}};
    request.headers.push_back({"Host", "example.test"});
    if (pace::run(routes(std::move(request))).body != "ok")
    {
        return 1;
    }
    ++steps;
#ifdef PACE_HAS_HTTP_CLIENT
    pace::io_context client_io;
    pace::http::client pool(client_io);
    ++steps;
#endif
#ifdef PACE_HAS_HTTP1
    pace::http1::app app;
    app.get("/", [] { return pace::http::text("ok"); });
    ++steps;
#endif
#if defined(PACE_HAS_HTTP1) && defined(PACE_PACKAGE_CURRENT)
    // The multi-protocol app validates before it binds: without a listener, serve() throws at once.
    pace::http::app server;
#if __has_include(<pace/gateway/observer.hpp>)
    server.observe(std::make_shared<pace::gateway::observer>());
    if (pace::http::parse_listen_endpoint("[::1]:8443").port != 8443)
    {
        return 1;
    }
#endif
    server.site({"example.test"}).get("/", [] { return pace::http::text("ok"); });
    try
    {
        (void)server.serve();
    }
    catch (const std::invalid_argument&)
    {
        ++steps;
    }
#endif
#ifdef PACE_HAS_PROXY
    pace::proxy::chain route({"socks5h://127.0.0.1"});
    steps += !route.empty();
#endif
#ifdef PACE_HAS_TLS
#ifdef PACE_PACKAGE_LEGACY_TLS
    pace::tls::context tls_settings;
    ++steps;
#else
    pace::io_context tls_io;
    pace::tls::config tls_settings;
    pace::tls::stream tls_stream(tls_io, tls_settings);
    steps += &tls_stream.context() == &tls_io;
#endif
#endif
#ifdef PACE_HAS_DNS
    pace::io_context io;
    pace::dns::resolver resolver(io);
    ++steps;
#endif
#ifdef PACE_HAS_QUIC
    pace::io_context quic_io;
#ifdef PACE_QUIC_NGTCP2
    pace::quic::context settings;
    pace::quic::connection quic(quic_io, settings);
#else
    pace::quic::connection quic(quic_io, pace::tls::config{});
#endif
    ++steps;
#endif
// Servers take server_options from 1.0; published betas took limits.
#ifdef PACE_PACKAGE_CURRENT
#define PACE_PACKAGE_SERVER_OPTIONS(version) version::server_options
#else
#define PACE_PACKAGE_SERVER_OPTIONS(version) version::limits
#endif
#ifdef PACE_HAS_HTTP2
    static pace::task<void> (*volatile http2_serve)(
        pace::tcp::listener&,
        pace::http::handler,
        PACE_PACKAGE_SERVER_OPTIONS(pace::http2)
    ) = &pace::http2::serve;
    steps += http2_serve != nullptr;
#endif
#ifdef PACE_HAS_HTTP3
    static pace::task<void> (*volatile http3_serve)(
        pace::http3::transport_listener&,
        pace::http::handler,
        PACE_PACKAGE_SERVER_OPTIONS(pace::http3)
    ) = &pace::http3::serve;
    steps += http3_serve != nullptr;
#endif
#ifdef PACE_HAS_WEBTRANSPORT
    const pace::http::handler webtransport =
        pace::webtransport::accept_handler([](pace::webtransport::session&) -> pace::task<void> { co_return; });
    steps += static_cast<bool>(webtransport);
#endif
#ifdef PACE_PACKAGE_HAS_VERSION
    if (pace::version() != pace::header_version)
    {
        return 1;
    }
    std::cout << "PACE package version: " << pace::version().string << '\n';
#endif
    std::cout << "PACE package consumer: " << steps << " modules linked\n";
    return steps > 0 ? 0 : 1;
}
