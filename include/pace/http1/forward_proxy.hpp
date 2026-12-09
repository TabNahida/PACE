#pragma once

#include <pace/http/authorization.hpp>
#include <pace/http/body.hpp>
#include <pace/http/types.hpp>
#include <pace/http1/protocol.hpp>
#include <pace/net/any_stream.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/io_context.hpp>
#include <pace/runtime/task.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <utility>

// An HTTP/1 forward-proxy server that hands each session to the application instead of connecting upstream.
namespace pace::http1
{
/// The destination of a forward-proxy request, as the client sent it: a host name or an IP literal (an IPv6 literal
/// without its brackets) and a port. The same fields as proxy::address, which it converts to field by field.
struct proxy_target
{
    std::string host{};
    std::uint16_t port = 0;
    bool operator==(const proxy_target&) const = default;
};

/// What a forward proxy's account check sees.
struct proxy_login
{
    /// The Basic credentials of the request's Proxy-Authorization field.
    http::basic_credentials credentials{};
    /// The client connection: its peer and local addresses and a trusted PROXY header.
    std::shared_ptr<const http::connection_info> connection{};
};

/// A forward proxy's account check: any callable that, given a `const proxy_login&`, returns bool or task<bool>
/// (true accepts the credentials). It is always called as a coroutine. Copies share the stored callable. An empty
/// check converts to false.
class proxy_account_check
{
public:
    proxy_account_check() noexcept = default;

    proxy_account_check(std::nullptr_t) noexcept // NOLINT(google-explicit-constructor): like std::function
    {
    }

    template <class Function>
    requires(
        !std::same_as<std::remove_cvref_t<Function>, proxy_account_check>
        && !std::same_as<std::remove_cvref_t<Function>, std::nullptr_t>
        && (std::same_as<std::invoke_result_t<const std::decay_t<Function>&, const proxy_login&>, task<bool>>
            || std::is_invocable_r_v<bool, const std::decay_t<Function>&, const proxy_login&>)
    )
    proxy_account_check(Function&& function) // NOLINT(google-explicit-constructor): assigned like std::function
    {
        using stored = std::decay_t<Function>;
        auto held = std::make_shared<const stored>(std::forward<Function>(function));
        if constexpr (std::same_as<std::invoke_result_t<const stored&, const proxy_login&>, task<bool>>)
        {
            call_ = [held](const proxy_login& login) { return call_async(held, login); };
        }
        else
        {
            call_ = [held](const proxy_login& login) { return completed(std::invoke(*held, login)); };
        }
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return static_cast<bool>(call_);
    }

    /// Runs the check. `login` must stay valid until the task completes. An empty check fails the task with
    /// std::bad_function_call.
    task<bool> operator()(const proxy_login& login) const
    {
        return call_(login);
    }

private:
    std::function<task<bool>(const proxy_login&)> call_;

    // The coroutine keeps the callable alive until it completes, even if every copy of the check is gone.
    template <class Stored>
    static task<bool> call_async(std::shared_ptr<const Stored> held, const proxy_login& login)
    {
        co_return co_await std::invoke(*held, login);
    }

    static task<bool> completed(bool accepted)
    {
        co_return accepted;
    }
};

/// Forward-proxy behaviour. Invalid values throw std::invalid_argument from serve_proxy's task.
struct proxy_server_options
{
    /// Limits, timeouts and admission of the request heads, as for serve_connection. They end when a session is
    /// handed over: the application bounds its sessions. `server.admit`, when set, runs before the proxy's checks.
    server_options server{};
    /// When set, every request needs a Basic Proxy-Authorization field that this check accepts; any other request
    /// is answered 407 with `Proxy-Authenticate: Basic realm="<realm>"`. Empty: no authentication.
    proxy_account_check verify{};
    /// The realm of the 407 challenge: printable ASCII without '"' or '\'.
    std::string realm = "proxy";
    /// CONNECT only. False: answer 200 before calling the handler. True: send nothing, and let the handler answer
    /// with proxy_request::answer once its outbound is connected, or with 502 or 504 when it failed.
    bool defer_connect_answer = false;
    /// Forward origin-form and asterisk-form requests (`GET /path` with Host, `OPTIONS *`), which are not proxy
    /// requests, to the authority of their Host field. False: answer them 400.
    bool forward_origin_form = false;
    /// Forward absolute-form `https://` requests, whose target port defaults to 443 and whose origin the application
    /// must reach over TLS itself. False: answer them 400.
    bool forward_https = false;
};

namespace detail
{
struct proxy_request_access;
} // namespace detail

/// One forward-proxy session, handed to the application after the request head. The proxy has connected nothing.
/// Move-only; it owns the client connection, which only answer() and into_stream() use.
class proxy_request
{
public:
    enum class kind
    {
        /// `CONNECT host:port`: a tunnel. After the 2xx answer the connection carries the client's bytes both ways.
        connect,
        /// An absolute-form request such as `GET http://host/path`: `forwarded_head` and the request's body go to
        /// the origin, and the origin's answer comes back.
        forward
    };

    proxy_request(proxy_request&&) noexcept = default;
    proxy_request& operator=(proxy_request&&) noexcept = default;
    proxy_request(const proxy_request&) = delete;
    proxy_request& operator=(const proxy_request&) = delete;
    /// Closes the connection unless into_stream() took it.
    ~proxy_request() = default;

