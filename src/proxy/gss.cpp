#include "proxy/gss_context.hpp"
#ifdef PACE_HAS_SOCKS5_GSSAPI
namespace pace::proxy
{
using namespace socks5::wire;

namespace
{
std::string frame(char type, const std::string& token, std::size_t maximum = 65539)
{
    if (token.size() > 65535 || token.size() + 4 > maximum)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size));
    }
    return std::string{1, type, static_cast<char>(token.size() >> 8), static_cast<char>(token.size())} + token;
}

std::string payload(std::string_view wire, char type)
{
    if (wire.size() < 4 || wire[1] != type || wire.size() != frame_size(phase::gss, as_bytes(wire)))
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    return std::string(wire.substr(4));
}

task<void> establish(gss_context& ctx, stream& conn, role as, std::size_t maximum)
{
    std::string token;
    for (;;)
    {
        if (as == role::server)
        {
            token = payload(as_string_view(co_await detail::read_frame(conn, phase::gss, maximum)), 1);
        }
        auto [done, out] = ctx.step(std::exchange(token, {}));
        if (!out.empty() || as == role::server)
        {
            co_await pace::write(conn, frame(1, out, maximum));
            if (as == role::client)
            {
                token = payload(as_string_view(co_await detail::read_frame(conn, phase::gss, maximum)), 1);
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

void gss_context::check_sequence(const std::optional<std::uint64_t>& sequence, bool datagram)
{
    if (!datagram)
    {
        if (!sequence_ && (!sequence || (last_stream_sequence_ && *sequence != *last_stream_sequence_ + 1)))
        {
            throw std::system_error(make_error_code(reply::denied), "invalid GSS stream sequence");
        }
        last_stream_sequence_ = sequence;
        return;
    }
    if (!sequence)
    {
        if (!replay_)
        {
            throw std::system_error(make_error_code(reply::denied), "missing GSS replay protection");
        }
        return;
    }
    if (last_stream_sequence_ && *sequence <= *last_stream_sequence_)
    {
        throw std::system_error(make_error_code(reply::denied), "invalid GSS datagram sequence");
    }
    if (!newest_packet_ || *sequence > *newest_packet_)
    {
        const auto advance = newest_packet_ ? *sequence - *newest_packet_ : 64;
        packet_window_ = (advance < 64 ? packet_window_ << advance : 0) | 1;
        newest_packet_ = sequence;
        return;
    }
    const auto age = *newest_packet_ - *sequence;
    if (age >= 64 || ((packet_window_ >> age) & 1U))
    {
        throw std::system_error(make_error_code(reply::denied), "stale GSS datagram");
    }
    packet_window_ |= std::uint64_t{1} << age;
}

task<std::string> gss_method::authenticate(stream& conn, role as, std::size_t maximum, command cmd) const
{
    std::shared_ptr<gss_context> ctx;
    std::exception_ptr failure;
    try
    {
        ctx = std::make_shared<gss_context>(as, service, cmd == command::udp_associate);
        co_await establish(*ctx, conn, as, maximum);
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    if (failure)
    {
        if (as == role::server && maximum >= 2)
        {
            co_await pace::write(conn, std::string{1, static_cast<char>(255)});
        }
        std::rethrow_exception(failure);
    }
    const auto choice = static_cast<char>(level);
    auto send = [&]() { return pace::write(conn, frame(2, ctx->wrap(std::string(1, choice), false), maximum)); };
    if (as == role::client)
    {
        co_await send();
    }
    auto frame_bytes = co_await detail::read_frame(conn, phase::gss, maximum);
    auto [encrypted, data] = ctx->unwrap(payload(as_string_view(frame_bytes), 2));
    if (encrypted || data.size() != 1 || static_cast<unsigned char>(data.front()) > 3)
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    if (as == role::server)
    {
        co_await send();
    }
    else if (data.front() != choice)
    {
        throw std::system_error(make_error_code(reply::denied), "unexpected GSS protection level");
    }
    if (level != gss_protection::authentication)
    {
        conn.protect(
            [ctx, mode = level, select = encrypt](std::string_view plain)
            {
                bool conf = mode == gss_protection::confidentiality
                            || (mode == gss_protection::selective && (!select || select(as_bytes(plain))));
                return frame(3, ctx->wrap(std::string(plain), conf));
            },
            [ctx, mode = level](std::string_view wire, bool datagram)
            {
                auto [conf, plain] = ctx->unwrap(payload(wire, 3), datagram);
                if (mode != gss_protection::selective && conf != (mode == gss_protection::confidentiality))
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
                const auto limit = ctx->capacity(mtu - 4, mode != gss_protection::integrity);
                return mode == gss_protection::selective ? std::min(limit, ctx->capacity(mtu - 4, false)) : limit;
            }
        );
    }
    co_return ctx->user;
}
} // namespace pace::proxy
#endif
