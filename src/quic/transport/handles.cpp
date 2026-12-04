#include <pace/quic/connection.hpp>
#include "net/socket_address.hpp"
#include "quic/driver.hpp"
#include "quic/transport/state.hpp"

namespace pace::quic::native
{
namespace
{
task<void> handshake(std::shared_ptr<connection_state> state, std::chrono::milliseconds timeout)
{
    auto now = clock::now();
    auto max_wait = std::chrono::duration_cast<std::chrono::milliseconds>(never - now);
    auto until = timeout >= max_wait ? never : now + std::max(timeout, std::chrono::milliseconds::zero());
    while (!state->connected)
    {
        state->check(false);
        if (clock::now() >= until)
        {
            throw std::system_error(std::make_error_code(std::errc::timed_out));
        }
        co_await state->events.wait(until);
    }
    state->check();
}

std::shared_ptr<stream_state> handle(const std::shared_ptr<connection_state>& state, std::shared_ptr<stream_buffer> s)
{
    if (!s)
    {
        return {};
    }
    auto result = std::make_shared<stream_state>();
    result->owner = state;
    result->data = std::move(s);
    return result;
}

std::shared_ptr<stream_state> incoming(const std::shared_ptr<connection_state>& c)
{
    c->check();
    if (c->incoming.empty())
    {
        return {};
    }
    auto result = handle(c, c->incoming.front());
    c->incoming.pop_front();
    return result;
}
} // namespace

} // namespace pace::quic::native

namespace pace::quic
{
transport_options::transport_options()
    : tokens_(std::make_shared<native::token_cache>())
{
}

void transport_options::set_max_datagram_frame_size(std::size_t bytes)
{
    if (bytes > 65527)
    {
        throw std::invalid_argument("QUIC DATAGRAM limit exceeds the QUIC UDP payload limit");
    }
    datagram_limit_ = bytes;
}

void transport_options::set_version(std::uint32_t version)
{
    if (version != wire::v1 && version != wire::v2)
    {
        throw std::invalid_argument("unsupported QUIC version");
    }
    set_versions({version, version == wire::v1 ? wire::v2 : wire::v1});
}

void transport_options::set_versions(std::vector<std::uint32_t> versions)
{
    const auto initial = versions.empty() ? 0 : versions.front();
    set_versions(std::move(versions), initial);
}

void transport_options::set_versions(std::vector<std::uint32_t> versions, std::uint32_t initial)
{
    if (versions.size() > 2 || std::ranges::find(versions, initial) == versions.end()
        || std::ranges::any_of(versions, [](auto v) { return v != wire::v1 && v != wire::v2; })
        || (versions.size() == 2 && versions.front() == versions.back()))
    {
        throw std::invalid_argument("invalid QUIC version list");
    }
    versions_ = std::move(versions);
    initial_version_ = initial;
}

void transport_options::set_idle_timeout(std::chrono::milliseconds timeout)
{
    if (timeout.count() < 0 || timeout > std::chrono::hours(24 * 365))
    {
        throw std::invalid_argument("invalid native QUIC idle timeout");
    }
    idle_timeout_ = timeout;
}

void transport_options::set_qlog(trace::qlog destination)
{
    log_destination_ = std::move(destination);
}

void transport_options::set_initial_max_path_id(std::optional<std::uint32_t> limit)
{
    if (limit && *limit > native::max_additional_paths)
    {
        throw std::invalid_argument("native QUIC supports up to eight additional paths");
    }
    initial_max_path_id_ = limit;
}

void transport_options::disable_active_migration(bool disable)
{
    disable_migration_ = disable;
}

void transport_options::require_retry(bool enable)
{
    retry_ = enable;
}

} // namespace pace::quic

