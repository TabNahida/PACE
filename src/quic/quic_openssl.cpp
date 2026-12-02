#include <pace/quic/connection.hpp>
#include "quic/backends.hpp"
#ifdef PACE_QUIC_DUAL_DRIVER
#define PACE_QUIC_IMPL quic_ossl
#else
#define PACE_QUIC_IMPL quic
#endif

#include "runtime/reactor_signal.hpp"
#ifdef PACE_HAS_QUIC
#include "net/socket_address.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#if OPENSSL_VERSION_NUMBER < 0x30500000L || defined(OPENSSL_NO_QUIC)
#error PACE_QUIC_requires_OpenSSL_3_5_or_newer_with_QUIC
#endif
#if defined(_WIN32)
#error PACE_QUIC_requires_POSIX_sockets_Windows_transport_is_not_implemented
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace pace::PACE_QUIC_IMPL
{
namespace
{
using namespace std::chrono_literals;

[[noreturn]] void fail(const char* where)
{
    std::string text(where);
    while (auto code = ERR_get_error())
    {
        char buffer[256];
        ERR_error_string_n(code, buffer, sizeof(buffer));
        text += ": ";
        text += buffer;
    }
    throw std::system_error(std::make_error_code(std::errc::protocol_error), text);
}

void required(int result, const char* where)
{
    if (result != 1)
    {
        fail(where);
    }
}

bool retry(SSL* ssl, int result)
{
    const auto error = SSL_get_error(ssl, result);
    return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE;
}

void affinity(io_context& io)
{
    if (io.stopped())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
    if (io_context::current() != &io)
    {
        throw std::logic_error("QUIC operation must run on its owning context");
    }
}

struct guard
{
    bool& flag;

    explicit guard(bool& value)
        : flag(value)
    {
        if (flag)
        {
            throw std::logic_error("overlapping QUIC operation");
        }
        flag = true;
    }

    guard(const guard&) = delete;
    guard& operator=(const guard&) = delete;

    ~guard()
    {
        flag = false;
    }
};

void set_bio(SSL* ssl, udp::socket& socket)
{
    BIO* bio = BIO_new_dgram(socket.native_handle(), BIO_NOCLOSE);
    if (!bio)
    {
        fail("QUIC datagram BIO");
    }
    SSL_set_bio(ssl, bio, bio);
    required(SSL_set_blocking_mode(ssl, 0), "QUIC nonblocking mode");
}
} // namespace

struct configuration
{
    SSL_CTX* ssl = nullptr;
    role mode;
    std::vector<unsigned char> alpn;

    explicit configuration(role value)
        : mode(value)
    {
        if (mode != role::client && mode != role::server)
        {
            throw std::invalid_argument("invalid QUIC context role");
        }
        ssl = SSL_CTX_new(value == role::client ? OSSL_QUIC_client_method() : OSSL_QUIC_server_method());
        if (!ssl)
        {
            fail("QUIC context");
        }
        SSL_CTX_set_default_passwd_cb(ssl, [](char*, int, int, void*) { return 0; });
        if (mode == role::client)
        {
            SSL_CTX_set_verify(ssl, SSL_VERIFY_PEER, nullptr);
            SSL_CTX_set_default_verify_paths(ssl);
        }
        else
        {
            SSL_CTX_set_alpn_select_cb(
                ssl,
                [](SSL*,
                   const unsigned char** out,
                   unsigned char* size,
                   const unsigned char* in,
                   unsigned int length,
                   void* arg)
                {
                    const auto& protocols = static_cast<configuration*>(arg)->alpn;
                    unsigned char* selected = nullptr;
                    if (SSL_select_next_proto(
                            &selected,
                            size,
                            protocols.data(),
                            static_cast<unsigned>(protocols.size()),
                            in,
                            length
                        )
                        != OPENSSL_NPN_NEGOTIATED)
                    {
                        return SSL_TLSEXT_ERR_ALERT_FATAL;
                    }
                    *out = selected;
                    return SSL_TLSEXT_ERR_OK;
                },
                this
            );
        }
    }

    configuration(const configuration&) = delete;
    configuration& operator=(const configuration&) = delete;

    ~configuration()
    {
        SSL_CTX_free(ssl);
    }
};

// One readiness reader per UDP socket. OpenSSL demultiplexes every connection
// on a server listener, so accepted connections share this event engine.
struct engine : std::enable_shared_from_this<engine>
{
    using clock = std::chrono::steady_clock;

    struct event : reactor_signal::awaiter
    {
        engine& owner;

        event(engine& value, clock::time_point deadline = clock::time_point::max())
            : awaiter(value.events, deadline)
            , owner(value)
        {
        }

        bool await_ready()
        {
            owner.check();
            return awaiter::await_ready();
        }

        void await_resume()
        {
            awaiter::await_resume();
            owner.check();
        }
    };

    io_context& io;
    udp::socket socket;
    std::shared_ptr<configuration> config;
    SSL* ssl = nullptr;
    bool open = true, started = false, accepting = false, write_waiting = false, tick_queued = false;
    std::exception_ptr failure;
    reactor_signal events;
    io_context::timer_handle timer;

    engine(io_context& owner, udp::endpoint local, std::shared_ptr<configuration> settings)
        : io(owner)
        , socket(owner, std::move(local))
        , config(std::move(settings))
        , events(owner)
    {
    }

    ~engine()
    {
        close();
        SSL_free(ssl);
    }

    void check()
    {
        affinity(io);
        if (failure)
        {
            std::rethrow_exception(failure);
        }
        if (!open)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
    }

    void notify()
    {
        events.notify();
    }

    void close() noexcept
    {
        if (!open)
        {
            return;
        }
        open = false;
        timer.cancel();
        socket.close();
        notify();
    }

    clock::duration timeout()
    {
        timeval value{};
        int infinite = 0;
        required(SSL_get_event_timeout(ssl, &value, &infinite), "QUIC next event timeout");
        auto delay = infinite ? clock::duration::max()
                              : std::chrono::duration_cast<clock::duration>(
                                    std::chrono::seconds(value.tv_sec) + std::chrono::microseconds(value.tv_usec)
                                );
        return delay;
    }

    void refresh()
    {
        if (!open || !started || io.stopped())
        {
            return;
        }
        const auto delay = timeout();
        timer.cancel();
        if (delay != clock::duration::max())
        {
            timer = io.call_after(
                delay,
                [weak = weak_from_this()]
                {
                    if (auto self = weak.lock(); self && self->open)
                    {
                        try
                        {
                            self->tick();
                        }
                        catch (...)
                        {
                            self->failure = std::current_exception();
                            self->close();
                        }
                    }
                }
            );
        }
        if (!write_waiting && SSL_net_write_desired(ssl))
        {
            write_waiting = true;
            io.spawn(write_pump(weak_from_this()));
        }
    }

    void schedule_tick()
    {
        if (!open || io.stopped() || tick_queued)
        {
            return;
        }
        tick_queued = true;
        io.post(
            [weak = weak_from_this()]
            {
                if (auto self = weak.lock(); self && self->open)
                {
                    self->tick_queued = false;
                    try
                    {
                        self->check();
                        self->tick();
                    }
                    catch (...)
                    {
                        self->failure = std::current_exception();
                        self->close();
                    }
                }
            }
        );
    }

    void tick()
    {
        ERR_clear_error();
        required(SSL_handle_events(ssl), "QUIC event handling");
        notify();
        refresh();
    }

    static task<void> read_pump(std::weak_ptr<engine> weak)
    {
        for (;;)
        {
            io_context* io = nullptr;
            native_socket_type fd = invalid_socket;
            {
                auto self = weak.lock();
                if (!self || !self->open)
                {
                    co_return;
                }
                io = &self->io;
                fd = self->socket.native_handle();
            }
            try
            {
                co_await io->wait_readable(fd);
                auto self = weak.lock();
                if (!self || !self->open)
                {
                    co_return;
                }
                self->tick();
            }
            catch (...)
            {
                if (auto self = weak.lock(); self && self->open)
                {
                    self->failure = std::current_exception();
                    self->close();
                }
                co_return;
            }
        }
    }

    static task<void> write_pump(std::weak_ptr<engine> weak)
    {
        for (;;)
        {
            io_context* io = nullptr;
            native_socket_type fd = invalid_socket;
            {
                auto self = weak.lock();
                if (!self || !self->open)
                {
                    co_return;
                }
                io = &self->io;
                fd = self->socket.native_handle();
            }
            try
            {
                co_await io->wait_writable(fd);
                auto self = weak.lock();
                if (!self || !self->open)
                {
                    co_return;
                }
                self->tick();
                if (!SSL_net_write_desired(self->ssl))
                {
                    self->write_waiting = false;
                    co_return;
                }
            }
            catch (...)
            {
                if (auto self = weak.lock(); self && self->open)
                {
                    self->failure = std::current_exception();
                    self->close();
                }
                co_return;
            }
        }
    }
};

struct connection_state
{
    std::uint64_t remote_bidi_opened = 0;
    std::shared_ptr<engine> owner;
    SSL* ssl = nullptr;
    bool owned_ssl = false, connected = false, open = true, connecting = false, accepting = false, opening = false;
    bool flushing = false;

    connection_state() = default;
    connection_state(const connection_state&) = delete;
    connection_state& operator=(const connection_state&) = delete;

    ~connection_state()
    {
        if (owned_ssl)
        {
            SSL_free(ssl);
        }
    }

    void finish_close() noexcept
    {
        SSL_handle_events(owner->ssl);
        open = false;
        if (owned_ssl)
        {
            owner->notify();
        }
        else
        {
            owner->close();
        }
    }

    void check(bool handshake = true)
    {
        owner->check();
        if (!open)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (handshake && !connected)
        {
            throw std::logic_error("QUIC handshake incomplete");
        }
        SSL_CONN_CLOSE_INFO info{};
        if (SSL_get_conn_close_info(ssl, &info, sizeof(info)))
        {
            throw std::system_error(std::make_error_code(std::errc::connection_aborted), "QUIC peer closed connection");
        }
    }
};

struct stream_state
{
    std::shared_ptr<connection_state> owner;
    SSL* ssl;
    bool reading = false, writing = false, reset = false;
    std::size_t peeked = 0, uncredited = 0;

    stream_state(std::shared_ptr<connection_state> parent, SSL* value)
        : owner(std::move(parent))
        , ssl(value)
    {
    }

    stream_state(const stream_state&) = delete;
    stream_state& operator=(const stream_state&) = delete;

    ~stream_state()
    {
        SSL_free(ssl);
    }

    void check()
    {
        owner->check();
        if (reset)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
    }
};

namespace
{
void start(const std::shared_ptr<engine>& engine)
{
    if (!engine->started)
    {
        engine->started = true;
        engine->io.spawn(engine::read_pump(engine));
        engine->refresh();
    }
}

void configure_connection(SSL* ssl)
{
    required(SSL_set_blocking_mode(ssl, 0), "QUIC nonblocking");
    required(SSL_set_default_stream_mode(ssl, SSL_DEFAULT_STREAM_MODE_NONE), "QUIC explicit streams");
    required(SSL_set_incoming_stream_policy(ssl, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0), "QUIC accept stream policy");
    SSL_set_mode(ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
}

task<void> handshake(std::shared_ptr<connection_state> state, std::chrono::milliseconds timeout)
{
    using clock = std::chrono::steady_clock;
    const auto now = clock::now();
    const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(clock::time_point::max() - now);
    const auto deadline = timeout <= 0ms ? now : timeout >= maximum ? clock::time_point::max() : now + timeout;
    for (;;)
    {
        state->check(false);
        ERR_clear_error();
        const int result = SSL_do_handshake(state->ssl);
        if (result == 1)
        {
            // Only the engine reads UDP after the handshake. An unrelated
            // stream read must not consume packets without waking its peers.
            required(
                SSL_set_event_handling_mode(state->ssl, SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT),
                "QUIC explicit event processing"
            );
            state->connected = true;
            state->owner->refresh();
            co_return;
        }
        if (!retry(state->ssl, result))
        {
            fail("QUIC handshake");
        }
        if (std::chrono::steady_clock::now() >= deadline)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out), "QUIC handshake");
        }
        co_await engine::event{*state->owner, deadline};
    }
}

