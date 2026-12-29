#pragma once

#include <pace/http/header_map.hpp>
#include <pace/net/tcp.hpp>
#include <pace/runtime/task.hpp>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// Transport-independent messages shared by HTTP/1.1, HTTP/2 and HTTP/3.
namespace pace::http
{
namespace detail
{
struct proxy_observation;
struct route_snapshot;
struct path_binding;

// A reference lives either in the binding itself (owned) or in the
// server coroutine (borrowed). The request needs only one pointer.
struct path_reference
{
    const path_binding* binding;
    bool borrowed;
};

class path_match
{
    struct release
    {
        static void drop(const path_binding* binding) noexcept;

        void operator()(const path_reference* ref) const noexcept
        {
            if (!ref->borrowed)
            {
                drop(ref->binding);
            }
        }
    };

    std::unique_ptr<const path_reference, release> ptr_;

public:
    path_match() noexcept = default;
    explicit path_match(std::unique_ptr<path_binding> binding) noexcept;
    path_match(const path_match& other) noexcept;

    path_match(path_match&& other) noexcept
        : ptr_(std::move(other.ptr_))
    {
        // A handler taking request or request&& may save it beyond the call.
        if (ptr_ && ptr_->borrowed)
        {
            ptr_ = path_match(*this).ptr_;
        }
    }

    ~path_match() = default;

    path_match& operator=(path_match&& other) noexcept
    {
        if (this != &other)
        {
            ptr_ = path_match(std::move(other)).ptr_;
        }
        return *this;
    }

    path_match& operator=(const path_match& other) noexcept
    {
        if (this != &other)
        {
            ptr_ = path_match(other).ptr_;
        }
        return *this;
    }

    explicit operator bool() const noexcept
    {
        return ptr_ != nullptr;
    }

    const path_binding* operator->() const noexcept
    {
        return ptr_ ? ptr_->binding : nullptr;
    }

    class scope
    {
        path_match& slot_;
        const path_reference view_;

    public:
        scope(path_match& slot, const path_match& source) noexcept
            : slot_(slot)
            , view_{source.operator->(), true}
        {
            slot_.ptr_.reset(&view_);
        }

        scope(const scope&) = delete;
        scope& operator=(const scope&) = delete;

        ~scope()
        {
            if (slot_.ptr_.get() == &view_)
            {
                slot_.ptr_.reset();
            }
        }
    };
};
} // namespace detail

/// The URI scheme a connection serves: plain http or https over TLS.
enum class scheme
{
    http,
    https
};

/// Transport metadata shared by the requests on a connection.
struct connection_info
{
    bool secure = false;
    /// Default authority port from an explicit scheme. Zero uses the transport scheme.
    std::uint16_t authority_default_port = 0;
    std::string server_name{};
    std::optional<tcp::endpoint> peer{}, local{};
    std::shared_ptr<const proxy_protocol::header> proxy_header{};
};

/// The form of a received request-target (RFC 9112 section 3.2).
enum class target_form
{
    /// A path and optional query, such as "/a?b".
    origin,
    /// An absolute URI, such as "http://example.com/a?b", which a client sends to a forward proxy. HTTP/1 only.
    absolute,
    /// "host:port", the target of a CONNECT without a protocol.
    authority,
    /// "*", the target of a server-wide OPTIONS.
    asterisk
};

/// A complete, owned HTTP request, shared by HTTP/1, HTTP/2 and HTTP/3.
struct request
{
    /// Method token, case-sensitive.
    std::string method{};
    /// Origin-form target (path and query), never URL-decoded.
    std::string target{};
    /// "HTTP/1.0", "HTTP/1.1", "HTTP/2" or "HTTP/3"; an HTTP/1 client treats empty as "HTTP/1.1".
    std::string version{};
    /// Header fields other than the protocol-managed ones.
    header_map headers{};
    /// The complete de-framed body; may be binary.
    std::string body{};
    /// HTTP/1 only: keep the connection open after this exchange.
    bool keep_alive = true;
    /// Trailer fields, never merged into headers.
    header_map trailers{};
    /// HTTP/1 only: the body uses chunked transfer coding.
    bool chunked = false;
    /// Some bytes of this incoming request arrived as TLS early data (0-RTT), which an attacker can replay; servers
    /// answer 425 to unsafe methods. Set by HTTP/1 and HTTP/3 servers; always false on HTTP/2, whose servers do not
    /// accept early data.
    bool early_data = false;
    /// HTTP/2 extended CONNECT protocol. Empty on ordinary requests.
    std::string connect_protocol{};
    /// Downstream transport information, if supplied by the server.
    std::shared_ptr<const connection_info> connection{};
    /// Servers only: the form the request-target arrived in. An HTTP/1 server turns an absolute-form target into
    /// `target` in origin form (or "*" for an OPTIONS without path or query) plus Host, and reports `absolute` here.
    /// Clients ignore it.
    target_form form = target_form::origin;
    /// Absolute form only: the target's scheme in lower case ("http" or "https"); empty otherwise.
    std::string target_scheme{};
    /// Absolute form only: the target's authority as received (case and an explicit port kept), which replaces any
    /// Host field; empty otherwise.
    std::string target_authority{};
    /// Internal request-local gateway instrumentation. Empty on ordinary requests.
    std::shared_ptr<detail::proxy_observation> observation{};

    /// Matched route metadata. A saved request keeps its captures independently of the router.
    detail::path_match matched_path{};
    /// Internal live-router selection, pinned at the request head until dispatch.
    mutable std::shared_ptr<const detail::route_snapshot> route_snapshot{};