namespace pace::quic::native
{
configuration::configuration(tls::config cfg, role value, const transport_options& options)
    : settings(std::move(cfg))
    , mode(value)
    , versions(options.versions_)
    , initial_version(options.initial_version_)
    , datagram_limit(options.datagram_limit_)
    , initial_max_path_id(options.initial_max_path_id_)
    , retry(options.retry_)
    , disable_migration(options.disable_migration_)
    , log_destination(options.log_destination_)
    , idle_timeout(options.idle_timeout_)
    , tokens(options.tokens_)
{
    if (settings.alpn.empty())
    {
        settings.alpn = {"pace-quic"};
    }
    std::size_t size = 0;
    for (const auto& value : settings.alpn)
    {
        if (value.empty() || value.size() > 255)
        {
            throw std::invalid_argument("invalid QUIC ALPN");
        }
        size += 1 + value.size();
    }
    if (!size || size > 65535)
    {
        throw std::invalid_argument("invalid QUIC ALPN protocols");
    }
}

void connection::receive_external(std::span<const std::byte> payload, udp::endpoint peer, const udp::packet_info& info)
{
    state_->owner->inject(payload, std::move(peer), info);
}

connection::connection(
    io_context& io,
    const tls::config& settings,
    const transport_options& options,
    policy_factory factory
)
{
    auto config = std::make_shared<configuration>(settings, role::client, options);
    state_ = std::make_shared<connection_state>(
        std::make_shared<engine>(io, udp::endpoint{"0.0.0.0", 0}, std::move(config), std::move(factory))
    );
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
    return state_ && state_->open && state_->owner->open && !context().stopped();
}

std::string connection::server_name() const
{
    return state_ && state_->tls && state_->connected
               ? std::string(pace::quic::quic_driver::server_name(std::as_const(*state_->tls)))
               : std::string{};
}

std::string connection::selected_protocol() const
{
    return state_ && state_->tls && state_->connected ? std::string(state_->tls->alpn()) : std::string{};
}

const crypto::certificate_chain& connection::peer_certificates() const noexcept
{
    static const crypto::certificate_chain empty;
    return state_ && state_->tls && state_->connected ? state_->tls->peer_certificates() : empty;
}

std::uint64_t connection::peer_bidi_limit() const
{
    return state_->local.max_bidi;
}

std::uint64_t connection::outgoing_bidi_credit() const
{
    const auto opened = state_->opened[false];
    return std::max(state_->remote.max_bidi, opened) - opened;
}

void connection::close(std::uint64_t application_error) noexcept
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

task<void> connection::connect(udp::endpoint peer, std::string name, std::chrono::milliseconds timeout)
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
        if (!peer.port || name.empty() || name.find('\0') != std::string::npos)
        {
            throw std::invalid_argument("invalid QUIC peer");
        }
        auto address = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
        auto& port = state->owner->port;
        if (!port.receive && canonical(port.local(port.state.get())).family != address.family())
        {
            throw std::invalid_argument("external UDP port and peer address families differ");
        }
        if (address.family() == address_family::ipv6 && port.receive)
        {
            state->owner->port = state->owner->policies.socket(context(), udp::endpoint{"::", 0});
        }
        state->peer = net::socket_endpoint<udp::endpoint>(address.data(), address.length);
        state->start(std::move(name));
        state->owner->start();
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
task<stream> connect_early_owned(
    connection& owner,
    udp::endpoint peer,
    std::string name,
    std::vector<std::byte> request,
    std::chrono::milliseconds timeout
)
{
    std::vector<std::vector<std::byte>> requests{request};
    auto streams = co_await owner.connect_early_batch(std::move(peer), std::move(name), std::move(requests), timeout);
    if (!streams.empty())
    {
        co_return std::move(streams.front());
    }
    auto result = co_await owner.open_stream();
    co_await result.write_all(request);
    co_return result;
}
} // namespace

task<stream> connection::connect_early(
    udp::endpoint peer,
    std::string name,
    std::span<const std::byte> request,
    std::chrono::milliseconds timeout
)
{
    return connect_early_owned(
        *this,
        std::move(peer),
        std::move(name),
        std::vector<std::byte>(request.begin(), request.end()),
        timeout
    );
}

task<std::vector<stream>> connection::connect_early_batch(
    udp::endpoint peer,
    std::string name,
    std::vector<std::vector<std::byte>> requests,
    std::chrono::milliseconds timeout
)
{
    return connect_early_batch(std::move(peer), std::move(name), std::move(requests), timeout, false);
}

