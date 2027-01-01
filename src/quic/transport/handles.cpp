#include <pace/quic/connection.hpp>
#include <pace/runtime/operation.hpp>
#include "net/socket_address.hpp"
#include "quic/driver.hpp"
#include "quic/transport/engine.hpp"
#include "quic/transport/workers.hpp"
#include "tls/configuration.hpp"

#include <type_traits>
#include <utility>

namespace pace::quic::detail
{
namespace
{
task<void> handshake(std::shared_ptr<connection_state> state)
{
    const auto timeout = state->owner->config->handshake_timeout;
    auto now = clock::now();
    auto max_wait = std::chrono::duration_cast<std::chrono::milliseconds>(never - now);
    auto until = !timeout || *timeout >= max_wait ? never : now + *timeout;
    while (!state->connected)
    {
        state->check(false);
        if (clock::now() >= until)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out));
        }
        co_await io_of(*state).events.wait(until);
    }
    state->check();
}

std::shared_ptr<stream_state> handle(const std::shared_ptr<connection_state>& state, auto&& s)
{
    if (!s)
    {
        return {};
    }
    auto result = std::allocate_shared<stream_state>(send_allocator<stream_state>{});
    result->owner = state;
    result->data = std::forward<decltype(s)>(s);
    return result;
}

std::shared_ptr<stream_state> incoming(const std::shared_ptr<connection_state>& c)
{
    c->check();
    if (c->incoming.empty())
    {
        return {};
    }
    // Bind the queue entry by reference until allocation succeeds.
    auto result = handle(c, std::move(c->incoming.front()));
    c->incoming.pop_front();
    return result;
}
} // namespace

} // namespace pace::quic::detail

namespace pace::quic
{
token_cache::token_cache()
    : store_(std::make_shared<detail::token_store>())
{
}

token_cache::~token_cache() = default;
} // namespace pace::quic

