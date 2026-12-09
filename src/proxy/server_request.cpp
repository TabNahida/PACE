#include <pace/runtime/channel.hpp>
#include <pace/runtime/sync.hpp>
#include "net/proxy_protocol.hpp"
#include "proxy/endpoints.hpp"
#include "proxy/fragment_queue.hpp"
#include "proxy/server_udp.hpp"
#include "proxy/stream_access.hpp"

#include <algorithm>
#include <array>
#include <exception>
#include <limits>

namespace pace::proxy
{
using namespace socks5::wire;

namespace
{
// The largest UDP payload over IPv4, and so the largest SOCKS5 relay packet sent unfragmented.
constexpr std::size_t udp_payload_limit = 65507;

bool wildcard(const std::string& host)
{
    return host == "0.0.0.0" || host == "::";
}

bool same_sender(const std::optional<udp::endpoint>& expected, const udp::endpoint& actual)
{
    return expected && expected->address == actual.address && expected->port == actual.port
           && expected->scope_id == actual.scope_id;
}

[[noreturn]] void cancelled()
{
    throw std::system_error(std::make_error_code(std::errc::operation_canceled));
}

// Answers a failed request with its reply code, unless the failure is a cancellation. A failure of the reply itself
// is dropped: the caller rethrows the original error.
task<void> answer_failure(stream& control, std::exception_ptr failure, std::chrono::milliseconds timeout)
{
    auto status = reply::failure;
    bool cancel = false;
    try
    {
        std::rethrow_exception(failure);
    }
    catch (const std::system_error& error)
    {
        cancel = error.code() == std::errc::operation_canceled;
        status = to_reply(error.code());
    }
    catch (...) // NOLINT(bugprone-empty-catch): any other failure is answered as a general failure
    {
    }
    if (cancel)
    {
        co_return;
    }
    auto wire = encode_reply(status, {});
    try
    {
        co_await with_deadline(deadline::after(timeout), pace::write(control, std::move(wire)));
        // The client may have sent more than was read (a request with an unknown address type cannot be framed).
        // Closing with unread input resets the connection on Windows, and the client can lose the reply: send FIN and
        // discard input for a short linger before closing.
        co_await control.close_gracefully();
    }
    catch (...) // NOLINT(bugprone-empty-catch): the original failure is what the caller reports
    {
    }
}
} // namespace

void detail::check_handshake_options(const handshake_options& options)
{
    const auto positive = [](std::chrono::milliseconds value) { return value.count() > 0; };
    if (options.max_greeting_bytes < 3 || options.max_auth_bytes < 2 || options.max_request_bytes < 10
        || !positive(options.negotiation_timeout) || !positive(options.authentication_timeout)
        || !positive(options.request_timeout))
    {
        throw std::invalid_argument("invalid SOCKS5 handshake options");
    }
}

task<stream> detail::accepted_stream(tcp::stream client, std::span<const std::byte> pre_read)
{
    const std::vector<std::byte> prefix(pre_read.begin(), pre_read.end());
    if (pace::detail::proxy_policy::pending(client))
    {
        co_await client.prepare_proxy_header();
    }
    co_return stream(std::move(client), prefix);
}

task<server_request> detail::read_request(stream control, std::string user, handshake_options options, deadline expires)
{
    std::exception_ptr failure;
    try
    {
        auto source = control.remote_endpoint();
        source.address = normalize_host(std::move(source.address));
        if (parse_ip(source.address).family == AF_INET)
        {
            source.family = address_family::ipv4;
        }
        const auto until = earlier(expires, deadline::after(options.request_timeout));
        const auto wire =
            co_await with_deadline(until, detail::read_frame(control, phase::request, options.max_request_bytes));
        auto request = decode_request(wire);
        co_return server_request{
            std::move(control),
            request.cmd,
            std::move(request.target),
            std::move(user),
            std::move(source)
        };
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    co_await answer_failure(control, failure, options.request_timeout);
    std::rethrow_exception(failure);
}

task<void> send_reply(stream& control, reply status, address bound)
{
    auto wire = encode_reply(status, bound);
    co_await pace::write(control, std::move(wire));
}

struct server_udp_association::state
{
    stream control;
    udp::socket socket;
    std::vector<std::string> sources;
    std::uint16_t declared_port = 0;
    // The client endpoint declared as an IP literal with a port, known from the request.
    std::optional<udp::endpoint> declared{};
    bool reassemble = true;
    bool open = true;
    // The endpoint the application accepted; datagrams from others are dropped.
    std::optional<udp::endpoint> client{};
    std::optional<udp::endpoint> fragment_sender{};
    fragment_queue assembly{};
    // A datagram's fragments leave together.
    async_mutex sending;
    // Receives a value once the association has ended.
    channel<int> ended;

    state(
        stream&& conn,
        udp::socket&& relay,
        std::vector<std::string>&& clients,
        const address& request,
        const tcp::endpoint& peer,
        bool whole
    )
        : control(std::move(conn))
        , socket(std::move(relay))
        , sources(std::move(clients))
        , declared_port(request.port)
        , reassemble(whole)
        , sending(control.context())
        , ended(control.context(), 1)
    {
        auto host = normalize_host(request.host);
        if (request.port && numeric(host) && !wildcard(host))
        {
            // A SOCKS address carries no IPv6 scope: a declared link-local address is on the control connection's link.
            const auto ip = parse_ip(host);
            const bool link_local = ip.family == AF_INET6 && ip.bytes[0] == 0xfe && (ip.bytes[1] & 0xc0U) == 0x80;
            declared = udp::endpoint{
                .address = std::move(host),
                .port = request.port,
                .scope_id = link_local ? peer.scope_id : 0U
            };
        }
    }

    void close() noexcept
    {
        open = false;
        socket.close();
        control.close();
    }

    // Whether the filter admits `sender`: a client address and the declared port, if any.
    [[nodiscard]] bool admits(const udp::endpoint& sender) const
    {
        return (!declared_port || declared_port == sender.port)
               && std::ranges::find(sources, normalize_host(sender.address)) != sources.end();
    }

    static task<void> monitor(std::shared_ptr<state> owner)
    {
        try
        {
            std::array<std::byte, 1> byte{};
            (void)co_await owner->control.read_some(byte);
        }
        catch (...) // NOLINT(bugprone-empty-catch): any failure of the control stream ends this association
        {           /* EOF, a reset and an application stream's own exception all end the association. */
        }
        // close() also ends the read above, so this reports every end of the association.
        owner->close();
        (void)owner->ended.try_send(1);
    }

    static task<client_datagram> receive(std::shared_ptr<state> owner)
    {
        for (;;)
        {
            if (!owner->open)
            {
                cancelled();
            }
            auto received = co_await as_result(owner->socket.receive());
            if (!owner->open)
            {
                cancelled();
            }
            auto packet = std::move(received).value();
            if (packet.truncated || (owner->client && !same_sender(owner->client, packet.sender))
                || !owner->admits(packet.sender))
            {
                continue;
            }
            try
            {
                auto plain = detail::stream_access::unprotect_packet(owner->control, packet.data);
                auto fragment = decode_udp(plain);
                if (fragment.sequence == 0)
                {
                    if (same_sender(owner->fragment_sender, packet.sender))
                    {
                        owner->assembly = {};
                    }
                    co_return client_datagram{
                        std::move(fragment.target),
                        {fragment.data.begin(), fragment.data.end()},
                        std::move(packet.sender)
                    };
                }
                if (!owner->reassemble)
                {
                    continue;
                }
                if (!same_sender(owner->fragment_sender, packet.sender))
                {
                    if ((fragment.sequence & 127U) != 1U)
                    {
                        continue;
                    }
                    owner->assembly = {};
                    owner->fragment_sender = packet.sender;
                }
                if (auto data = owner->assembly.push(owner->control.context(), fragment))
                {
                    co_return client_datagram{std::move(data->target), std::move(data->data), std::move(packet.sender)};
                }
            }
            catch (const std::system_error& error)
            {
                if (error.code() == std::errc::operation_canceled)
                {
                    throw;
                }
            }
        }
    }
};

server_udp_association::server_udp_association(std::shared_ptr<state> shared)
    : state_(std::move(shared))
    , io_(&state_->control.context())
{
    try
    {
        io_->spawn(state::monitor(state_));
    }
    catch (...)
    {
        close();
        throw;
    }
}

server_udp_association::~server_udp_association()
{
    close();
}

server_udp_association& server_udp_association::operator=(server_udp_association&& other) noexcept
{
    if (this != &other)
    {
        close();
        state_ = std::move(other.state_);
        io_ = other.io_;
    }
    return *this;
}

task<server_udp_association> detail::server_udp_access::open(
    server_request& request,
    const udp_relay_options& options,
    deadline expires,
    std::size_t max_reply
)
{
    if (request.cmd != command::udp_associate)
    {
        throw std::invalid_argument("server_udp_association needs a UDP ASSOCIATE request");
    }
    if (options.setup_timeout.count() <= 0)
    {
        throw std::invalid_argument("invalid SOCKS5 UDP relay options");
    }
    auto& control = request.control;
    // The caller's mistakes leave the request unanswered.
    auto local = options.local.value_or(udp::endpoint{control.local_endpoint().address, 0});
    if (local.address.empty())
    {
        throw std::invalid_argument("SOCKS5 UDP relay over a non-TCP control needs udp_relay_options::local");
    }
    const auto declared = normalize_host(request.target.host);
    auto client = wildcard(declared) ? normalize_host(request.source.address) : declared;
    if (client.empty())
    {
        throw std::invalid_argument("SOCKS5 UDP relay needs the client address in server_request::source");
    }
    std::optional<udp::socket> relay;
    std::vector<std::string> sources;
    std::exception_ptr failure;
    try
    {
        relay.emplace(control.context(), std::move(local));
        sources = co_await with_deadline(expires, resolve_addresses(std::move(client)));
        for (auto& source : sources)
        {
            source = normalize_host(std::move(source));
        }
        auto wire = encode_reply(reply::success, from_endpoint(relay->local_endpoint()));
        if (wire.size() > max_reply)
        {
            throw std::system_error(std::make_error_code(std::errc::message_size));
        }
        co_await with_deadline(expires, pace::write(control, std::move(wire)));
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    // Without a failure the relay socket is bound.
    if (!failure && relay)
    {
        co_return server_udp_association(
            std::make_shared<server_udp_association::state>(
                std::move(control),
                std::move(*relay),
                std::move(sources),
                request.target,
                request.source,
                options.reassemble
            )
        );
    }
    co_await answer_failure(control, failure, options.setup_timeout);
    std::rethrow_exception(failure);
}

task<void> detail::server_udp_access::ended(server_udp_association& association)
{
    const auto owner = association.state_;
    if (owner)
    {
        (void)co_await owner->ended.receive();
    }
}

task<server_udp_association> server_udp_association::open(server_request& request, udp_relay_options options)
{
    const auto expires = deadline::after(options.setup_timeout);
    co_return co_await detail::server_udp_access::open(
        request,
        options,
        expires,
        std::numeric_limits<std::size_t>::max()
    );
}

task<client_datagram> server_udp_association::receive()
{
    if (!state_)
    {
        cancelled();
    }
    // The frame owns the state, so moving the association while this waits is safe.
    return state::receive(state_);
}

bool server_udp_association::accept_client(const udp::endpoint& source)
{
    if (!state_)
    {
        return false;
    }
    auto& shared = *state_;
    if (shared.client)
    {
        return same_sender(shared.client, source);
    }
    if (!shared.admits(source))
    {
        return false;
    }
    shared.client = source;
    return true;
}

std::optional<udp::endpoint> server_udp_association::client_endpoint() const
{
    if (!state_)
    {
        return std::nullopt;
    }
    return state_->client ? state_->client : state_->declared;
}

task<received_datagram<address>> server_udp_association::receive_from(std::span<std::byte> buffer)
{
    auto item = co_await receive();
    (void)accept_client(item.source);
    const auto size = std::min(buffer.size(), item.data.size());
    std::copy_n(item.data.begin(), size, buffer.begin());
    co_return received_datagram<address>{size, std::move(item.target), size < item.data.size()};
}

task<std::size_t> server_udp_association::send_to(std::span<const std::byte> bytes, address peer)
{
    if (!state_)
    {
        cancelled();
    }
    const auto owner = state_;
    const auto held = co_await owner->sending.scoped_lock();
    if (!owner->open)
    {
        cancelled();
    }
    const auto client = owner->client ? owner->client : owner->declared;
    if (!client)
    {
        throw std::system_error(
            std::make_error_code(std::errc::not_connected),
            "the SOCKS5 UDP client endpoint is not known yet: accept_client() a datagram's source first"
        );
    }
    const auto packets =
        encode_udp(peer, bytes, detail::stream_access::packet_capacity(owner->control, udp_payload_limit));
    for (const auto& part : packets)
    {
        const auto wire = detail::stream_access::protect_packet(owner->control, part);
        co_await owner->socket.send(wire, *client);
    }
    co_return bytes.size();
}

udp::endpoint server_udp_association::local_endpoint() const
{
    return state_->socket.local_endpoint();
}

bool server_udp_association::is_open() const noexcept
{
    return state_ && state_->open;
}

io_context& server_udp_association::context() const noexcept
{
    return *io_;
}

void server_udp_association::close() noexcept
{
    if (state_)
    {
        state_->close();
    }
}
} // namespace pace::proxy
