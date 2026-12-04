#pragma once
#include <pace/proxy/stream.hpp>
#include <pace/runtime/operation.hpp>

#include <array>
#include <tuple>

namespace pace::proxy
{
struct handshake_limits
{
    std::size_t greeting_bytes = 257, auth_bytes = 65539, request_bytes = 262;
    std::chrono::milliseconds negotiation{5000}, authentication{10000}, request{10000};
};
enum class side
{
    client,
    server
};
template <class Method>
concept authentication_method = requires(const Method& method, stream& conn, side role, std::size_t maximum) {
    { Method::id } -> std::convertible_to<std::uint8_t>;
    { method.authenticate(conn, role, maximum) } -> std::same_as<task<std::string>>;
};

struct no_auth
{
    static constexpr std::uint8_t id = 0;

    task<std::string> authenticate(stream&, side, std::size_t) const
    {
        co_return std::string{};
    }
};

struct password_method
{
    static constexpr std::uint8_t id = 2;
    credentials login;
    std::function<task<bool>(const credentials&)> verify;
    task<std::string> authenticate(stream& conn, side role, std::size_t maximum) const;
};

using authenticator = std::function<task<std::string>(stream&, side, handshake_limits)>;

task<std::uint8_t> negotiate_method(stream& conn, side role, std::span<const std::byte> ids, std::size_t maximum);

/// Server preference follows constructor order. Own the policy while negotiations are in progress.
template <authentication_method... Methods>
class authentication
{
public:
    static constexpr bool requires_authentication = ((Methods::id != no_auth::id) && ...);

    explicit authentication(Methods... methods)
        : methods_(std::move(methods)...)
    {
    }

    task<std::string> negotiate(
        stream& conn,
        side role,
        handshake_limits limits = {},
        command cmd = command::connect
    ) const
    {
        const std::array<std::byte, sizeof...(Methods)> ids{static_cast<std::byte>(Methods::id)...};
        auto selected = co_await with_deadline(
            deadline::after(limits.negotiation),
            negotiate_method(conn, role, ids, limits.greeting_bytes)
        );
        task<std::string> work;
        auto choose = [&](const auto& method)
        {
            if (selected == std::remove_cvref_t<decltype(method)>::id)
            {
                if constexpr (requires { method.authenticate(conn, role, limits.auth_bytes, cmd); })
                {
                    work = method.authenticate(conn, role, limits.auth_bytes, cmd);
                }
                else
                {
                    work = method.authenticate(conn, role, limits.auth_bytes);
                }
            }
        };
        std::apply([&](const auto&... method) { (choose(method), ...); }, methods_);
        co_return co_await with_deadline(deadline::after(limits.authentication), std::move(work));
    }

private:
    static_assert(sizeof...(Methods) > 0 && sizeof...(Methods) <= 255);
    static_assert(
        []
        {
            std::array<bool, 255> used{};
            for (auto id : std::array<std::uint8_t, sizeof...(Methods)>{Methods::id...})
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
    static_assert(((Methods::id != 1) && ...));
#endif
    std::tuple<Methods...> methods_;
};
} // namespace pace::proxy