std::optional<std::size_t> read(stream_state& state, std::span<char> buffer, bool peek = false)
{
    state.check();
    if (buffer.empty())
    {
        return 0;
    }
    ERR_clear_error();
    size_t count = 0;
    const int result = peek ? SSL_peek_ex(state.ssl, buffer.data(), buffer.size(), &count)
                            : SSL_read_ex(state.ssl, buffer.data(), buffer.size(), &count);
    const int error = result == 1 ? SSL_ERROR_NONE : SSL_get_error(state.ssl, result);
    if (result == 1)
    {
        state.owner->owner->schedule_tick();
        return count;
    }
    if (error == SSL_ERROR_ZERO_RETURN)
    {
        return 0;
    }
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
    {
        return std::nullopt;
    }
    fail("QUIC stream read");
}

std::size_t write(stream_state& state, std::string_view bytes)
{
    state.check();
    if (bytes.empty())
    {
        return 0;
    }
    ERR_clear_error();
    size_t count = 0;
    const int result = SSL_write_ex(state.ssl, bytes.data(), bytes.size(), &count);
    const bool again = result != 1 && retry(state.ssl, result);
    if (result == 1)
    {
        state.owner->owner->schedule_tick();
        return count;
    }
    if (again)
    {
        return 0;
    }
    fail("QUIC stream write");
}
} // namespace

