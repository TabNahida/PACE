#include "proxy/gss_context.hpp"
#ifdef PACE_HAS_SOCKS5_GSSAPI
namespace pace::proxy
{
namespace
{
std::string frame(char type, const std::string& token)
{
    if (token.size() > 65535)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size));
    }
    return std::string{1, type, static_cast<char>(token.size() >> 8), static_cast<char>(token.size())} + token;
}

std::string payload(std::string_view wire, char type)
{
    if (wire.size() < 4 || wire[1] != type || wire.size() != frame_size(phase::gss, wire))
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    return std::string(wire.substr(4));
}

task<void> establish(gss_context& ctx, stream& conn, side role, std::size_t maximum)
{
    std::string token;
    for (;;)
    {
        if (role == side::server)
        {
            token = payload(co_await read_frame(conn, phase::gss, maximum), 1);
        }
        auto [done, out] = ctx.step(std::exchange(token, {}));
        if (!out.empty() || role == side::server)
        {
            co_await pace::write(conn, frame(1, out));
            if (role == side::client)
            {
                token = payload(co_await read_frame(conn, phase::gss, maximum), 1);
                if (done && !token.empty())
                {
                    throw std::system_error(make_error_code(reply::denied));
                }
            }
        }
        if (done)
        {
            co_return;
        }
    }
}
} // namespace

task<std::string> gss_method::authenticate(stream& conn, side role, std::size_t maximum) const
{
    std::shared_ptr<gss_context> ctx;
    std::exception_ptr failure;
    try
    {
        ctx = std::make_shared<gss_context>(role, service);
        co_await establish(*ctx, conn, role, maximum);
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    if (failure)
    {
        if (role == side::server)
        {
            co_await pace::write(conn, std::string{1, static_cast<char>(255)});
        }
        std::rethrow_exception(failure);
    }
    const auto choice = static_cast<char>(level);
    auto send = [&]() { return pace::write(conn, frame(2, ctx->wrap(std::string(1, choice), false))); };
    if (role == side::client)
    {
        co_await send();
    }
    auto [encrypted, data] = ctx->unwrap(payload(co_await read_frame(conn, phase::gss, maximum), 2));
    if (encrypted || data.size() != 1 || static_cast<unsigned char>(data.front()) > 3)
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    if (role == side::server)
    {
        co_await send();
    }
    else if (data.front() != choice)
    {
        throw std::system_error(make_error_code(reply::denied), "unexpected GSS protection level");
    }
    if (level != protection::authentication)
    {
        conn.protect(
            [ctx, mode = level, select = encrypt](std::string_view plain)
            {
                bool conf = mode == protection::confidentiality
                            || (mode == protection::selective && (!select || select(plain)));
                return frame(3, ctx->wrap(std::string(plain), conf));
            },
            [ctx, mode = level](std::string_view wire)
            {
                auto [conf, plain] = ctx->unwrap(payload(wire, 3));
                if (mode != protection::selective && conf != (mode == protection::confidentiality))
                {
                    throw std::system_error(make_error_code(reply::denied));
                }
                return plain;
            },
            [ctx, mode = level](std::size_t mtu) -> std::size_t
            {
                if (mtu < 4)
                {
                    return 0;
                }
                const auto limit = ctx->capacity(mtu - 4, mode != protection::integrity);
                return mode == protection::selective ? std::min(limit, ctx->capacity(mtu - 4, false)) : limit;
            }
        );
    }
    co_return ctx->user;
}
} // namespace pace::proxy
#endif