    /// The kind of session.
    kind type = kind::connect;
    /// The destination as the client sent it. A forward request's port defaults from the scheme (80, or 443 for an
    /// https:// target), an origin-form request's from the connection (80, or 443 over TLS).
    proxy_target target{};
    /// The user name the account check accepted; empty without proxy_server_options::verify.
    std::string user{};
    /// Forward only: the request head for the origin, in origin form with Host first, without the hop-by-hop fields
    /// (Connection, the fields it names, Keep-Alive, Proxy-Connection, Proxy-Authorization, Proxy-Authenticate, TE,
    /// and Upgrade unless the request asks to upgrade), and with `Connection: close`, or `Connection: Upgrade` for
    /// an upgrade. Content-Length and Transfer-Encoding are kept, so the body is framed as received. Edit it before
    /// into_stream() to add fields such as Via or X-Forwarded-For; keep the request line and the framing fields,
    /// since the stream frames the body as the client sent it. Empty for CONNECT.
    std::string forwarded_head{};
    /// The request head as received (no body): method, version, header fields (Proxy-Authorization included),
    /// `form`, `target_scheme` and `target_authority`, and `connection` with the client's addresses. Informational:
    /// the session's framing was taken from it when the proxy took the connection over.
    http::request head{};

    /// Whether the client has its answer from the proxy: a CONNECT's 2xx, or any answer() call.
    [[nodiscard]] bool answered() const noexcept
    {
        return answered_;
    }

    /// Whether the session still holds an open connection: false after into_stream(), or once answer() ended it.
    [[nodiscard]] bool is_open() const noexcept
    {
        return connection_.is_open();
    }

    /// The context of the connection, which ran serve_proxy; run the session there.
    [[nodiscard]] io_context& context() const noexcept
    {
        return connection_.context();
    }

    /// Sends the proxy's own answer. For a CONNECT, a 2xx opens the tunnel; any other final status, and every status
    /// for a forward request, is a complete response with Content-Length (none for 204 and 304) and
    /// `Connection: close`, without its body for a HEAD request; the connection is then half-closed, briefly
    /// drained, and closed, ending the session. `reply.content_type`, when not empty, is sent as Content-Type unless
    /// `reply.headers` has one or the status has no body. Throws std::logic_error when answered() or the connection
    /// was taken or closed, and std::invalid_argument for a status outside 200 to 599, chunked coding or trailers, a
    /// body on a 2xx CONNECT, 204 or 304 answer, framing fields or an invalid field.
    task<void> answer(http::response reply);

    /// The session as one byte stream to relay to the outbound. CONNECT: the tunnel itself. Forward: reads deliver
    /// `forwarded_head`, then exactly the request body (by its Content-Length or chunked framing), then end of stream
    /// once the client closes; bytes the client sends after its request are discarded (more than 64 KiB end the
    /// session), so a pipelined or keep-alive request never reaches this origin. Writes take the origin's answer:
    /// each head is checked and rebuilt, 1xx heads pass (not to an HTTP/1.0 client), the final head loses
    /// Connection, the fields it names, Keep-Alive, Proxy-Connection, Upgrade, Proxy-Authenticate and
    /// Proxy-Authentication-Info and gains `Connection: close`, its body passes by its framing, and anything the
    /// origin sends after that is dropped. An upgrade request answered 101 becomes a tunnel both ways. `bounds`
    /// limits what is parsed: max_header_bytes, max_header_fields and max_informational_responses for the origin's
    /// heads, max_chunk_line_bytes, max_trailer_bytes and max_trailer_fields for chunked bodies. A malformed origin
    /// answer or request body closes the connection and fails the operation with http::protocol_error. Takes the
    /// connection and `forwarded_head`. Throws std::logic_error for a deferred CONNECT not yet answered or a
    /// connection taken or closed.
    [[nodiscard]] any_stream into_stream(limits bounds = {});

private:
    friend struct detail::proxy_request_access;

    explicit proxy_request(http::tunnel connection) noexcept
        : connection_(std::move(connection))
    {
    }

    http::tunnel connection_;
    bool answered_ = false;
    // The request's framing, taken at takeover.
    bool chunked_ = false;
    bool upgrade_ = false;
    bool head_request_ = false;
    bool http10_ = false;
    std::uint64_t content_length_ = 0;
};

/// Receives each forward-proxy session.
using proxy_handler = std::function<task<void>(proxy_request)>;

/// Serves forward-proxy requests on one HTTP/1 connection with the HTTP/1 server, which reads and validates each
/// head within `options.server` and answers malformed or refused ones (400, 407, 431, …) itself, keeping the
/// connection open when it can. The first CONNECT or forward request that passes becomes a proxy_request: its
/// connection is taken over, the server lets go of it, and `handle` runs; the call returns when `handle` does,
/// which may keep the request's connection in a task of its own. Returns without calling `handle` when the
/// connection ends first. Transport errors, expired timeouts, cancellation and exceptions from `handle` propagate.
/// Throws std::invalid_argument for an empty `handle` or invalid options.
task<void> serve_proxy(tcp::stream client, proxy_handler handle, proxy_server_options options = {});
/// serve_proxy that first replays `pre_read`, bytes already read from the connection (such as the byte a mixed
/// SOCKS and HTTP port peeked, or the prefix of a proxy::server_options::handoff). Copies `pre_read` before
/// returning.
task<void> serve_proxy(
    tcp::stream client,
    proxy_handler handle,
    proxy_server_options options,
    std::span<const std::byte> pre_read
);
#ifdef PACE_HAS_TLS
/// serve_proxy over a TLS connection whose handshake has completed (a proxy reached over https://); ALPN must be
/// http/1.1 or none.
task<void> serve_proxy(tls::stream client, proxy_handler handle, proxy_server_options options = {});
#endif
} // namespace pace::http1
