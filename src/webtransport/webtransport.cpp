#include <pace/webtransport/session.hpp>

#ifdef PACE_HAS_WEBTRANSPORT
#include <pace/runtime/ascii.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "http/datagram.hpp"
#include "http/stream_exchange.hpp"
#include "http/url.hpp"
#include "http3/pool.hpp"
#include "http3/webtransport.hpp"
#include "quic/driver.hpp"
#include "webtransport/capsule.hpp"
#include "webtransport/fields.hpp"

#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <utility>

namespace pace::webtransport
{
namespace
{
using bridge_type = http3::detail::webtransport_bridge;
namespace h3wt = http3::webtransport_wire;

[[noreturn]] void session_ended()
{
    throw std::system_error(std::make_error_code(std::errc::connection_aborted), "WebTransport session ended");
}
} // namespace

struct stream::state : std::enable_shared_from_this<stream::state>
{
    quic::stream transport;
    // Bytes HTTP/3 read after the stream header, and whether the peer's FIN came with them.
    std::string prefix;
    std::size_t offset = 0;
    bool prefix_fin = false;
    bool read_done = false, write_done = false;
    // The header of a stream this side opened, and every byte written on it so far.
    std::uint64_t header_size = 0, written = 0;
    // The peer advertised reset_stream_at.
    bool reliable_reset = false;

    state(quic::stream value, std::string bytes, bool fin, std::uint64_t header = 0, bool reliable = false)
        : transport(std::move(value))
        , prefix(std::move(bytes))
        , prefix_fin(fin)
        , header_size(header)
        , written(header)
        , reliable_reset(reliable)
    {
        if (transport.is_unidirectional())
        {
            (transport.is_local() ? read_done : write_done) = true;
        }
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    ~state()
    {
        try
        {
            if (!write_done)
            {
                if (!reset_reliably(wire::to_http3_error(0), !read_done))
                {
                    transport.reset(wire::to_http3_error(0));
                }
            }
            else if (!read_done)
            {
                // The FIN already queued still delivers what was written; only refuse what the peer still sends.
                (void)quic::detail::driver::stop_read(transport, wire::to_http3_error(0));
            }
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): the connection has already ended
        {
        }
    }

    // Whether the peer has acknowledged as many bytes as the stream header has. QUIC acknowledges in order nearly
    // always, so this stands for the header itself.
    [[nodiscard]] bool header_acknowledged() const
    {
        // `written` counts exactly the bytes QUIC queued (stream::write_all queues through try_write), so the
        // difference is the acknowledged prefix.
        const auto pending = quic::detail::driver::pending_write_bytes(transport);
        return pending <= written && written - pending >= header_size;
    }

    // Resets the stream. Draft 17 section 4.4 resets with RESET_STREAM_AT and a Reliable Size that covers the header,
    // so that the peer learns which session a reset stream belonged to, and stops the receiving direction. Should
    // the peer lack reset_stream_at (sessions require it, so only a defensive path), a stream whose header may still
    // be unacknowledged is reset with RESET_STREAM once it is acknowledged.
    void abandon(std::uint64_t code, bool keep_header = true) noexcept
    {
        const bool reading = !read_done;
        read_done = write_done = true;
        if (reset_reliably(code, reading))
        {
            return;
        }
        try
        {
            if (keep_header && header_size && transport.is_local() && !header_acknowledged())
            {
                transport.context().spawn(reset_after_header(shared_from_this(), code));
                return;
            }
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): reset at once instead
        {
        }
        transport.reset(code);
    }

    // RESET_STREAM_AT keeping the header of a stream this side opened, and STOP_SENDING for a receiving direction
    // still in use; false when that is not possible and a plain reset is needed.
    bool reset_reliably(std::uint64_t code, bool reading) noexcept
    {
        if (!header_size || !transport.is_local() || !reliable_reset)
        {
            return false;
        }
        try
        {
            transport.reset_at(code, header_size);
            if (reading && !transport.is_unidirectional())
            {
                (void)quic::detail::driver::stop_read(transport, code);
            }
            return true;
        }
        catch (const std::exception&)
        {
            return false;
        }
    }

    static task<void> reset_after_header(std::shared_ptr<state> self, std::uint64_t code)
    {
        try
        {
            while (!self->header_acknowledged() && !self->transport.peer_stop())
            {
                co_await quic::detail::driver::wait_events(self->transport);
            }
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): the stream or connection has ended
        {
        }
        self->transport.reset(code);
    }
};

struct stream_access
{
    using state = stream::state;