namespace pace::quic
{
using namespace detail;

void connection_base::receive_external(
    std::span<const std::byte> payload,
    udp::endpoint peer,
    const udp::packet_info& info
)
{
    engine_of(*state_).inject(payload, std::move(peer), info);
}

connection_base::connection_base(
    io_context& io,
    const tls::config& settings,
    const transport_options& options,
    policy_factory factory
)
    : context_(&io)
{
    auto config = std::make_shared<configuration>(settings, role::client, options);
    state_ = std::make_shared<connection_io>(
        std::make_shared<engine>(io, udp::endpoint{"0.0.0.0", 0}, std::move(config), std::move(factory))
    );
}

connection_base::connection_base(std::shared_ptr<connection_state> state)
    : state_(std::move(state))
    , context_(&engine_of(*state_).io)
{
}

connection_base::connection_base(connection_base&&) noexcept = default;
connection_base& connection_base::operator=(connection_base&&) noexcept = default;
connection_base::~connection_base() = default;

io_context& connection_base::context() const noexcept
{
    return *context_;
}

bool connection_base::is_open() const noexcept
{
    return state_ && state_->open && state_->owner->live();
}

std::string connection_base::server_name() const
{
    return state_ && state_->tls && state_->connected
               ? std::string(pace::quic::detail::driver::server_name(std::as_const(*state_->tls)))
               : std::string{};
}

std::string connection_base::selected_protocol() const
{
    return state_ && state_->tls && state_->connected ? std::string(state_->tls->selected_protocol()) : std::string{};
}

const crypto::certificate_chain& connection_base::peer_certificates() const noexcept
{
    static const crypto::certificate_chain empty;
    return state_ && state_->tls && state_->connected ? state_->tls->peer_certificates() : empty;
}

std::uint64_t connection_base::peer_bidi_limit() const
{
    return state_->local.max_bidi;
}

std::uint64_t connection_base::outgoing_bidi_credit() const
{
    const auto opened = state_->opened[false];
    return std::max(state_->remote.max_bidi, opened) - opened;
}

void connection_base::close(std::uint64_t application_error) noexcept
{
    if (state_)
    {
        try
        {
            state_->close(application_error, true);
        }
        catch (...)
        {
            state_->stop();
        }
    }
}

task<void> connection_base::connect(udp::endpoint peer, std::string name)
{
    auto state = state_;
    guard operation(state->connecting);
    state->check(false);
    if (state->tls || state->server())
    {
        throw std::logic_error("invalid QUIC connect state");
    }
    try
    {
        // An empty name is allowed only where tls::config::allow_empty_peer_name lets a pin or verify_peer alone
        // authenticate the server.
        if (!peer.port || (name.empty() && tls::peer_name_required(state->owner->config->settings))
            || name.find('\0') != std::string::npos)
        {
            throw std::invalid_argument("invalid QUIC peer");
        }
        auto address = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
        auto& owner = engine_of(*state);
        const bool receives = engine::binding(*owner.port).receive != nullptr;
        if (!receives && canonical(owner.port->local).family != address.family())
        {
            throw std::invalid_argument("external UDP port and peer address families differ");
        }
        if (address.family() == address_family::ipv6 && receives)
        {
            owner.port = owner.open_port(udp::endpoint{"::", 0});
        }
        state->peer = net::socket_endpoint<udp::endpoint>(address.data(), address.length);
        state->start(std::move(name));
        engine_of(*state).start();
        co_await handshake(state);
    }
    catch (...)
    {
        close();
        throw;
    }
}

namespace
{
task<stream> connect_early_owned(
    connection_base& owner,
    udp::endpoint peer,
    std::string name,
    std::vector<std::byte> request
)
{
    std::vector<std::vector<std::byte>> requests{request};
    auto streams = co_await owner.connect_early_batch(std::move(peer), std::move(name), std::move(requests));
    if (!streams.empty())
    {
        co_return std::move(streams.front());
    }
    auto result = co_await owner.open_stream();
    co_await result.write_all(request);
    co_return result;
}
} // namespace

task<stream> connection_base::connect_early(udp::endpoint peer, std::string name, std::span<const std::byte> request)
{
    return connect_early_owned(
        *this,
        std::move(peer),
        std::move(name),
        std::vector<std::byte>(request.begin(), request.end())
    );
}

task<std::vector<stream>> connection_base::connect_early_batch(
    udp::endpoint peer,
    std::string name,
    std::vector<std::vector<std::byte>> requests,
    early_fin end
)
{
    const bool finish_requests = end == early_fin::finish;
    auto state = state_;
    state->check(false);
    if (state->connecting || state->tls)
    {
        throw std::logic_error("invalid QUIC early connect");
    }
    state->finish_early_requests = finish_requests;
    state->early_requests = std::move(requests);
    try
    {
        co_await connect(std::move(peer), std::move(name));
    }
    catch (...)
    {
        state->early_requests.clear();
        throw;
    }
    state->early_requests.clear();
    std::vector<stream> accepted;
    accepted.reserve(state->early_stream_count);
    for (std::size_t i = 0; i < state->early_stream_count; ++i)
    {
        accepted.push_back(stream(handle(state, state->streams.at(4 * i))));
    }
    co_return accepted;
}

bool connection_base::resumed() const noexcept
{
    return state_ && state_->tls && state_->tls->resumed();
}

bool connection_base::ech_accepted() const noexcept
{
    return state_ && state_->tls && state_->tls->ech_accepted();
}

bool connection_base::early_data_accepted() const noexcept
{
    return state_ && state_->tls && state_->tls->early_data_accepted();
}

void* connection_base::congestion_state(std::uint32_t path_id) const
{
    // An additional path gets its controller when it validates; before that there is none to return.
    if (!state_->usable(path_id))
    {
        throw std::invalid_argument("unknown, validating or abandoned QUIC path");
    }
    return state_->controller_for(path_id).controller;
}

std::optional<std::uint64_t> connection_base::peer_transport_error() const noexcept
{
    return state_ ? state_->peer_transport_error : std::nullopt;
}

std::optional<std::uint64_t> connection_base::peer_application_error() const noexcept
{
    return state_ ? state_->peer_application_error : std::nullopt;
}

std::optional<version> connection_base::negotiated_version() const noexcept
{
    if (!state_ || !state_->connected)
    {
        return std::nullopt;
    }
    return static_cast<version>(state_->version);
}

std::optional<tls::negotiated_parameters> connection_base::negotiated() const noexcept
{
    return state_ && state_->connected && state_->tls ? state_->tls->negotiated() : std::nullopt;
}

path_statistics connection_state::statistics_for(std::uint32_t id) const
{
    const auto& r = recovery_for(id);
    const auto& cc = controller_for(id);
    return {
        id,
        r.srtt,
        r.minimum == micros::max() ? micros::zero() : r.minimum,
        r.latest,
        cc.window(cc.controller),
        r.in_flight(),
        cc.rate(cc.controller),
        r.pmtu.current,
        r.ecn,
        r.traffic.packets_sent,
        r.traffic.packets_received,
        r.traffic.packets_lost,
        r.traffic.bytes_sent,
        r.traffic.bytes_received,
        r.local_backup,
        r.backup
    };
}

std::optional<path_statistics> connection_base::statistics(std::uint32_t id) const
{
    state_->check();
    if (!state_->usable(id))
    {
        return std::nullopt;
    }
    return state_->statistics_for(id);
}

transport_statistics connection_base::statistics() const
{
    state_->owner->check();
    const auto& s = *state_;
    const auto stats = s.statistics_for(s.selected_path);
    // Retired path IDs remain in the connection's path table for its lifetime.
    auto total = s.traffic;
    for (const auto& [id, route] : s.paths)
    {
        total += route.recovery.traffic;
    }
    return {
        stats.smoothed_rtt,
        stats.min_rtt,
        stats.latest_rtt,
        stats.congestion_window,
        stats.bytes_in_flight,
        stats.pacing_rate,
        total.packets_sent,
        total.packets_received,
        total.packets_lost,
        total.bytes_sent,
        total.bytes_received,
        stats.path_mtu
    };
}

std::size_t connection_base::max_datagram_size() const
{
    state_->check();
    const auto limit = state_->peer_datagram_limit();
    // Reserve room for a maximum-length CID even if the peer rotates CIDs after enqueue.
    constexpr std::size_t overhead = short_header_budget + 1;
    return limit ? static_cast<std::size_t>(std::min<std::uint64_t>(state_->largest_send_mtu() - overhead, limit - 1))
                 : 0;
}

std::size_t connection_base::max_receive_datagram_size() const noexcept
{
    const auto limit = state_->local.max_datagram_frame_size.value_or(0);
    return limit ? static_cast<std::size_t>(limit - 1) : 0;
}

std::size_t connection_base::max_send_datagram_size() const noexcept
{
    const auto limit = state_->peer_datagram_limit();
    return limit ? static_cast<std::size_t>(
                       std::min<std::uint64_t>(state_->remote.max_udp - short_header_budget - 1, limit - 1)
                   )
                 : 0;
}

void connection_base::send_datagram(std::span<const std::byte> data)
{
    const auto max_size = max_datagram_size();
    if (!state_->peer_datagram_limit())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    if (data.size() > max_size)
    {
        throw std::system_error(std::make_error_code(std::errc::message_size), "QUIC DATAGRAM too large");
    }
    const auto& options = *state_->owner->config;
    if (state_->queued_datagrams >= options.max_queued_datagrams
        || data.size() > options.max_queued_datagram_bytes - state_->queued_datagram_bytes)
    {
        ++state_->datagram_counts.rejected_outgoing;
        throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
    }
    auto frame = std::allocate_shared<transmission>(flight_allocator<transmission>{});
    frame->data.reserve(data.size() + 1);
    wire::datagram_frame{data}.write(frame->data);
    state_->enqueue_datagram(std::move(frame));
}

bool connection_base::datagrams_negotiated() const noexcept
{
    return state_->local.max_datagram_frame_size.value_or(0) && state_->remote.max_datagram_frame_size.value_or(0);
}

std::optional<std::vector<std::byte>> connection_base::try_receive_datagram()
{
    if (state_->datagrams.empty())
    {
        return std::nullopt;
    }
    return state_->datagrams.take();
}

namespace
{
template <class Result>
task<Result> read_datagram(std::shared_ptr<connection_state> state, std::span<std::byte> output)
{
    state->check();
    if (!state->local.max_datagram_frame_size.value_or(0))
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    guard operation(state->reading_datagram);
    while (state->datagrams.empty())
    {
        co_await io_of(*state).events.wait();
        state->check();
    }
    if constexpr (std::is_same_v<Result, datagram_receipt>)
    {
        co_return state->datagrams.take(output);
    }
    else
    {
        co_return state->datagrams.take();
    }
}
} // namespace

task<std::vector<std::byte>> connection_base::receive_datagram()
{
    return read_datagram<std::vector<std::byte>>(state_, {});
}

task<datagram_receipt> connection_base::receive_datagram(std::span<std::byte> output)
{
    return read_datagram<datagram_receipt>(state_, output);
}

datagram_statistics connection_base::datagrams() const
{
    state_->owner->check();
    return state_->datagram_counts;
}

bool connection_base::can_update_keys() const noexcept
{
    return is_open() && state_->confirmed && state_->phase_acked;
}

bool connection_base::reset_stream_at_supported() const noexcept
{
    return state_ && state_->parameters_set && state_->remote.reset_stream_at;
}

void connection_base::update_keys()
{
    state_->check();
    state_->change_keys();
    state_->enqueue(kind::application, wire::encode(wire::ping_frame{}));
}

void connection_base::rotate_connection_id()
{
    state_->rotate();
}

task<stream> connection_base::open_stream(stream_type type)
{
    auto state = state_;
    guard operation(state->opening);
    for (;;)
    {
        state->check();
        if (auto s = handle(state, state->new_stream(type)))
        {
            co_return stream(std::move(s));
        }
        co_await io_of(*state).events.wait();
    }
}

std::optional<stream> connection_base::try_open_stream(stream_type type)
{
    guard operation(state_->opening);
    state_->check();
    if (auto s = handle(state_, state_->new_stream(type)))
    {
        return stream(std::move(s));
    }
    return {};
}

std::optional<stream> connection_base::try_accept_stream()
{
    guard operation(state_->accepting);
    if (auto s = incoming(state_))
    {
        return stream(std::move(s));
    }
    return {};
}

task<stream> connection_base::accept_stream()
{
    auto state = state_;
    guard operation(state->accepting);
    for (;;)
    {
        if (auto s = incoming(state))
        {
            co_return stream(std::move(s));
        }
        co_await io_of(*state).incoming_stream.wait();
    }
}

task<void> connection_base::wait_events()
{
    auto state = state_;
    state->check();
    co_await io_of(*state).events.wait();
    state->check();
}

void listener_base::receive_external(
    std::span<const std::byte> payload,
    udp::endpoint peer,
    const udp::packet_info& info
)
{
    state_->inject(payload, std::move(peer), info);
}

listener_base::listener_base(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    const transport_options& options,
    policy_factory factory
)
{
    auto config = std::make_shared<configuration>(cfg, role::server, options);
    // Reject unusable TLS settings here: a connection started by an Initial has nobody to tell.
    (void)tls::handshake13::server(config->settings, std::vector<std::byte>{std::byte{0}});
    state_ = std::make_shared<engine>(io, std::move(local), std::move(config), std::move(factory));
    state_->start();
}

listener_base::listener_base(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    const transport_options& options,
    policy_factory factory,
    group_member member
)
{
    auto config = std::make_shared<configuration>(cfg, role::server, options);
    (void)tls::handshake13::server(config->settings, std::vector<std::byte>{std::byte{0}});
    auto group = member.group;
    const auto index = member.index;
    state_ = std::make_shared<engine>(io, std::move(local), std::move(config), std::move(factory), std::move(member));
    group->attach(index, state_);
    state_->start();
}

listener_base::~listener_base()
{
    close();
}

void listener_base::close() noexcept
{
    state_->close_listener();
}

bool listener_base::is_open() const noexcept
{
    return state_->live() && !state_->lingering;
}

io_context& listener_base::context() const noexcept
{
    return state_->io;
}

udp::endpoint listener_base::local_endpoint() const
{
    return state_->port->local;
}

task<connection_base> listener_base::accept_connection()
{
    auto state = state_;
    guard operation(state->accepting);
    for (;;)
    {
        state->check();
        if (state->lingering)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        // Only completed handshakes are queued; skip a connection that closed while it waited.
        while (!state->pending.empty())
        {
            auto c = std::move(state->pending.front());
            state->pending.pop_front();
            if (c->open)
            {
                co_return connection_base(std::move(c));
            }
        }
        co_await state->events.wait();
    }
}
} // namespace pace::quic

