// Standard-library headers precede the import; no PACE headers in this TU.
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
import pace;

pace::task<int> module_header_task(pace::io_context&);
pace::http::response module_header_response(pace::http::request);
bool module_version_matches();
#ifdef PACE_HAS_WEBRTC
pace::webrtc::data_channel_options module_header_delivery();
#endif

int main()
{
    static_assert(!std::is_copy_constructible_v<pace::task<int>>);
#ifdef PACE_HAS_HTTP_CLIENT
    static_assert(std::is_same_v<decltype(pace::http::get(std::string{})), pace::http::response>);
#endif
    if (!module_version_matches() || pace::version() != pace::header_version)
    {
        return 1;
    }
    pace::runtime workers(2);
    workers.stop();
    workers.run();
    return pace::run(
        [](pace::io_context& io) -> pace::task<int>
        {
            if (&pace::this_context() != &io)
            {
                throw std::runtime_error("context affinity");
            }
            if (co_await module_header_task(io) != 42)
            {
                throw std::runtime_error("task ABI");
            }
            (void)pace::to_string(io.backend());
            (void)co_await pace::this_task::cancellation();
            co_await pace::sleep_for(std::chrono::milliseconds(0));
            co_await pace::yield();
            pace::tcp::listener listener(io, {"127.0.0.1", 0});
            auto client = co_await pace::tcp::connect(listener.local_endpoint(), {.context = &io});
            auto accepted = co_await listener.accept();
            if (!client.is_open() || !accepted.is_open())
            {
                throw std::runtime_error("TCP connection");
            }
            pace::udp::socket datagrams(io, {"127.0.0.1", 0});
            pace::http::router routes;
            routes.get("/module", module_header_response);
            pace::http::request request;
            request.method = "GET";
            request.target = "/module";
            const auto response = co_await routes(std::move(request));
            if (response.body != "/module")
            {
                throw std::runtime_error("response ABI");
            }
#ifdef PACE_HAS_HTTP_CLIENT
            pace::http::client pool(io);
            auto url_task = pace::http::async_get(pace::http::protocol::http2, "http://127.0.0.1/");
            (void)url_task;
#endif
#ifdef PACE_HAS_HTTP1
            pace::http1::app app;
            app.get("/", [] { return pace::http::text("module"); });
            pace::http1::connection http(std::move(client));
            // pace.gateway exports the multi-protocol app; serve() validates before it returns a task.
            pace::http::app server;
            server.site({"module.example"}).get("/", [] { return pace::http::text("site"); });
            server.listen({"127.0.0.1", 0}, {.https_redirect = pace::http::https_redirect_options{.port = 8443}});
            static_assert(std::is_same_v<decltype(server.serve()), pace::task<void>>);
            static_assert(std::is_same_v<decltype(pace::http::run_options{}.workers), std::size_t>);
#ifdef PACE_HAS_TLS
            static_assert(std::is_same_v<decltype(pace::http::tls_listen_options{}.tls), pace::tls::config>);
#endif
#ifdef PACE_HAS_HTTP3
            static_assert(std::is_same_v<
                          decltype(pace::http::http3_listen_options{}.alt_svc_max_age),
                          std::optional<std::chrono::seconds>>);
#endif
            server.stop();
#endif
#ifdef PACE_HAS_WEBSOCKET
            static_assert(pace::byte_stream<pace::websocket::message_stream<pace::tcp::stream>>);
            pace::websocket::stream websocket(std::move(accepted), pace::websocket::role::server);
#endif
#ifdef PACE_HAS_TLS
            pace::tls::config tls{
                .trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none),
                .client_auth = pace::tls::client_authentication::request
            };
            static_assert(std::derived_from<pace::tls::ech_retry_error, std::system_error>);
#endif
#ifdef PACE_HAS_P2P
            auto ice = pace::p2p::make_credentials();
            pace::p2p::remote_candidates trickle(ice);
            trickle.finish();
            if (!trickle.complete() || trickle.ice().ufrag != ice.ufrag)
            {
                throw std::runtime_error("P2P module");
            }
#endif
#ifdef PACE_HAS_WEBRTC
            static_assert(std::is_same_v<pace::webrtc::ice_options, pace::p2p::ice_options>);
            auto delivery = module_header_delivery();
            pace::webrtc::remote_session peer;
            peer.close();
            if (delivery.ordered || delivery.max_retransmits != 0 || delivery.max_packet_lifetime || !peer.closed())
            {
                throw std::runtime_error("WebRTC module ABI");
            }
#endif
#ifdef PACE_HAS_DNS
            pace::dns::resolver dns(io, {.servers = {"127.0.0.1:53"}, .tries = 2});
            const std::error_code missing = pace::dns::errc::not_found;
            if (missing.category() != pace::dns::error_category() || &dns.context() != &io)
            {
                throw std::runtime_error("DNS module");
            }
            const pace::dns::resolution local = co_await pace::dns::async_resolve("127.0.0.1");
            if (local.addresses.size() != 1)
            {
                throw std::runtime_error("DNS lookup");
            }
#endif
#ifdef PACE_HAS_PROXY
            static_assert(pace::proxy::authentication_policy<pace::proxy::authentication<pace::proxy::no_auth>>);
            pace::proxy::server_options socks{.allowed_commands = {pace::proxy::command::connect}};
            socks.authorize = [](const pace::proxy::access_request&) { return pace::proxy::access_decision{}; };
            const pace::proxy::chain route;
            const pace::proxy::connect_options through{.proxy = route};
            // pace.net and pace.tls export the proxied overloads with the rest of their overload sets.
            static_assert(std::is_same_v<
                          decltype(pace::tcp::connect(pace::tcp::endpoint{}, through)),
                          pace::task<pace::proxy::stream>>);
#ifdef PACE_HAS_TLS
            static_assert(std::is_same_v<
                          decltype(pace::tls::connect(pace::tcp::endpoint{}, std::string{}, through)),
                          pace::task<pace::tls::stream>>);
#endif
            const std::error_code denied = pace::proxy::reply::denied;
            namespace wire = pace::proxy::socks5::wire;
            const auto frame = wire::encode_request(pace::proxy::command::connect, {"127.0.0.1", 80});
            if (wire::decode_request(frame).target.port != 80 || !denied || !through.proxy.get().empty()
                || pace::proxy::role::client == pace::proxy::role::server)
            {
                throw std::runtime_error("proxy module");
            }
#endif
#ifdef PACE_HAS_QUIC
            pace::quic::transport_options transport{
                .versions = {pace::quic::version::v1},
                .idle_timeout = std::chrono::seconds(20)
            };
            pace::quic::connection quic(io, pace::tls::config{}, transport);
            static_assert(pace::quic::policy_set<pace::quic::default_policies>);
            static_assert(std::derived_from<pace::quic::listener, pace::quic::listener_base>);
            pace::quic::connection_base& base = quic;
            (void)base.negotiated_version();
#endif
#ifdef PACE_HAS_HTTP2
            pace::http2::limits h2;
            (void)h2;
#endif
#ifdef PACE_HAS_HTTP3
            pace::http3::limits h3;
            (void)h3;
#endif
            co_return 0;
        }
    );
}
