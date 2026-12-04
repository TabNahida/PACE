#include <pace/proxy/auth.hpp>

#include <algorithm>
#include <stdexcept>

namespace pace::proxy
{
using namespace socks5::wire;

namespace
{
[[noreturn]] void denied()
{
    throw std::system_error(make_error_code(reply::denied), "SOCKS5 authentication");
}

task<void> send_pair(stream& conn, char version, char status, std::size_t maximum)
{
    if (maximum < 2)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size));
    }
    return pace::write(conn, std::string{version, status});
}
} // namespace

task<std::uint8_t> detail::negotiate_method(stream& conn, role as, std::span<const std::byte> ids, std::size_t maximum)
{
    std::uint8_t selected = 255;
    if (as == role::server)
    {
        try
        {
            selected = select_method(co_await detail::read_frame(conn, phase::greeting, maximum), ids);
        }
        catch (const std::system_error& error)
        {
            if (error.code() != std::errc::protocol_error && error.code() != std::errc::message_size)
            {
                throw;
            }
        }
        co_await send_pair(conn, 5, static_cast<char>(selected), maximum);
    }
    else
    {
        auto wire = greeting(ids);
        if (wire.size() > maximum)
        {
            throw std::invalid_argument("SOCKS5 greeting exceeds max_greeting_bytes");
        }
        co_await pace::write(conn, std::move(wire));
        auto selection = co_await detail::read_frame(conn, phase::selection, maximum);
        selected = std::to_integer<std::uint8_t>(selection[1]);
    }
    if (selected == 255 || std::ranges::find(ids, static_cast<std::byte>(selected)) == ids.end())
    {
        denied();
    }
    co_return selected;
}

task<std::string> password_method::authenticate(stream& conn, role as, std::size_t maximum) const
{
    if (as == role::client)
    {
        auto wire = encode_credentials(login);
        if (wire.size() > maximum)
        {
            throw std::invalid_argument("SOCKS5 credentials exceed max_auth_bytes");
        }
        co_await pace::write(conn, std::move(wire));
        auto status = co_await detail::read_frame(conn, phase::auth_status, maximum);
        if (status[1] != std::byte{0})
        {
            denied();
        }
        co_return login.username;
    }
    bool accepted = false;
    password_request supplied;
    try
    {
        supplied.login = decode_credentials(co_await detail::read_frame(conn, phase::credentials, maximum));
        if (verify)
        {
            supplied.source = conn.remote_endpoint();
            accepted = co_await verify(supplied);
        }
    }
    catch (const std::system_error& e)
    {
        if (e.code() == std::errc::operation_canceled || e.code() == std::errc::timed_out)
        {
            throw;
        }
    }
    co_await send_pair(conn, 1, accepted ? 0 : 1, maximum);
    if (!accepted)
    {
        denied();
    }
    co_return std::move(supplied.login.username);
}
} // namespace pace::proxy
