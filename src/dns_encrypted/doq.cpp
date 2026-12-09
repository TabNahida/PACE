#include <pace/dns/encrypted.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>
#include <pace/runtime/channel.hpp>
#include "dns/transport.hpp"
#include "dns_encrypted/framing.hpp"
#include "dns_encrypted/profiles.hpp"
#include "quic/driver.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <span>
#include <vector>

namespace pace::dns
{
namespace
{
constexpr std::uint64_t doq_protocol_error = 0x2;
constexpr std::uint64_t doq_request_cancelled = 0x3;

bool replay_safe(record_type type)
{
    const auto value = static_cast<std::uint16_t>(type);
    // Standard QUERY only. Exclude zone transfers, transaction signatures and other meta-QTYPEs.
    return value > 0 && value < 249;
}

// The datagram path from custom_transport::open_datagram that carries one QUIC connection.
struct packet_relay
{
    packet_relay(any_datagram_transport<udp::endpoint> transport, udp::endpoint target)
        : path(std::move(transport))
        , peer(std::move(target))
        , output(path.context(), 64)
    {
    }

    packet_relay(const packet_relay&) = delete;
    packet_relay& operator=(const packet_relay&) = delete;

    ~packet_relay()
    {
        path.close();
    }

    // After the connection ended: stop taking packets, let the queue drain (its CONNECTION_CLOSE among them), and
    // close the path after a short linger even if a send never completes on an application path.
    static void retire(const std::shared_ptr<packet_relay>& relay)
    {
        relay->output.close();
        constexpr auto linger = std::chrono::milliseconds(100);
        try
        {
            relay->linger = relay->path.context().call_after(
                linger,
                [weak = std::weak_ptr(relay)]
                {
                    if (const auto self = weak.lock())
                    {
                        self->path.close();
                    }
                }
            );
        }
        catch (...)
        {
            relay->path.close();
        }
    }

    any_datagram_transport<udp::endpoint> path;
    udp::endpoint peer;
    channel<std::vector<std::byte>> output;
    io_context::timer_handle linger;
};

struct relayed_policies : quic::default_policies
{
    using packet_io = quic::io::injected;
};

using relayed_connection = quic::basic_connection<relayed_policies>;

// Sends queued packets in order; once the queue is closed and empty, closes the path, which ends receive_packets.
task<void> forward_packets(std::shared_ptr<packet_relay> relay)
{
    try
    {
        while (auto packet = co_await relay->output.receive())
        {
            try
            {
                co_await relay->path.send_to(*packet, relay->peer);
            }
            catch (const std::system_error&)
            {
                // A lost packet is QUIC's to recover; a closed path ends the relay.
                if (!relay->path.is_open())
                {
                    throw;
                }
            }
        }
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): the path is closed below either way
    {
    }
    relay->output.close();
    relay->path.close();
}

task<void> receive_packets(std::shared_ptr<packet_relay> relay, std::shared_ptr<relayed_connection> connection)
{
    std::vector<std::byte> buffer(65535);
    try
    {
        for (;;)
        {
            const auto packet = co_await relay->path.receive_from(buffer);
            if (!packet.truncated && same_peer(packet.sender, relay->peer))
            {
                connection->inject(std::span<const std::byte>(buffer).first(packet.size), relay->peer);
            }
        }
    }
    catch (const std::system_error&) // NOLINT(bugprone-empty-catch): without its path the connection is closed
    {
    }
    connection->close();
}

task<void> reject_peer_streams(std::shared_ptr<quic::connection_base> connection, std::shared_ptr<packet_relay> relay)
{
    try
    {
        (void)co_await connection->accept_stream();
        connection->close(doq_protocol_error);
    }
    catch (const std::system_error&)
    {
        // Ending the connection also ends the accept.
        connection->close();
    }
    if (relay)
    {
        try
        {
            // Let the connection queue its CONNECTION_CLOSE before the relay stops taking packets.
            co_await this_context().yield();
        }
        catch (const std::system_error&) // NOLINT(bugprone-empty-catch): a stopping context closes the relay anyway
        {
        }
        packet_relay::retire(relay);
    }
}

task<std::size_t> read_doq(quic::stream& stream, std::span<std::byte> bytes)
{
    for (;;)
    {
        if (quic::detail::driver::peer_reset(stream))
        {
            throw std::system_error(std::make_error_code(std::errc::connection_reset), "DoQ stream was reset");
        }
        // STOP_SENDING can arrive after our FIN while the reply is still pending.
        if (quic::detail::driver::peer_stop(stream))
        {
            wire::malformed();
        }
        if (auto size = quic::detail::driver::try_read(stream, bytes))
        {
            co_return *size;
        }
        co_await quic::detail::driver::wait_events(stream);
    }
}

task<std::string> read_frame_part(quic::stream& stream, std::size_t size)
{
    std::string bytes(size, '\0');
    auto pending = as_writable_bytes(bytes);
    while (!pending.empty())
    {
        const auto read = co_await read_doq(stream, pending);
        if (!read)
        {
            wire::malformed();
        }
        pending = pending.subspan(read);
    }
    co_return bytes;
}

struct doq_slot
{
    explicit doq_slot(io_context& io)
        : opener(io, 1)
    {
        (void)opener.try_send(1);
    }