context::context(role mode)
    : state_(std::make_shared<configuration>(mode))
{
    set_alpn_protocols({"pace-quic"});
}

void context::set_max_datagram_frame_size(std::size_t bytes)
{
    if (bytes)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
}

void context::load_verify_file(const std::string& path)
{
    required(SSL_CTX_load_verify_locations(state_->ssl, path.c_str(), nullptr), "QUIC trust file");
}

void context::use_certificate_chain(const std::string& chain, const std::string& key)
{
    required(SSL_CTX_use_certificate_chain_file(state_->ssl, chain.c_str()), "QUIC certificate");
    required(SSL_CTX_use_PrivateKey_file(state_->ssl, key.c_str(), SSL_FILETYPE_PEM), "QUIC private key");
    required(SSL_CTX_check_private_key(state_->ssl), "QUIC certificate/key mismatch");
}

void context::set_alpn_protocols(const std::vector<std::string>& protocols)
{
    std::vector<unsigned char> encoded;
    for (const auto& value : protocols)
    {
        if (value.empty() || value.size() > 255)
        {
            throw std::invalid_argument("invalid QUIC ALPN");
        }
        encoded.push_back(static_cast<unsigned char>(value.size()));
        encoded.insert(encoded.end(), value.begin(), value.end());
    }
    if (encoded.empty() || encoded.size() > 65535)
    {
        throw std::invalid_argument("QUIC requires ALPN");
    }
    if (state_->mode == role::client
        && SSL_CTX_set_alpn_protos(state_->ssl, encoded.data(), static_cast<unsigned>(encoded.size())) != 0)
    {
        fail("QUIC ALPN");
    }
    state_->alpn = std::move(encoded);
}