namespace pace::quic::detail
{
namespace
{
// Long enough for a writable socket, short enough that a full send buffer cannot hold a call: handing one
// datagram to the socket is all that is awaited, not the peer.
constexpr auto close_linger = std::chrono::milliseconds(100);

task<void> await_sent(std::shared_ptr<engine> owner, std::shared_ptr<local_port> output, std::uint64_t sequence)
{
    const auto until = clock::now() + close_linger;
    while (output->finished < sequence && owner->open && !owner->io.stopped() && clock::now() < until)
    {
        co_await owner->sent.wait(until);
    }
}
} // namespace

task<void> driver::flush_close(connection_base& c)
{
    if (!c.state_ || !c.state_->close_output)
    {
        co_return;
    }
    auto& state = *c.state_;
    co_await shield(await_sent(
        std::static_pointer_cast<engine>(state.owner),
        std::exchange(state.close_output, {}),
        state.close_sequence
    ));
}

void driver::wake(connection_base& c)
{
    if (c.state_)
    {
        c.state_->schedule();
    }
}

void driver::limit_initial_streams(listener_base& listener, std::uint64_t bidi, std::uint64_t uni)
{
    listener.state_->config->initial_bidi_streams = bidi;
    listener.state_->config->initial_uni_streams = uni;
}
} // namespace pace::quic::detail
