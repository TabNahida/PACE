#include <pace/dns/encrypted.hpp>
#include <pace/net/stream_io.hpp>
#include <pace/quic.hpp>
#include <pace/runtime/channel.hpp>
#include "dns/transport.hpp"
#include "dns_encrypted/framing.hpp"
#include "dns_encrypted/profiles.hpp"
#include "quic/driver.hpp"

#include <map>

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

task<void> reject_peer_streams(std::shared_ptr<quic::connection> connection)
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
}

task<std::size_t> read_doq(quic::stream& stream, std::span<std::byte> bytes)
{
    for (;;)
    {
        if (quic::quic_driver::peer_reset(stream))
        {
            throw std::system_error(std::make_error_code(std::errc::connection_reset), "DoQ stream was reset");
        }
        // STOP_SENDING can arrive after our FIN while the reply is still pending.
        if (quic::quic_driver::peer_stop(stream))
        {
            wire::malformed();
        }
        if (auto size = quic::quic_driver::try_read(stream, bytes))
        {
            co_return *size;
        }
        co_await quic::quic_driver::wait_events(stream);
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
        opener.try_send(1);
    }

    ~doq_slot()
    {
        if (connection)
        {
            connection->close();
        }
    }

    channel<int> opener;
    std::shared_ptr<quic::connection> connection;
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
    std::map<std::string, std::shared_ptr<doq_slot>> servers;

    task<std::shared_ptr<quic::connection>> connect(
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
        const quic::context trust(quic::role::client, settings);
        auto& io = this_context();
        auto connection = std::make_shared<quic::connection>(io, trust);
        const udp::endpoint peer{endpoint.address, endpoint.port, endpoint.family, endpoint.scope_id};
        if (configure_early && safe && settings.max_early_data && settings.resume)
        {
#ifdef PACE_QUIC_NATIVE
            std::vector<std::string> queries{frame};
            auto streams = co_await connection
                               ->connect_early_batch(peer, name, std::move(queries), std::chrono::seconds(10), true);
            if (!streams.empty())
            {
                opened.emplace(std::move(streams.front()));
            }
#else
            opened.emplace(co_await connection->connect_early(peer, name, frame));
            opened->finish_write();
#endif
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
        io.spawn(reject_peer_streams(connection));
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
                || (stream && !quic::quic_driver::peer_reset(*stream) && quic::quic_driver::peer_stop(*stream))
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
    return std::make_shared<transport>(transport{
        port,
        fallback,
        [name = std::move(server_name), config = std::move(configuration), early = options.allow_early_data]
        { return doq_driver{name, config, early, {}}; }
    });
}
} // namespace pace::dns