    static stream make(std::shared_ptr<state> value) noexcept
    {
        return stream(std::move(value));
    }
};

stream::stream(std::shared_ptr<state> value) noexcept
    : state_(std::move(value))
{
}

stream::stream(stream&&) noexcept = default;

stream& stream::operator=(stream&& other) noexcept
{
    if (this != &other)
    {
        state_ = std::move(other.state_);
    }
    return *this;
}

stream::~stream() = default;

std::uint64_t stream::id() const noexcept
{
    return state_ ? state_->transport.id() : 0;
}

bool stream::is_unidirectional() const noexcept
{
    return state_ && state_->transport.is_unidirectional();
}

bool stream::is_local() const noexcept
{
    return state_ && state_->transport.is_local();
}

io_context& stream::context() const noexcept
{
    return state_->transport.context();
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    const auto current = state_;
    if (!current || (current->transport.is_unidirectional() && current->transport.is_local()))
    {
        throw std::logic_error("WebTransport stream cannot be read");
    }
    if (buffer.empty())
    {
        co_return 0;
    }
    if (current->offset < current->prefix.size())
    {
        const auto count = std::min(buffer.size(), current->prefix.size() - current->offset);
        std::copy_n(as_bytes(current->prefix).data() + current->offset, count, buffer.data());
        current->offset += count;
        if (current->offset == current->prefix.size())
        {
            current->prefix.clear();
            current->offset = 0;
        }
        co_return count;
    }
    if (current->prefix_fin)
    {
        // A RESET_STREAM_AT whose Reliable Size HTTP/3 already read also ends the stream there: a reset, not FIN.
        if (current->transport.peer_reset())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled), "WebTransport stream reset");
        }
        current->read_done = true;
        co_return 0;
    }
    const auto count = co_await current->transport.read_some(buffer);
    if (!count)
    {
        current->read_done = true;
    }
    co_return count;
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    const auto current = state_;
    if (!current || (current->transport.is_unidirectional() && !current->transport.is_local()))
    {
        throw std::logic_error("WebTransport stream cannot be written");
    }
    // Queue piece by piece so that `written` is exactly what QUIC has queued, which header_acknowledged() needs.
    while (!bytes.empty())
    {
        const auto count = quic::detail::driver::try_write(current->transport, bytes);
        current->written += count;
        bytes = bytes.subspan(count);
        if (!count)
        {
            co_await quic::detail::driver::wait_events(current->transport);
        }
    }
}

task<void> stream::shutdown_write()
{
    finish_write();
    co_return;
}

void stream::finish_write()
{
    if (!state_ || (state_->transport.is_unidirectional() && !state_->transport.is_local()))
    {
        throw std::logic_error("WebTransport stream cannot be written");
    }
    state_->transport.finish_write();
    state_->write_done = true;
}

void stream::reset(std::uint32_t code) noexcept
{
    if (state_)
    {
        state_->abandon(wire::to_http3_error(code));
    }
}

void stream::stop_sending(std::uint32_t code)
{
    if (!state_ || (state_->transport.is_unidirectional() && state_->transport.is_local()))
    {
        throw std::logic_error("WebTransport stream cannot be read");
    }
    (void)quic::detail::driver::stop_read(state_->transport, wire::to_http3_error(code));
    state_->read_done = true;
}

void stream::close() noexcept
{
    reset(0);
}

std::optional<std::uint32_t> stream::peer_reset() const noexcept
{
    if (!state_)
    {
        return std::nullopt;
    }
    const auto code = state_->transport.peer_reset();
    return code ? wire::from_http3_error(*code) : std::nullopt;
}

std::optional<std::uint32_t> stream::peer_stop() const noexcept
{
    if (!state_)
    {
        return std::nullopt;
    }
    const auto code = state_->transport.peer_stop();
    return code ? wire::from_http3_error(*code) : std::nullopt;
}