task<std::vector<stream>> connection::connect_early_batch(
    udp::endpoint peer,
    std::string name,
    std::vector<std::vector<std::byte>> requests,
    std::chrono::milliseconds timeout,
    bool finish_requests
)
{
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
        co_await connect(std::move(peer), std::move(name), timeout);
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

bool connection::resumed() const noexcept
{
    return state_ && state_->tls && state_->tls->resumed();
}

bool connection::ech_accepted() const noexcept
{
    return state_ && state_->tls && state_->tls->ech_accepted();
}

bool connection::early_data_accepted() const noexcept
{
    return state_ && state_->tls && state_->tls->early_data_accepted();
}

void* connection::congestion_state() const
{
    return state_->controller_for(state_->selected_path).controller;
}

std::uint32_t connection::negotiated_version() const noexcept
{
    return state_ && state_->connected ? state_->version : 0;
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

std::optional<path_statistics> connection::statistics(std::uint32_t id) const
{
    state_->check();
    if (!state_->usable(id))
    {
        return std::nullopt;
    }
    return state_->statistics_for(id);
}

transport_statistics connection::statistics() const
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

std::size_t connection::max_datagram_size() const
{
    state_->check();
    const auto limit = state_->remote.max_datagram_frame_size;
    // Reserve room for a maximum-length CID even if the peer rotates CIDs after enqueue.
    constexpr std::size_t overhead = short_header_budget + 1;
    return limit ? static_cast<std::size_t>(std::min<std::uint64_t>(state_->largest_send_mtu() - overhead, limit - 1))
                 : 0;
}

std::size_t connection::max_receive_datagram_size() const noexcept
{
    const auto limit = state_->local.max_datagram_frame_size;
    return limit ? static_cast<std::size_t>(limit - 1) : 0;
}

std::size_t connection::max_send_datagram_size() const noexcept
{
    const auto limit = state_->remote.max_datagram_frame_size;
    return limit ? static_cast<std::size_t>(
                       std::min<std::uint64_t>(state_->remote.max_udp - short_header_budget - 1, limit - 1)
                   )
                 : 0;
}

void connection::send_datagram(std::span<const std::byte> data)
{
    const auto max_size = max_datagram_size();
    if (!state_->remote.max_datagram_frame_size)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    if (data.size() > max_size)
    {
        throw std::length_error("QUIC DATAGRAM too large");
    }
    if (state_->queued_datagrams >= connection_state::datagram_queue_limit)
    {
        throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
    }
    auto frame = std::make_shared<transmission>();
    frame->unreliable = true;
    frame->data.push_back(std::byte{0x30});
    wire::append(frame->data, {reinterpret_cast<const std::byte*>(data.data()), data.size()});
    state_->space(kind::application).pending.push_back(std::move(frame));
    ++state_->queued_datagrams;
    state_->schedule();
}

bool connection::datagrams_negotiated() const noexcept
{
    return state_->local.max_datagram_frame_size && state_->remote.max_datagram_frame_size;
}

std::optional<std::vector<std::byte>> connection::try_receive_datagram()
{
    if (state_->datagrams.empty())
    {
        return std::nullopt;
    }
    auto result = std::move(state_->datagrams.front());
    state_->datagrams.pop_front();
    return result;
}

task<std::vector<std::byte>> connection::receive_datagram()
{
    auto state = state_;
    state->check();
    if (!state->local.max_datagram_frame_size)
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    guard operation(state->reading_datagram);
    while (state->datagrams.empty())
    {
        co_await state->events.wait();
        state->check();
    }
    auto result = std::move(state->datagrams.front());
    state->datagrams.pop_front();
    co_return result;
}

bool connection::can_update_keys() const noexcept
{
    return is_open() && state_->confirmed && state_->phase_acked;
}

void connection::update_keys()
{
    state_->check();
    state_->change_keys();
    state_->enqueue(kind::application, control({1}));
}

void connection::rotate_connection_id()
{
    state_->rotate();
}

task<stream> connection::open_stream(stream_type type)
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
        co_await state->events.wait();
    }
}

std::optional<stream> connection::try_open_stream(stream_type type)
{
    guard operation(state_->opening);
    state_->check();
    if (auto s = handle(state_, state_->new_stream(type)))
    {
        return stream(std::move(s));
    }
    return {};
}

std::optional<stream> connection::try_accept_stream()
{
    guard operation(state_->accepting);
    if (auto s = incoming(state_))
    {
        return stream(std::move(s));
    }
    return {};
}

task<stream> connection::accept_stream()
{
    auto state = state_;
    guard operation(state->accepting);
    for (;;)
    {
        if (auto s = incoming(state))
        {
            co_return stream(std::move(s));
        }
        co_await state->events.wait();
    }
}

task<void> connection::wait_events()
{
    auto state = state_;
    state->check();
    co_await state->events.wait();
    state->check();
}

void listener::receive_external(std::span<const std::byte> payload, udp::endpoint peer, const udp::packet_info& info)
{
    state_->inject(payload, std::move(peer), info);
}

listener::listener(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    const transport_options& options,
    policy_factory factory
)
{
    auto config = std::make_shared<configuration>(cfg, role::server, options);
    // Reject unusable TLS settings here: a connection started by an Initial has nobody to tell.
    auto settings = config->settings;
    if (settings.quic_parameters)
    {
        throw std::invalid_argument("QUIC owns its TLS transport parameters");
    }
    settings.quic_parameters = std::vector<std::byte>{std::byte{0}};
    (void)tls::handshake13::server(std::move(settings));
    state_ = std::make_shared<engine>(io, std::move(local), std::move(config), std::move(factory));
    state_->start();
}

listener::~listener()
{
    close();
}

void listener::close() noexcept
{
    state_->close();
}

bool listener::is_open() const noexcept
{
    return state_->open && !state_->io.stopped();
}

io_context& listener::context() const noexcept
{
    return state_->io;
}

udp::endpoint listener::local_endpoint() const
{
    return state_->port.local(state_->port.state.get());
}

task<connection> listener::accept_connection(std::chrono::milliseconds handshake_timeout)
{
    auto state = state_;
    guard operation(state->accepting);
    for (;;)
    {
        state->check();
        if (!state->pending.empty())
        {
            break;
        }
        co_await state->events.wait();
    }
    auto c = std::move(state->pending.front());
    state->pending.pop_front();
    connection result(c);
    try
    {
        co_await handshake(c, handshake_timeout);
    }
    catch (...)
    {
        result.close();
        throw;
    }
    co_return result;
}
} // namespace pace::quic::native

namespace pace::quic
{
void quic_driver::wake(native::connection& c)
{
    if (c.state_)
    {
        c.state_->schedule();
    }
}

void quic_driver::limit_initial_streams(native::listener& listener, std::uint64_t bidi, std::uint64_t uni)
{
    listener.state_->config->initial_bidi_streams = bidi;
    listener.state_->config->initial_uni_streams = uni;
}
} // namespace pace::quic