connection::connection(io_context& io, const context_type& config)
    : state_(std::make_shared<connection_state>())
{
    if (config.state_->mode != role::client)
    {
        throw std::invalid_argument("QUIC client requires client configuration");
    }
    state_->owner = std::make_shared<engine>(io, udp::endpoint{"0.0.0.0", 0}, config.state_);
    state_->owner->ssl = SSL_new(config.state_->ssl);
    state_->ssl = state_->owner->ssl;
    if (!state_->ssl)
    {
        fail("QUIC connection");
    }
    set_bio(state_->ssl, state_->owner->socket);
    configure_connection(state_->ssl);
}

connection::connection(std::shared_ptr<connection_state> state)
    : state_(std::move(state))
{
}

connection::connection(connection&&) noexcept = default;
connection& connection::operator=(connection&&) noexcept = default;
connection::~connection() = default;

io_context& connection::context() const noexcept
{
    return state_->owner->io;
}

bool connection::is_open() const noexcept
{
    if (!state_ || !state_->open || !state_->owner->open || state_->owner->io.stopped())
    {
        return false;
    }
    SSL_CONN_CLOSE_INFO info{};
    return !SSL_get_conn_close_info(state_->ssl, &info, sizeof(info));
}

bool connection::datagrams_negotiated() const noexcept
{
    return false;
}