    ~doq_slot()
    {
        if (connection)
        {
            connection->close();
        }
    }

    channel<int> opener;
    std::shared_ptr<quic::connection_base> connection;
    std::shared_ptr<const tls::session_ticket> ticket;
    io_context::timer_handle idle;
    std::size_t active = 0;
};

struct active_query
{
    std::shared_ptr<doq_slot> slot;
    std::chrono::milliseconds timeout;

    active_query(std::shared_ptr<doq_slot> value, std::chrono::milliseconds idle)
        : slot(std::move(value))
        , timeout(idle)
    {
        slot->idle.cancel();
        ++slot->active;
    }

    active_query(const active_query&) = delete;
    active_query& operator=(const active_query&) = delete;

    ~active_query()
    {
        if (--slot->active == 0 && slot->connection && slot->connection->is_open())
        {
            try
            {
                slot->idle = slot->connection->context().call_after(
                    timeout,
                    [weak = std::weak_ptr(slot)]
                    {
                        if (auto state = weak.lock())
                        {
                            state->connection->close();
                            state->connection.reset();
                        }
                    }
                );
            }
            catch (...)
            {
                slot->connection->close();
                slot->connection.reset();
            }
        }
    }
};

struct doq_driver
{
    std::string name;
    tls::config config;
    bool early;
    std::shared_ptr<const custom_transport> via;
    std::map<std::string, std::shared_ptr<doq_slot>> servers;

    // A QUIC connection over PACE's UDP socket, or over a path from via.open_datagram fed by a relay.
    task<std::pair<std::shared_ptr<quic::connection_base>, std::shared_ptr<packet_relay>>> open(
        const udp::endpoint& peer,
        const tls::config& settings
    ) const
    {
        auto& io = this_context();
        if (!via)
        {
            std::shared_ptr<quic::connection_base> direct = std::make_shared<quic::connection>(io, settings);
            co_return std::pair{std::move(direct), std::shared_ptr<packet_relay>()};
        }
        auto path = co_await via->open_datagram(peer);
        auto relay = std::make_shared<packet_relay>(std::move(path), peer);
        // A fixed placeholder: the relay, not a socket, owns the local side.
        const udp::endpoint local{peer.family == address_family::ipv6 ? "::" : "0.0.0.0", 1, peer.family};
        quic::io::injected port{
            local,
            [relay](std::span<const std::byte> data, const udp::endpoint&, const udp::packet_info&) -> task<std::size_t>
            {
                // Datagram semantics: with 64 packets already waiting for the path, drop this one as a congested
                // link would; QUIC retransmits.
                (void)relay->output.try_send(std::vector<std::byte>(data.begin(), data.end()));
                co_return data.size();
            }
        };
        auto connection = std::make_shared<relayed_connection>(io, settings, std::move(port));
        io.spawn(forward_packets(relay));
        io.spawn(receive_packets(relay, connection));
        std::shared_ptr<quic::connection_base> relayed = std::move(connection);
        co_return std::pair{std::move(relayed), std::move(relay)};
    }

