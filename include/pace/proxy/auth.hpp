#pragma once
#ifdef PACE_HAS_PROXY
#include <pace/net/tcp.hpp>
#include <pace/proxy/policy_callback.hpp>
#include <pace/proxy/stream.hpp>
#include <pace/runtime/operation.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

namespace pace::proxy
{
/// SOCKS5 handshake bounds. The sizes bound each frame either peer may send or receive; the timeouts bound method
/// negotiation, authentication and the command exchange. Sizes must be at least the protocol minimum and timeouts
/// positive.
struct handshake_options
{
    std::size_t max_greeting_bytes = 257;
    std::size_t max_auth_bytes = 65539;
    std::size_t max_request_bytes = 262;
    std::chrono::milliseconds negotiation_timeout{5000};
    std::chrono::milliseconds authentication_timeout{10000};
    std::chrono::milliseconds request_timeout{10000};
};

/// Which end of the SOCKS connection an authentication step runs on.
enum class role
{
    client,
    server
};

/// One SOCKS5 authentication method: a one-byte method `id` (0 to 254, distinct within a policy) and a const
/// `authenticate(stream&, role, std::size_t maximum)` that runs the method's subnegotiation with frames of at most
/// `maximum` bytes and returns the authenticated identity (empty for none). A method whose id is not 0 counts as
/// authenticating its peer.
template <class Method>
concept authentication_method = requires(const Method& method, stream& conn, role as, std::size_t maximum) {
    { Method::id } -> std::convertible_to<std::uint8_t>;
    { method.authenticate(conn, as, maximum) } -> std::same_as<task<std::string>>;
};

/// An authentication method whose subnegotiation depends on the command that follows, such as gss_method, which
/// protects UDP ASSOCIATE datagrams. authentication::negotiate passes the command as a fourth argument.
template <class Method>
concept command_aware_method =
    authentication_method<Method>
    && requires(const Method& method, stream& conn, role as, std::size_t maximum, command cmd) {
           { method.authenticate(conn, as, maximum, cmd) } -> std::same_as<task<std::string>>;
       };

/// A whole authentication policy, such as authentication<Methods...>: a const
/// `negotiate(stream&, role, handshake_options, command)` returning the identity, and a constant
/// `requires_authentication` that is true only when the policy rejects every unauthenticated peer. The SOCKS server
/// derives its open-relay check from it.
template <class Policy>
concept authentication_policy =
    requires(const Policy& policy, stream& conn, role as, handshake_options options, command cmd) {
        { policy.negotiate(conn, as, options, cmd) } -> std::same_as<task<std::string>>;
        { std::bool_constant<Policy::requires_authentication>{} };
    };

/// No authentication (method 0).
struct no_auth
{
    static constexpr std::uint8_t id = 0;

    task<std::string> authenticate(stream&, role, std::size_t) const
    {
        co_return std::string{};
    }
};

/// What a server's password check sees.
struct password_request
{
    credentials login{};
    /// The client: the socket peer, or the client a trusted PROXY header reports.
    tcp::endpoint source{};
};

/// RFC 1929 username and password (method 2). A client sends `login`; a server accepts the peers for which `verify`
/// answers true, and an empty `verify` rejects everyone. `verify` may be a plain function or a coroutine.
struct password_method
{
    static constexpr std::uint8_t id = 2;
    credentials login{};
    policy_callback<bool(const password_request&)> verify{};
    task<std::string> authenticate(stream& conn, role as, std::size_t maximum) const;
};

namespace detail
{
task<std::uint8_t> negotiate_method(stream& conn, role as, std::span<const std::byte> ids, std::size_t maximum);

// Checks a method with one readable message per requirement. Returns true, so a caller's static_assert adds no error.
template <class Method>
consteval bool check_authentication_method()
{
    constexpr bool has_id = requires {
        { Method::id } -> std::convertible_to<std::uint8_t>;
    };
    static_assert(
        has_id,
        "SOCKS5 authentication method: needs a constant `static constexpr std::uint8_t id` (the method number, 0 to "
        "254)"
    );
    constexpr bool has_authenticate = requires(const Method& method, stream& conn, role as, std::size_t maximum) {
        { method.authenticate(conn, as, maximum) } -> std::same_as<task<std::string>>;
    };
    static_assert(
        has_authenticate,
        "SOCKS5 authentication method: needs a const authenticate(stream&, role, std::size_t maximum) returning "
        "task<std::string>"
    );
    return true;
}

// The method's id, or 0 when it has none (check_authentication_method reports that).
template <class Method>
consteval std::uint8_t method_id()
{
    if constexpr (requires {
                      { Method::id } -> std::convertible_to<std::uint8_t>;
                  })
    {
        return Method::id;
    }
    else
    {
        return 0;
    }
}
} // namespace detail

/// An authentication policy offering `Methods` in constructor order; a server prefers the first method that the
/// client also offers. Keep the policy alive while negotiations are in progress.
template <class... Methods>
class authentication
{
    static_assert(sizeof...(Methods) > 0, "proxy::authentication needs at least one method");
    static_assert((detail::check_authentication_method<Methods>() && ...));

public:
    /// True when no method is no_auth (id 0): every peer must authenticate.
    static constexpr bool requires_authentication = ((detail::method_id<Methods>() != no_auth::id) && ...);