std::size_t connection::max_receive_datagram_size() const noexcept
{
    return 0;
}

udp::endpoint connection::bound_endpoint() const
{
    return state_->owner->socket.local_endpoint();
}

std::size_t connection::max_datagram_size() const
{
    return 0;
}

void connection::send_datagram(std::span<const std::byte>)
{
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
}

task<std::vector<std::byte>> connection::receive_datagram()
{
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    co_return std::vector<std::byte>{};
}

std::optional<std::vector<std::byte>> connection::try_receive_datagram()
{
    return {};
}

std::optional<udp::endpoint> connection::observed_peer() const
{
    return {};
}

void connection::limit_udp_payload(std::size_t)
{
}

std::string connection::server_name() const
{
    const auto* name = state_->ssl ? SSL_get_servername(state_->ssl, TLSEXT_NAMETYPE_host_name) : nullptr;
    return name ? name : "";
}

std::string connection::selected_protocol() const
{
    const unsigned char* bytes = nullptr;
    unsigned size = 0;
    SSL_get0_alpn_selected(state_->ssl, &bytes, &size);
    return size ? std::string(reinterpret_cast<const char*>(bytes), size) : std::string{};
}

std::uint64_t connection::peer_bidi_limit() const
{
    std::uint64_t available = 0;
    required(SSL_get_quic_stream_bidi_remote_avail(state_->ssl, &available), "QUIC peer bidirectional stream credit");
    return state_->remote_bidi_opened + available;
}

bool connection::close_gracefully(std::uint64_t application_error)
{
    auto state = state_;
    if (!state->open)
    {
        return true;
    }
    SSL_SHUTDOWN_EX_ARGS args{application_error, nullptr};
    const auto result =
        SSL_shutdown_ex(state->ssl, SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK, &args, sizeof(args));
    required(result >= 0, "QUIC graceful shutdown");
    SSL_CONN_CLOSE_INFO info{};
    // Nonblocking shutdown can return zero after the flush has completed and
    // CONNECTION_CLOSE is queued. There is no need to wait out the closing period.
    const bool close_queued = SSL_get_conn_close_info(state->ssl, &info, sizeof(info)) == 1;
    if (close_queued
        && ((info.flags & (SSL_CONN_CLOSE_FLAG_LOCAL | SSL_CONN_CLOSE_FLAG_TRANSPORT)) != SSL_CONN_CLOSE_FLAG_LOCAL
            || info.error_code != application_error))
    {
        throw std::system_error(std::make_error_code(std::errc::connection_aborted), "QUIC shutdown interrupted");
    }
    if (!result && !close_queued)
    {
        if (!std::exchange(state->flushing, true))
        {
            state->owner->schedule_tick();
        }
        return false;
    }
    state->finish_close();
    return true;
}

void connection::close(std::uint64_t application_error) noexcept
{
    // Waking an operation may destroy its public connection/stream handle.
    // Retain the state until every cancellation callback has unwound.
    auto state = state_;
    if (!state || !state->open)
    {
        return;
    }
    // Immediate close abandons pending application bytes. RAPID alone still
    // waits for stream ACKs before sending CONNECTION_CLOSE.
    SSL_SHUTDOWN_EX_ARGS args{application_error, nullptr};
    SSL_shutdown_ex(
        state->ssl,
        SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_BLOCK | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH,
        &args,
        sizeof(args)
    );
    state->finish_close();
}