struct session::state : std::enable_shared_from_this<session::state>
{
    state(io_context& context, bool is_server, std::uint64_t session)
        : io(context)
        , server(is_server)
        , id(session)
        , events(context, 1)
        , ended_signal(context, 1)
        , finished_signal(context, 1)
        , released_signal(context, 1)
    {
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    ~state()
    {
        if (inbox && !inbox->ended)
        {
            inbox->on_capsule = {};
            inbox->on_finish = {};
        }
    }

    io_context& io;
    bool server;
    std::uint64_t id;
    std::optional<http::datagram_tunnel> tunnel;
    http::detail::datagram_inbox* inbox = nullptr;
    std::shared_ptr<bridge_type> bridge;
    http::request request;
    std::string protocol;
    // A client's connection, which the session owns.
    std::shared_ptr<http3::connection> connection;
    std::vector<std::weak_ptr<stream_access::state>> streams;
    // Wakes the pump; closed() waits on ended_signal (and on a client, released_signal, closed when the pump has
    // closed the connection); waiting for the peer's end of the CONNECT stream uses finished_signal.
    channel<bool> events, ended_signal, finished_signal, released_signal;
    close_info reason;
    bool ended = false, peer_closed = false, peer_draining = false, write_finished = false, connect_done = false;
    // The peer sent STOP_SENDING on the CONNECT stream; the pump has started to end the session.
    bool output_stopped = false, stop_handled = false;
    // How long the pump waits for the peer's capsules and FIN after its STOP_SENDING.
    std::chrono::milliseconds close_timeout{1000};

    // The CONNECT stream and the session's datagrams.
    http::datagram_tunnel& connect_stream()
    {
        if (!tunnel)
        {
            throw std::logic_error("WebTransport session without its CONNECT stream");
        }
        return *tunnel;
    }

    // The connection reads the CONNECT stream's capsules and reports its end through the inbox. It may have read
    // both before the session exists: observe() then passes the held capsules (a WT_CLOSE_SESSION's code and
    // message) and runs on_finish, which is therefore set first.
    void install(http::detail::datagram_inbox& incoming)
    {
        inbox = &incoming;
        const std::weak_ptr<state> self = shared_from_this();
        if (bridge)
        {
            output_stopped = bridge->output_stopped;
            bridge->on_output_stopped = [self]
            {
                if (const auto current = self.lock())
                {
                    current->output_stopped = true;
                    (void)current->events.try_send(true);
                }
            };
        }
        incoming.on_finish = [self]
        {
            if (const auto current = self.lock())
            {
                current->stream_finished();
            }
        };
        http::datagram_access::observe(
            incoming,
            wire::session_capsule,
            [self](std::uint64_t type, const std::string& value)
            {
                if (const auto current = self.lock())
                {
                    current->capsule(type, value);
                }
            }
        );
    }

    void capsule(std::uint64_t type, std::string_view value)
    {
        if (peer_closed)
        {
            // Draft 17 section 6: nothing may follow WT_CLOSE_SESSION.
            throw http::capsule_error("WebTransport capsule after WT_CLOSE_SESSION");
        }
        switch (type)
        {
            case wire::close_session:
            {
                auto parsed = wire::parse_close(value);
                if (!parsed)
                {
                    throw http::capsule_error("malformed WT_CLOSE_SESSION capsule");
                }
                peer_closed = true;
                if (inbox)
                {
                    inbox->input_closed = true;
                }
                terminate({parsed->code, std::move(parsed->message), true});
                break;
            }
            case wire::drain_session:
                if (!value.empty())
                {
                    throw http::capsule_error("malformed WT_DRAIN_SESSION capsule");
                }
                peer_draining = true;
                break;
            case wire::max_stream_data:
            case wire::stream_data_blocked:
                // Only WebTransport over HTTP/2 has per-stream flow control (section 5.6).
                throw http::capsule_error("WebTransport over HTTP/2 capsule on HTTP/3");
            default:
                // Flow control is not enabled on this connection, so its capsules are ignored (section 5).
                break;
        }
    }

    void stream_finished()
    {
        connect_done = true;
        (void)finished_signal.try_send(true);
        if (!ended)
        {
            terminate({0, {}, inbox && inbox->input_ended && !inbox->failure});
        }
        (void)events.try_send(true);
    }

    // The session ended (section 6): its streams are reset with WT_SESSION_GONE and no stream or datagram is accepted
    // any more.
    void terminate(close_info how)
    {
        if (std::exchange(ended, true))
        {
            return;
        }
        reason = std::move(how);
        for (const auto& weak : streams)
        {
            if (const auto current = weak.lock())
            {
                current->abandon(h3wt::session_gone, false);
            }
        }
        streams.clear();
        if (bridge)
        {
            bridge->close();
        }
        if (inbox && !inbox->ended)
        {
            inbox->incoming.close();
        }
        ended_signal.close();
        (void)events.try_send(true);
    }

    void abort() noexcept
    {
        if (tunnel)
        {
            tunnel->close();
        }
        if (!ended)
        {
            try
            {
                terminate({0, {}, false});
            }
            catch (const std::exception&) // NOLINT(bugprone-empty-catch): aborting cannot fail
            {
            }
        }
        if (connection)
        {
            connection->close();
        }
    }

    stream adopt(quic::stream transport, std::string prefix, bool fin, std::uint64_t header = 0)
    {
        auto created = std::make_shared<stream_access::state>(
            std::move(transport),
            std::move(prefix),
            fin,
            header,
            bridge && bridge->reliable_reset
        );
        std::erase_if(streams, [](const auto& weak) { return weak.expired(); });
        streams.push_back(created);
        return stream_access::make(std::move(created));
    }

    // Ends this side of the CONNECT stream after the session ended.
    // Whether the peer still reads the CONNECT stream.
    [[nodiscard]] bool writable() const noexcept
    {
        return tunnel && !(bridge && bridge->output_stopped);
    }

    task<void> finish_write()
    {
        if (std::exchange(write_finished, true) || !writable())
        {
            co_return;
        }
        try
        {
            co_await http::datagram_access::shutdown_write(connect_stream());
        }
        catch (const std::exception&) // NOLINT(bugprone-empty-catch): the stream is already gone
        {
        }
    }

    task<void> send_close(std::uint32_t code, std::string_view message)
    {
        if (ended)
        {
            co_return;
        }
        auto value = wire::encode_close(code, message);
        try
        {
            if (writable())
            {
                co_await http::datagram_access::send_capsule(connect_stream(), wire::close_session, value);
            }
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the session ends either way
        {
        }
        co_await finish_write();
        terminate({code, value.substr(4), true});
    }

    // Answers the end of the session on the CONNECT stream; a client then closes its connection.
    static task<void> pump(std::shared_ptr<state> self)
    {
        while (!self->ended)
        {
            if (self->output_stopped && !std::exchange(self->stop_handled, true))
            {
                // The peer sent STOP_SENDING on the CONNECT stream, which ends the session (draft 17 section 6).
                // A WT_CLOSE_SESSION or FIN it sent first still gives the reason; wait for them, briefly.
                try
                {
                    co_await with_deadline(deadline::after(self->close_timeout), wait_ended(*self));
                }
                catch (const std::system_error&)
                {
                    if (!self->ended)
                    {
                        self->terminate({0, {}, false});
                        if (self->tunnel)
                        {
                            self->tunnel->close();
                        }
                    }
                }
                continue;
            }
            if (!co_await self->events.receive())
            {
                break;
            }
        }
        // The peer closed the session or ended its stream: end this side too (section 6).
        co_await self->finish_write();
        if (self->connection)
        {
            // A client owns its connection: let the peer end the CONNECT stream, then close in order.
            try
            {
                co_await with_deadline(deadline::after(std::chrono::seconds(1)), wait_connect_done(*self));
                co_await with_deadline(deadline::after(std::chrono::seconds(1)), self->connection->close_gracefully());
            }
            catch (const std::exception&)
            {
                self->connection->close();
            }
        }
        self->released_signal.close();
    }

    static task<void> wait_ended(state& self)
    {
        while (!self.ended)
        {
            if (!co_await self.events.receive())
            {
                break;
            }
        }
    }

    static task<void> wait_connect_done(state& self)
    {
        while (!self.connect_done)
        {
            if (!co_await self.finished_signal.receive())
            {
                break;
            }
        }
    }
};

struct session_access
{
    using state = session::state;

    static session make(std::shared_ptr<state> value) noexcept
    {
        return session(std::move(value));
    }

    static task<void> pump(std::shared_ptr<state> self)
    {
        return state::pump(std::move(self));
    }
};

session::session(std::shared_ptr<state> value) noexcept
    : state_(std::move(value))
{
}

session::session(session&&) noexcept = default;

session& session::operator=(session&& other) noexcept
{
    if (this != &other)
    {
        if (state_ && !state_->server)
        {
            state_->abort();
        }
        state_ = std::move(other.state_);
    }
    return *this;
}

session::~session()
{
    // A server session ends with its handler, which closes it.
    if (state_ && !state_->server && !state_->ended)
    {
        state_->abort();
    }
}

task<stream> session::accept_stream()
{
    const auto current = state_;
    for (;;)
    {
        if (current->ended || !current->bridge || current->bridge->closed)
        {
            session_ended();
        }
        auto& pending = current->bridge->pending;
        if (current->bridge->established && !pending.empty())
        {
            auto arrival = std::move(pending.front());
            pending.pop_front();
            co_return current->adopt(std::move(arrival.stream), std::move(arrival.prefix), arrival.fin);
        }
        (void)co_await current->bridge->signal.receive();
    }
}

task<stream> session::open_stream(quic::stream_type type)
{
    const auto current = state_;
    std::optional<quic::stream> opened;
    for (;;)
    {
        if (current->ended || !current->bridge || current->bridge->closed || !current->bridge->attached())
        {
            session_ended();
        }
        opened = current->bridge->try_open(type);
        if (opened)
        {
            break;
        }
        co_await current->bridge->wait_events();
    }
    const auto header = wire::stream_header(type == quic::stream_type::bidirectional, current->id);
    co_await opened->write_all(as_bytes(header));
    if (current->ended)
    {
        opened->reset(h3wt::session_gone);
        session_ended();
    }
    co_return current->adopt(std::move(*opened), {}, false, header.size());
}

task<bool> session::send_datagram(std::span<const std::byte> bytes)
{
    const auto current = state_;
    if (current->ended)
    {
        session_ended();
    }
    co_return co_await current->connect_stream().send(bytes);
}

task<std::optional<std::vector<std::byte>>> session::receive_datagram()
{
    const auto current = state_;
    if (current->ended)
    {
        co_return std::nullopt;
    }
    co_return co_await current->connect_stream().receive();
}

std::size_t session::max_datagram_size() const
{
    return state_->ended || !state_->tunnel ? 0 : state_->connect_stream().max_payload_size();
}

std::uint64_t session::dropped_datagrams() const noexcept
{
    return state_->tunnel ? state_->tunnel->dropped_incoming() : 0;
}

task<void> session::close(std::uint32_t code, std::string_view message)
{
    const auto current = state_;
    co_await current->send_close(code, message);
}

task<void> session::drain()
{
    const auto current = state_;
    if (current->ended)
    {
        session_ended();
    }
    if (current->writable())
    {
        co_await http::datagram_access::send_capsule(current->connect_stream(), wire::drain_session, {});
    }
}

bool session::draining() const noexcept
{
    return state_->peer_draining || (state_->bridge && state_->bridge->draining);
}

task<close_info> session::closed()
{
    const auto current = state_;
    while (!current->ended)
    {
        (void)co_await current->ended_signal.receive();
    }
    if (!current->server)
    {
        // A client session is done once its connection has closed.
        while (co_await current->released_signal.receive())
        {
        }
    }
    co_return current->reason;
}

bool session::is_open() const noexcept
{
    return state_ && !state_->ended;
}

const std::string& session::protocol() const noexcept
{
    return state_->protocol;
}

const http::request& session::request() const noexcept
{
    return state_->request;
}

std::uint64_t session::id() const noexcept
{
    return state_->id;
}

io_context& session::context() const noexcept
{
    return state_->io;
}

namespace
{
void validate_protocols(const std::vector<std::string>& protocols)
{
    for (const auto& protocol : protocols)
    {
        if (protocol.empty() || std::ranges::any_of(protocol, [](unsigned char c) { return c < 0x20 || c > 0x7e; }))
        {
            throw std::invalid_argument("WebTransport protocols must be nonempty printable ASCII");
        }
    }
}

struct session_slot
{
    std::atomic<std::size_t>& active;
    bool acquired = false;

    session_slot(std::atomic<std::size_t>& count, std::size_t limit)
        : active(count)
    {
        auto previous = active.load(std::memory_order_relaxed);
        while (previous < limit)
        {
            if (active.compare_exchange_weak(previous, previous + 1, std::memory_order_relaxed))
            {
                acquired = true;
                break;
            }
        }
    }

    session_slot(const session_slot&) = delete;
    session_slot& operator=(const session_slot&) = delete;

    ~session_slot()
    {
        if (acquired)
        {
            active.fetch_sub(1, std::memory_order_relaxed);
        }
    }
};

struct server_state
{
    session_handler handle;
    server_options options;
    std::atomic<std::size_t> active{0};
};

task<void> reject(http::body_writer& writer, unsigned status)
{
    http::response head{};
    head.status = status;
    co_await writer.start(std::move(head), 0);
}

// Waits for the client to end its side of the CONNECT stream after this side closed the session.
task<void> await_client_end(session_access::state& current)
{
    co_await session_access::state::wait_connect_done(current);
    // The pump ends this side of the CONNECT stream after the session ended. When the client's close and FIN came
    // before the handler ran, it may not have done so yet: let it finish before it is cancelled.
    while (co_await current.released_signal.receive())
    {
    }
}

task<void> run_session(const server_state& server, session_access::state& current, session& accepted)
{
    std::exception_ptr failure;
    co_await with_task_group(
        [&](task_group& group) -> task<void>
        {
            (void)group.spawn(session_access::pump(current.shared_from_this()));
            try
            {
                co_await server.handle(accepted);
            }
            catch (...)
            {
                failure = std::current_exception();
            }
            if (!failure)
            {
                co_await current.send_close(0, {});
                try
                {
                    co_await with_deadline(deadline::after(server.options.close_timeout), await_client_end(current));
                }
                catch (const std::system_error&) // NOLINT(bugprone-empty-catch): HTTP/3 resets the stream instead
                {
                }
            }
            group.cancel();
        }
    );
    if (failure)
    {
        current.abort();
        std::rethrow_exception(failure);
    }
}

task<void> serve(std::shared_ptr<server_state> server, http::request incoming, http::body_writer& writer)
{
    if (incoming.version != "HTTP/3")
    {
        // Draft-ietf-webtrans-http2 multiplexes streams in capsules with its own flow control; not implemented.
        co_return co_await reject(writer, 501);
    }
    if (incoming.method != "CONNECT" || !h3wt::is_protocol(incoming.connect_protocol) || !incoming.body.empty())
    {
        co_return co_await reject(writer, 400);
    }
    auto* inbox = http::stream_exchange::datagram_inbox(writer);
    if (!inbox || !inbox->session_bridge)
    {
        // The HTTP/3 server does not offer WebTransport (http3::server_options::webtransport).
        co_return co_await reject(writer, 501);
    }
    // The client must have enabled HTTP Datagrams (section 3.1).
    if (!inbox->quic_limit || !inbox->quic_limit())
    {
        co_return co_await reject(writer, 400);
    }
    // Without the client's reset_stream_at transport parameter its sessions are malformed (section 3.1).
    if (!std::static_pointer_cast<bridge_type>(inbox->session_bridge)->reliable_reset)
    {
        co_return co_await reject(writer, 400);
    }
    const auto& options = server->options;
    if (const auto* origin = incoming.headers.find("Origin"); origin != incoming.headers.end())
    {
        const bool allowed = options.check_origin ? options.check_origin(origin->value, incoming)
                                                  : fields::same_origin(origin->value, incoming.header("host"));
        if (!allowed)
        {
            co_return co_await reject(writer, 403);
        }
    }
    if (options.authorize && !options.authorize(incoming))
    {
        co_return co_await reject(writer, 403);
    }
    const session_slot slot(server->active, options.max_sessions);
    if (!slot.acquired)
    {
        co_return co_await reject(writer, 429);
    }
    std::string selected;
    if (const auto offered = fields::parse_string_list(incoming.header("WT-Available-Protocols")))
    {
        for (const auto& protocol : options.protocols)
        {
            if (std::ranges::find(*offered, protocol) != offered->end())
            {
                selected = protocol;
                break;
            }
        }
    }
    auto bridge = std::static_pointer_cast<bridge_type>(inbox->session_bridge);
    auto current = std::make_shared<session_access::state>(this_context(), true, bridge->session);
    current->bridge = bridge;
    current->protocol = selected;
    current->close_timeout = options.close_timeout;
    current->install(*inbox);
    http::response head{};
    head.status = 200;
    if (!selected.empty())
    {
        head.headers.push_back({"WT-Protocol", fields::serialize_string(selected)});
    }
    current->tunnel.emplace(co_await writer.accept_datagrams(std::move(head)));
    current->request = std::move(incoming);
    bridge->establish();
    auto accepted = session_access::make(current);
    co_await run_session(*server, *current, accepted);
}
} // namespace

http::handler accept_handler(session_handler handle, server_options options)
{
    if (!handle)
    {
        throw std::invalid_argument("WebTransport needs a session handler");
    }
    validate_protocols(options.protocols);
    if (!options.max_sessions || options.close_timeout.count() <= 0)
    {
        throw std::invalid_argument("invalid WebTransport server limits");
    }
    auto server = std::make_shared<server_state>();
    server->handle = std::move(handle);
    server->options = std::move(options);
    return [server](http::request incoming, http::body_reader&, http::body_writer& writer) -> task<void>
    { return serve(server, std::move(incoming), writer); };
}

namespace
{
task<void> client_pump(std::shared_ptr<session_access::state> current)
{
    try
    {
        co_await session_access::pump(std::move(current));
    }
    catch (const std::exception&) // NOLINT(bugprone-empty-catch): the context is stopping
    {
    }
}

task<session> open_session(
    http3::transport_connection transport,
    std::string authority,
    std::string target,
    client_options options
)
{
    validate_protocols(options.protocols);
    auto& io = transport.context();
    auto connection = std::make_shared<http3::connection>(
        http3::connection_access::webtransport_client(std::move(transport), std::move(authority), options.bounds)
    );
    http::request request{.method = "CONNECT", .target = std::move(target), .connect_protocol = "webtransport-h3"};
    request.headers = std::move(options.headers);
    if (!options.protocols.empty())
    {
        request.headers.erase_if([](const auto& field)
                                 { return ascii::iequals(field.name, "WT-Available-Protocols"); });
        request.headers.push_back({"WT-Available-Protocols", fields::serialize_list(options.protocols)});
    }
    std::pair<http::response, std::optional<http::datagram_tunnel>> opened;
    try
    {
        opened = co_await http3::connection_access::open_webtransport(*connection, request);
    }
    catch (...)
    {
        connection->close();
        throw;
    }
    if (!opened.second)
    {
        connection->close();
        throw std::system_error(
            std::make_error_code(std::errc::permission_denied),
            "WebTransport CONNECT returned " + std::to_string(opened.first.status)
        );
    }
    auto* inbox = http::datagram_access::inbox(*opened.second);
    auto bridge = inbox ? std::static_pointer_cast<bridge_type>(inbox->session_bridge) : nullptr;
    if (!bridge)
    {
        connection->close();
        throw http::protocol_error("WebTransport session without HTTP/3 datagram support");
    }
    auto current = std::make_shared<session_access::state>(io, false, bridge->session);
    current->connection = connection;
    current->bridge = bridge;
    current->request = std::move(request);
    current->tunnel.emplace(std::move(*opened.second));
    try
    {
        current->install(*inbox);
    }
    catch (const http::capsule_error&)
    {
        current->abort();
        throw;
    }
    if (const auto* field = opened.first.headers.find("WT-Protocol");
        field != opened.first.headers.end() && !options.protocols.empty())
    {
        auto selected = fields::parse_string_item(field->value);
        if (!selected || std::ranges::find(options.protocols, *selected) == options.protocols.end())
        {
            // Section 3.3: the server must pick one of the offered protocols.
            current->abort();
            throw http::protocol_error("WebTransport server selected a protocol that was not offered");
        }
        current->protocol = std::move(*selected);
    }
    bridge->establish();
    io.spawn(client_pump(current));
    co_return session_access::make(std::move(current));
}
} // namespace

task<session> connect(
    http3::transport_connection transport,
    std::string authority,
    std::string target,
    client_options options
)
{
    return open_session(std::move(transport), std::move(authority), std::move(target), std::move(options));
}

task<session> connect(io_context& io, std::string url, client_options options)
{
    const auto destination = http::http_url::parse_url(url);
    if (!destination.secure)
    {
        throw std::invalid_argument("WebTransport requires an https URL");
    }
    std::optional<tls::config> trust;
    if (options.tls)
    {
        trust.emplace(*options.tls);
    }
    else
    {
        trust.emplace();
    }
    trust->alpn = {"h3"};
    const quic::transport_options defaults;
    const auto& transport_options = options.transport ? *options.transport : defaults;
    if (!transport_options.max_datagram_frame_size)
    {
        throw std::invalid_argument("WebTransport needs QUIC DATAGRAM frames");
    }
    auto transport = co_await http3::connect_url(io, *trust, destination, transport_options);
    co_return co_await open_session(
        std::move(transport),
        destination.authority,
        destination.target,
        std::move(options)
    );
}

task<session> connect(std::string url, client_options options)
{
    return connect(this_context(), std::move(url), std::move(options));
}
} // namespace pace::webtransport
#endif