    /// Raw path before '?' (the target itself for CONNECT authority form or OPTIONS *).
    [[nodiscard]] std::string_view path() const noexcept
    {
        return std::string_view(target).substr(0, target.find('?'));
    }

    /// Raw query without '?'. No decoding or allocation.
    [[nodiscard]] std::string_view query() const noexcept
    {
        const auto start = target.find('?');
        return start == std::string::npos ? std::string_view{} : std::string_view(target).substr(start + 1);
    }

    /// Raw, undecoded segment, wildcard tail ("*") or named regular expression capture. Borrows from target.
    /// An unknown or unmatched name returns an empty view.
    [[nodiscard]] std::string_view path_param(std::string_view name) const;

    /// One-based parameter or group in declaration order. Zero denotes the whole matched path.
    [[nodiscard]] std::string_view path_capture(std::size_t index) const;

    /// The first header whose name matches ignoring ASCII case, or an empty view. Borrows from this request.
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept
    {
        return headers.get(name);
    }
};

/// A complete, owned HTTP response, shared by HTTP/1, HTTP/2 and HTTP/3.
struct response
{
    /// Status code; a server response must be in [200, 599].
    unsigned status = 200;
    /// The complete body.
    std::string body{};
    /// Sent as Content-Type (empty sends none); on a received response, the peer's Content-Type or empty.
    std::string content_type = "text/plain; charset=utf-8";
    /// Other header fields. Framing fields are managed by the protocol and must not be added. On a response a server
    /// sends, a Content-Type here replaces `content_type` (the first one, if there are several), and a Date replaces
    /// the one the server adds.
    header_map headers{};
    /// HTTP/1 only: close the connection after this response; on a received one, the connection is not reusable.
    bool close = false;
    /// The peer's version on a received response ("HTTP/1.0", "HTTP/1.1", "HTTP/2" or "HTTP/3"); empty on a
    /// response that was not received. Ignored on a server response.
    std::string version{};
    /// Trailer fields; HTTP/1 sends them only with chunked framing.
    header_map trailers{};
    /// HTTP/1 only: send the body with chunked transfer coding.
    bool chunked = false;
    /// Content-Length of the selected representation in a response to HEAD or a 304 response.
    std::optional<std::uint64_t> representation_length{};
    /// HTTP/3 only, under http3::serve_until_handoff(): a 2xx response with this set, returned by a buffered handler,
    /// switches the connection to the application protocol once it has been acknowledged. Ignored on other statuses,
    /// by the other servers and on a received response.
    bool handoff = false;

    /// Optional immutable storage for a buffered server reply. Keep the bytes unchanged while shared.
    /// A nonempty body takes precedence. Received responses always use body.
    std::shared_ptr<const std::string> shared_body{};

    /// Borrows the outgoing bytes from either form of storage.
    [[nodiscard]] std::string_view body_view() const noexcept
    {
        return body.empty() && shared_body ? std::string_view(*shared_body) : std::string_view(body);
    }

    /// Returns mutable storage, copying shared content when necessary. Leaves both body fields empty.
    [[nodiscard]] std::string take_body()
    {
        if (body.empty() && shared_body)
        {
            std::string result = *shared_body;
            shared_body.reset();
            return result;
        }
        shared_body.reset();
        return std::exchange(body, {});
    }

    /// The first header whose name matches ignoring ASCII case, or an empty view. Borrows from this response.
    [[nodiscard]] std::string_view header(std::string_view name) const noexcept
    {
        return headers.get(name);
    }
};

/// A handler exception on the request worker. The method and target borrow storage for the callback only.
struct handler_failure
{
    std::exception_ptr error;
    std::string_view method;
    std::string_view target;
    bool response_started = false;
};

/// Return a replacement before the final response starts. Returning nothing or throwing retains the default.
/// Disconnects and cancellation are not reported. Once started, the return value is ignored.
using handler_error_callback = std::function<std::optional<response>(const handler_failure&)>;

/// Receives an informational response head before the final response.
using response_head_handler = std::function<task<void>(const response&)>;

/// A response owning `body` with Content-Type text/plain; charset=utf-8. Nothing is escaped.
[[nodiscard]] inline response text(std::string body, unsigned status = 200)
{
    return {.status = status, .body = std::move(body)};
}

/// A response owning `body` with Content-Type text/html; charset=utf-8. Nothing is escaped.
[[nodiscard]] inline response html(std::string body, unsigned status = 200)
{
    return {.status = status, .body = std::move(body), .content_type = "text/html; charset=utf-8"};
}

/// A response owning `body` with Content-Type application/json. `body` is sent as given, not validated.
[[nodiscard]] inline response json(std::string body, unsigned status = 200)
{
    return {.status = status, .body = std::move(body), .content_type = "application/json"};
}

/// A peer violated HTTP or failed a request: a malformed, truncated or refused message, or one over a configured
/// limit. Thrown by clients and by the body readers of streaming handlers. A stream failure may leave its multiplexed
/// connection usable. Its code compares equal to std::errc::protocol_error, or to std::errc::message_size when the
/// peer exceeded a size or count limit. Transport errors are plain std::system_error.
class protocol_error : public std::system_error
{
public:
    /// A protocol violation described by `message`, with code std::errc::protocol_error.
    explicit protocol_error(const std::string& message)
        : std::system_error(std::make_error_code(std::errc::protocol_error), message)
    {
    }

    /// A peer failure with a more specific code, such as std::errc::message_size for a peer over a limit.
    protocol_error(std::errc code, const std::string& message)
        : std::system_error(std::make_error_code(code), message)
    {
    }
};

/// The peer refused a request it did not process. The caller may replay the request.
class request_refused : public protocol_error
{
public:
    using protocol_error::protocol_error;
};

} // namespace pace::http