task<void> connection::connect(udp::endpoint peer, std::string name, std::chrono::milliseconds timeout)
{
    auto state = state_;
    guard operation(state->connecting);
    state->check(false);
    if (state->connected || state->owned_ssl)
    {
        throw std::logic_error("QUIC connect state");
    }
    try
    {
        if (name.empty() || name.find('\0') != std::string::npos)
        {
            throw std::invalid_argument("QUIC client requires certificate identity");
        }
        const auto remote = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
        if (!peer.port)
        {
            throw std::invalid_argument("QUIC remote port must be nonzero");
        }
        // BIO_ADDR_rawmake cannot carry an IPv6 interface scope. Reject rather
        // than silently sending a link-local destination on the wrong interface.
        if (peer.scope_id)
        {
            throw std::invalid_argument("scoped QUIC destinations are not supported");
        }
        if (remote.family() == address_family::ipv6)
        {
            state->owner->socket = udp::socket(state->owner->io, udp::endpoint{"::", 0});
            set_bio(state->ssl, state->owner->socket);
        }
        std::unique_ptr<BIO_ADDR, decltype(&BIO_ADDR_free)> addr(BIO_ADDR_new(), BIO_ADDR_free);
        if (!addr)
        {
            fail("QUIC peer allocation");
        }
        if (remote.family() == address_family::ipv6)
        {
            sockaddr_in6 v6{};
            std::memcpy(&v6, &remote.storage, sizeof(v6));
            required(
                BIO_ADDR_rawmake(addr.get(), AF_INET6, &v6.sin6_addr, sizeof(v6.sin6_addr), v6.sin6_port),
                "QUIC peer address"
            );
        }
        else
        {
            sockaddr_in v4{};
            std::memcpy(&v4, &remote.storage, sizeof(v4));
            required(
                BIO_ADDR_rawmake(addr.get(), AF_INET, &v4.sin_addr, sizeof(v4.sin_addr), v4.sin_port),
                "QUIC peer address"
            );
        }
        required(SSL_set1_initial_peer_addr(state->ssl, addr.get()), "QUIC initial peer");
        in_addr ip{};
        in6_addr ip6{};
        if (inet_pton(AF_INET, name.c_str(), &ip) == 1 || inet_pton(AF_INET6, name.c_str(), &ip6) == 1)
        {
            required(X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(state->ssl), name.c_str()), "QUIC peer IP");
        }
        else
        {
            required(SSL_set_tlsext_host_name(state->ssl, name.c_str()), "QUIC SNI");
            required(SSL_set1_host(state->ssl, name.c_str()), "QUIC hostname");
        }
        start(state->owner);
        co_await handshake(state, timeout);
    }
    catch (...)
    {
        close();
        throw;
    }
}

namespace
{
std::shared_ptr<stream_state> new_stream(const std::shared_ptr<connection_state>& state, stream_type type)
{
    state->check();
    if (type != stream_type::bidirectional && type != stream_type::unidirectional)
    {
        throw std::invalid_argument("QUIC stream type");
    }
    ERR_clear_error();
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl(
        SSL_new_stream(
            state->ssl,
            SSL_STREAM_FLAG_NO_BLOCK | (type == stream_type::unidirectional ? SSL_STREAM_FLAG_UNI : 0)
        ),
        SSL_free
    );
    if (!ssl)
    {
        const auto code = ERR_peek_last_error();
        if (code && ERR_GET_REASON(code) != SSL_R_STREAM_COUNT_LIMITED)
        {
            fail("QUIC open stream");
        }
        return {};
    }
    auto result = std::make_shared<stream_state>(state, ssl.get());
    result->ssl = ssl.release(); // The stream state owns the handle once it exists.
    return result;
}

std::shared_ptr<stream_state> accept_stream(const std::shared_ptr<connection_state>& state)
{
    state->check();
    ERR_clear_error();
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_accept_stream(state->ssl, SSL_ACCEPT_STREAM_NO_BLOCK), SSL_free);
    if (ssl && (SSL_get_stream_id(ssl.get()) & 2) == 0)
    {
        state->remote_bidi_opened = std::max(state->remote_bidi_opened, SSL_get_stream_id(ssl.get()) / 4 + 1);
    }
    if (!ssl)
    {
        if (ERR_peek_error())
        {
            fail("QUIC accept stream");
        }
        return {};
    }
    auto result = std::make_shared<stream_state>(state, ssl.get());
    result->ssl = ssl.release(); // The stream state owns the handle once it exists.
    return result;
}
} // namespace

task<stream> connection::open_stream(stream_type type)
{
    auto state = state_;
    guard operation(state->opening);
    for (;;)
    {
        if (auto result = new_stream(state, type))
        {
            co_return stream(std::move(result));
        }
        co_await engine::event{*state->owner};
    }
}