    explicit authentication(Methods... methods)
        : methods_(std::move(methods)...)
    {
    }

    /// Negotiates a method and runs it, each within its handshake timeout. `cmd` reaches command-aware methods.
    task<std::string> negotiate(
        stream& conn,
        role as,
        handshake_options options = {},
        command cmd = command::connect
    ) const
    {
        const std::array<std::byte, sizeof...(Methods)> ids{static_cast<std::byte>(detail::method_id<Methods>())...};
        auto selected = co_await with_deadline(
            deadline::after(options.negotiation_timeout),
            detail::negotiate_method(conn, as, ids, options.max_greeting_bytes)
        );
        task<std::string> work;
        auto choose = [&](const auto& method)
        {
            using method_type = std::remove_cvref_t<decltype(method)>;
            if (selected == detail::method_id<method_type>())
            {
                if constexpr (command_aware_method<method_type>)
                {
                    work = method.authenticate(conn, as, options.max_auth_bytes, cmd);
                }
                else if constexpr (authentication_method<method_type>)
                {
                    work = method.authenticate(conn, as, options.max_auth_bytes);
                }
            }
        };
        std::apply([&](const auto&... method) { (choose(method), ...); }, methods_);
        co_return co_await with_deadline(deadline::after(options.authentication_timeout), std::move(work));
    }

private:
    static_assert(sizeof...(Methods) <= 255);
    static_assert(
        []
        {
            std::array<bool, 255> used{};
            for (auto id : std::array<std::uint8_t, sizeof...(Methods)>{detail::method_id<Methods>()...})
            {
                if (id == 255 || used[id])
                {
                    return false;
                }
                used[id] = true;
            }
            return true;
        }(),
        "SOCKS5 authentication methods must have distinct IDs below 255"
    );
#ifndef PACE_HAS_SOCKS5_GSSAPI
    static_assert(
        ((detail::method_id<Methods>() != 1) && ...),
        "SOCKS5 GSS-API (method 1) needs the socks5_gssapi build option"
    );
#endif
    std::tuple<Methods...> methods_;
};

namespace detail
{
// Checks a policy with one readable message per requirement instead of a failed constraint. Returns true, so a
// caller's static_assert adds no error; callers use the policy only when it satisfies authentication_policy.
template <class Policy>
consteval bool check_authentication_policy()
{
    constexpr bool has_requires_authentication = requires { std::bool_constant<Policy::requires_authentication>{}; };
    static_assert(
        has_requires_authentication,
        "SOCKS5 authentication policy: needs a constant `static constexpr bool requires_authentication`, true only "
        "when every peer must authenticate (proxy::authentication<Methods...> provides it)"
    );
    constexpr bool has_negotiate =
        requires(const Policy& policy, stream& conn, role as, handshake_options options, command cmd) {
            { policy.negotiate(conn, as, options, cmd) } -> std::same_as<task<std::string>>;
        };
    static_assert(
        has_negotiate,
        "SOCKS5 authentication policy: needs a const negotiate(stream&, role, handshake_options, command) returning "
        "task<std::string>"
    );
    return true;
}
} // namespace detail
} // namespace pace::proxy
#endif