    task<std::shared_ptr<quic::connection_base>> connect(
        const std::shared_ptr<doq_slot>& slot,
        const tcp::endpoint& endpoint,
        const std::string& frame,
        bool safe,
        std::optional<quic::stream>& opened,
        tls::config settings
    )
    {
        const bool configure_early = early && !settings.insecure_skip_verify;
        if (configure_early && slot->ticket)
        {
            settings.resume = slot->ticket;
        }
        if (configure_early)
        {
            settings.on_ticket = [weak = std::weak_ptr(slot), notify = config.on_ticket](auto ticket)
            {
                if (auto state = weak.lock())
                {
                    state->ticket = ticket;
                }
                if (notify)
                {
                    notify(std::move(ticket));
                }
            };
        }
        auto& io = this_context();
        const auto peer = datagram_peer(endpoint);
        auto [connection, relay] = co_await open(peer, settings);
        std::exception_ptr failure;
        try
        {
            if (configure_early && safe && settings.max_early_data && settings.resume)
            {
                std::vector<std::vector<std::byte>> queries{{as_bytes(frame).begin(), as_bytes(frame).end()}};
                auto streams =
                    co_await connection->connect_early_batch(peer, name, std::move(queries), quic::early_fin::finish);
                if (!streams.empty())
                {
                    opened.emplace(std::move(streams.front()));
                }
            }
            else
            {
                co_await connection->connect(peer, name);
            }
            if (connection->selected_protocol() != "doq")
            {
                connection->close(doq_protocol_error);
                throw std::system_error(std::make_error_code(std::errc::protocol_error), "DoQ requires ALPN doq");
            }
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        if (failure)
        {
            connection->close();
            if (relay)
            {
                packet_relay::retire(relay);
            }
            std::rethrow_exception(failure);
        }
        io.spawn(reject_peer_streams(connection, relay));
        co_return connection;
    }

    task<std::optional<wire::message>> operator()(
        const tcp::endpoint& peer,
        const wire::question& q,
        bool strict_case,
        std::chrono::milliseconds idle_timeout,
        deadline fallback_deadline
    )
    {
        auto& value = servers[endpoint_key(peer)];
        if (!value)
        {
            value = std::make_shared<doq_slot>(this_context());
        }
        const active_query active(value, idle_timeout);
        const auto& slot = active.slot;
        const auto query = wire::encrypted_question(q);
        std::string frame;
        wire::append16(frame, static_cast<std::uint16_t>(query.packet.size()));
        frame += query.packet;

        (void)co_await slot->opener.receive();
        connection_gate guard(slot->opener);
        std::optional<quic::stream> stream;
        if (!slot->connection || !slot->connection->is_open())
        {
            // An early query can already have been sent. Keep plaintext fallback off that path.
            const bool safe = replay_safe(q.type);
            const bool may_send_early = early && safe && config.max_early_data && (slot->ticket || config.resume);
            const auto budget = may_send_early ? deadline{} : fallback_deadline;
            auto retry = [&] { return connect(slot, peer, frame, false, stream, without_authentication(config)); };
            auto connected = co_await establish(
                connect(slot, peer, frame, safe, stream, config),
                retry,
                !config.insecure_skip_verify,
                budget
            );
            if (!connected)
            {
                co_return std::nullopt;
            }
            slot->connection = std::move(*connected);
        }
        const auto connection = slot->connection;
        const bool already_sent = stream.has_value();
        const auto token = co_await this_task::cancellation();
        try
        {
            if (!stream)
            {
                stream.emplace(co_await connection->open_stream());
            }
            guard.release();
            if (!already_sent)
            {
                co_await stream->write_all(as_bytes(frame));
                stream->finish_write();
            }
            const auto header = co_await read_frame_part(*stream, 2);
            const auto packet = co_await read_frame_part(*stream, doq_size(header));
            auto reply = doq_reply(packet, query, strict_case);
            std::array<std::byte, 1> extra{};
            try
            {
                constexpr auto fin_grace = std::chrono::milliseconds(100);
                if (co_await with_deadline(deadline::after(fin_grace), read_doq(*stream, extra)))
                {
                    wire::malformed();
                }
            }
            catch (const std::system_error& error)
            {
                token.throw_if_cancelled();
                if (error.code() != std::errc::timed_out)
                {
                    throw;
                }
                connection->close(doq_protocol_error);
            }
            co_return reply;
        }
        catch (const std::system_error& error)
        {
            if (token.error())
            {
                if (stream)
                {
                    stream->reset(doq_request_cancelled);
                }
            }
            else if (
                error.code().category() == error_category()
                || (stream && !quic::detail::driver::peer_reset(*stream) && quic::detail::driver::peer_stop(*stream))
            )
            {
                connection->close(doq_protocol_error);
                wire::malformed();
            }
            else if (error.code() == std::errc::operation_canceled)
            {
                if (!stream || !connection->is_open())
                {
                    connection->close();
                    if (slot->connection == connection)
                    {
                        slot->connection.reset();
                    }
                }
                throw std::system_error(std::make_error_code(std::errc::connection_reset), "DoQ stream was reset");
            }
            throw;
        }
    }
};
} // namespace

std::shared_ptr<const transport> dns_over_quic(std::string server_name, tls::config configuration, doq_options options)
{
    if ((options.via.open_datagram || options.via.open_stream) && !options.via.open_datagram)
    {
        throw std::invalid_argument("DNS over QUIC through a custom transport needs open_datagram");
    }
    if (server_name.empty() || server_name.size() > 253 || server_name.ends_with('.')
        || server_name.find('\0') != std::string::npos)
    {
        throw std::invalid_argument("invalid DoQ peer name");
    }
    constexpr std::uint16_t port = 853;
    const auto fallback = fallback_port(options.profile, configuration, options.plaintext_port, port);
    configuration.alpn = {"doq"};
    if (!options.allow_early_data || configuration.insecure_skip_verify)
    {
        configuration.max_early_data = 0;
    }
    auto via = custom_route(options.via);
    return std::make_shared<transport>(transport{
        port,
        fallback,
        [name = std::move(server_name), config = std::move(configuration), early = options.allow_early_data, via]
        { return doq_driver{name, config, early, via, {}}; },
        {},
        via
    });
}
} // namespace pace::dns