std::optional<stream> connection::try_open_stream(stream_type type)
{
    guard operation(state_->opening);
    if (auto result = new_stream(state_, type))
    {
        return stream(std::move(result));
    }
    return std::nullopt;
}

std::optional<stream> connection::try_accept_stream()
{
    guard operation(state_->accepting);
    if (auto result = PACE_QUIC_IMPL::accept_stream(state_))
    {
        return stream(std::move(result));
    }
    return std::nullopt;
}

task<stream> connection::accept_stream()
{
    auto state = state_;
    guard operation(state->accepting);
    for (;;)
    {
        if (auto result = PACE_QUIC_IMPL::accept_stream(state))
        {
            co_return stream(std::move(result));
        }
        co_await engine::event{*state->owner};
    }
}

stream::stream(std::shared_ptr<stream_state> state)
    : state_(std::move(state))
{
}

stream::stream(stream&&) noexcept = default;
stream& stream::operator=(stream&&) noexcept = default;
stream::~stream() = default;

std::uint64_t stream::id() const noexcept
{
    return SSL_get_stream_id(state_->ssl);
}

bool stream::is_unidirectional() const noexcept
{
    return (id() & 2) != 0;
}

bool stream::is_local() const noexcept
{
    return SSL_is_stream_local(state_->ssl) != 0;
}

io_context& stream::context() const noexcept
{
    return state_->owner->owner->io;
}

std::optional<std::uint64_t> stream::peer_reset() const noexcept
{
    std::uint64_t code = 0;
    if (SSL_get_stream_read_state(state_->ssl) == SSL_STREAM_STATE_RESET_REMOTE
        && SSL_get_stream_read_error_code(state_->ssl, &code) == 1)
    {
        return code;
    }
    return {};
}

std::optional<std::uint64_t> stream::peer_stop() const noexcept
{
    std::uint64_t code = 0;
    const auto status = SSL_get_stream_write_state(state_->ssl);
    if (!state_->reset && (status == SSL_STREAM_STATE_RESET_REMOTE || status == SSL_STREAM_STATE_RESET_LOCAL)
        && SSL_get_stream_write_error_code(state_->ssl, &code) == 1)
    {
        return code;
    }
    return {};
}

bool stream::send_complete() const noexcept
{
    // OpenSSL retains concluded streams for its connection-wide shutdown flush.
    return true;
}

bool stream::stop_read(std::uint64_t)
{
    // OpenSSL sends STOP_SENDING only when the SSL stream handle is freed.
    return false;
}

std::optional<std::size_t> stream::try_read(std::span<std::byte> buffer, bool defer_credit)
{
    guard operation(state_->reading);
    if (state_->peeked)
    {
        return {};
    }
    auto count = read(*state_, std::span<char>(reinterpret_cast<char*>(buffer.data()), buffer.size()), defer_credit);
    if (defer_credit && count)
    {
        state_->uncredited = state_->peeked = *count;
    }
    return count;
}

void stream::credit(std::size_t bytes)
{
    // OpenSSL retires QUIC credit in SSL_read_ex. Peek and retire an entire span once HTTP has consumed it.
    state_->uncredited -= bytes;
    if (state_->uncredited || !state_->peeked)
    {
        return;
    }
    std::array<char, 4096> discard{};
    while (state_->peeked)
    {
        const auto count = read(*state_, std::span(discard).first(std::min(discard.size(), state_->peeked)));
        if (!count || !*count)
        {
            throw std::logic_error("QUIC data disappeared after SSL_peek_ex");
        }
        state_->peeked -= *count;
    }
}

std::size_t stream::try_write(std::span<const std::byte> bytes)
{
    guard operation(state_->writing);
    return write(*state_, as_text(bytes));
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    auto state = state_;
    guard operation(state->reading);
    const std::span<char> characters(reinterpret_cast<char*>(buffer.data()), buffer.size());
    for (;;)
    {
        if (auto count = read(*state, characters))
        {
            co_return *count;
        }
        co_await engine::event{*state->owner->owner};
    }
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    auto state = state_;
    guard operation(state->writing);
    auto remaining = as_text(bytes);
    while (!remaining.empty())
    {
        const auto count = write(*state, remaining);
        remaining.remove_prefix(count);
        if (!count)
        {
            co_await engine::event{*state->owner->owner};
        }
    }
}

task<void> stream::wait_events()
{
    auto state = state_;
    state->check();
    co_await engine::event{*state->owner->owner};
    state->check();
}

task<void> connection::wait_events()
{
    auto state = state_;
    state->check();
    co_await engine::event{*state->owner};
    state->check();
}

// Out of line: GCC 16 cannot read inline coroutine bodies back from the pace.quic module.
task<void> stream::drain()
{
    while (pending_write_bytes())
    {
        co_await wait_events();
    }
}

std::uint64_t stream::pending_write_bytes() const
{
    state_->check();
    std::uint64_t bytes = 0;
    required(SSL_get_stream_write_buf_used(state_->ssl, &bytes), "QUIC write buffer accounting");
    return bytes;
}

void stream::finish_write()
{
    guard operation(state_->writing);
    state_->check();
    required(SSL_stream_conclude(state_->ssl, 0), "QUIC stream FIN");
    state_->owner->owner->schedule_tick();
}

task<void> stream::shutdown_write()
{
    finish_write();
    co_return;
}

void stream::close() noexcept
{
    reset();
}

void stream::reset(std::uint64_t application_error) noexcept
{
    auto state = state_;
    if (!state)
    {
        return;
    }
    if (!is_unidirectional() || is_local())
    {
        SSL_STREAM_RESET_ARGS args{application_error};
        SSL_stream_reset(state->ssl, &args, sizeof(args));
    }
    state->reset = true;
    try
    {
        state->owner->owner->schedule_tick();
    }
    catch (...)
    {
        state->owner->owner->failure = std::current_exception();
        state->owner->owner->close();
    }
    state->owner->owner->notify();
}

listener::listener(io_context& io, udp::endpoint local, const context_type& config)
{
    if (config.state_->mode != role::server)
    {
        throw std::invalid_argument("QUIC listener requires server configuration");
    }
    state_ = std::make_shared<engine>(io, std::move(local), config.state_);
    state_->ssl = SSL_new_listener(config.state_->ssl, 0);
    if (!state_->ssl)
    {
        fail("QUIC listener");
    }
    set_bio(state_->ssl, state_->socket);
    required(SSL_listen(state_->ssl), "QUIC listen");
    start(state_);
}

listener::~listener()
{
    close();
}

void listener::close() noexcept
{
    auto state = state_;
    if (state)
    {
        state->close();
    }
}

udp::endpoint listener::local_endpoint() const
{
    return state_->socket.local_endpoint();
}

io_context& listener::context() const noexcept
{
    return state_->io;
}

bool listener::is_open() const noexcept
{
    return state_ && state_->open && !state_->io.stopped();
}

task<connection> listener::accept(std::chrono::milliseconds timeout)
{
    auto engine = state_;
    guard operation(engine->accepting);
    for (;;)
    {
        engine->check();
        ERR_clear_error();
        auto* ssl = SSL_get_accept_connection_queue_len(engine->ssl)
                        ? SSL_accept_connection(engine->ssl, SSL_ACCEPT_CONNECTION_NO_BLOCK)
                        : nullptr;
        if (ssl)
        {
            std::unique_ptr<SSL, decltype(&SSL_free)> accepted(ssl, SSL_free);
            auto state = std::make_shared<connection_state>();
            state->owner = engine;
            state->ssl = accepted.release();
            state->owned_ssl = true;
            configure_connection(ssl);
            co_await handshake(state, timeout);
            co_return connection(std::move(state));
        }
        if (ERR_peek_error())
        {
            fail("QUIC accept connection");
        }
        co_await engine::event{*engine};
    }
}
} // namespace pace::PACE_QUIC_IMPL

namespace pace::PACE_QUIC_IMPL
{
void quic_driver::wake(PACE_QUIC_IMPL::connection& connection)
{
    if (connection.state_)
    {
        connection.state_->owner->schedule_tick();
    }
}

static_assert(byte_stream<stream>);
} // namespace pace::PACE_QUIC_IMPL
#endif
