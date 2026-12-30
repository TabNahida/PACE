#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/tls/stream.hpp>
#include "net/client_operation.hpp"
#include "net/proxy_protocol.hpp"
#include "net/read_storage.hpp"
#include "runtime/resource_limits.hpp"
#include "tls/protocol_driver.hpp"
#include "tls/record.hpp"
#include "tls/wire.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>

namespace pace::tls
{
namespace
{
// Each operation owns its storage across suspension. Keep at most one
// bounded spare per worker and buffer type, separate from gathered output.
template <class Buffer = std::vector<std::byte>>
Buffer& spare_record_buffer()
{
    thread_local Buffer spare;
    return spare;
}

template <class Buffer>
void recycle_record_buffer(Buffer& storage)
{
    auto& spare = spare_record_buffer<Buffer>();
    if (storage.capacity() <= std::size_t{256} * 1024 && storage.capacity() > spare.capacity())
    {
        storage.clear();
        spare.swap(storage);
    }
    Buffer{}.swap(storage);
}

// A gathered relay write is consumed before the first suspension up to
// this limit. Only full-size TLS 1.3 records on TCP can use eight records.
constexpr std::size_t gathered_limit(std::size_t ordinary)
{
    return ordinary == 65536 ? 2 * ordinary : ordinary;
}

template <class Buffer>
struct write_buffer
{
    Buffer bytes = std::exchange(spare_record_buffer<Buffer>(), {});

    write_buffer() = default;
    write_buffer(const write_buffer&) = delete;
    write_buffer& operator=(const write_buffer&) = delete;

    ~write_buffer()
    {
        recycle_record_buffer(bytes);
    }
};
} // namespace

struct stream::implementation
{
    std::optional<tcp::stream> socket;
    std::unique_ptr<detail::transport> transport;
    config configuration;
    role mode;
    std::optional<session> engine;
    std::optional<channel<bool>> output_ready;
    // `prefix` holds ciphertext read from the transport but not yet given to the session, from `prefix_offset`.
    std::vector<std::byte> prefix, pending, early;
    // Application records that arrived while request_client_certificate() waited, in order, not yet read.
    std::deque<std::vector<std::byte>> held;

    // Makes the oldest held record the readable plaintext; false when none is left.
    bool take_held()
    {
        if (held.empty())
        {
            return false;
        }
        recycle_record_buffer(pending);
        pending = std::move(held.front());
        held.pop_front();
        readable = pending;
        return true;
    }

    // Only one receive and one application write can be active. Control records have their own storage.
    static constexpr std::size_t wire_record = 5 + 16640;
    static inline thread_local std::unique_ptr<std::byte[]> small_spare;
    static inline thread_local std::unique_ptr<std::byte[]> bulk_spare;
    std::unique_ptr<std::byte[]> input_buffer;
    std::size_t input_capacity = 0;
    bool full_input = false;
    const bool release_after_copy = pace::detail::limits_for(context().profile()).release_tls_input;
    // Authenticated bytes in input_buffer (one whole record) or pending (assembled session output).
    std::span<const std::byte> readable;
    std::size_t prefix_offset = 0;
    bool in_handshake = false, reading = false, writing = false, relayed = false;
    bool handshake_complete = false;
    bool handed_off = false, local_closed = false, output_busy = false, fatal_output = false, key_limit = false;
    // leave_read() and leave_write(): the direction carries raw transport bytes. `raw_closed`: shutdown_write() sent
    // the transport's FIN after leave_write().
    bool read_left = false, write_left = false, raw_closed = false;

    void require_tls_read() const
    {
        if (read_left)
        {
            throw std::logic_error("TLS reading was left; use read_raw()");
        }
    }

    void require_tls_write() const
    {
        if (write_left)
        {
            throw std::logic_error("TLS writing was left; use write_raw()");
        }
    }

    implementation(tcp::stream wire, config settings, std::span<const std::byte> pre_read, role side)
        : socket(std::move(wire))
        , configuration(std::move(settings))
        , mode(side)
        , prefix(pre_read.begin(), pre_read.end())
    {
    }

    implementation(
        std::unique_ptr<detail::transport> wire,
        config settings,
        std::span<const std::byte> pre_read,
        role side
    )
        : transport(std::move(wire))
        , configuration(std::move(settings))
        , mode(side)
        , prefix(pre_read.begin(), pre_read.end())
    {
    }

    io_context& context() const noexcept
    {
        return socket ? socket->context() : transport->context();
    }

    bool is_open() const noexcept
    {
        return socket ? socket->is_open() : transport->is_open();
    }

    bool duplex() const noexcept
    {
        return socket || transport->supports_concurrent_io();
    }

    void close() noexcept
    {
        if (socket)
        {
            socket->close();
        }
        else
        {
            transport->close();
        }
        if (output_ready)
        {
            output_ready->close();
        }
    }

    struct operation
    {
        bool& active;

        operation(const implementation& state, bool& direction, bool via_relay = false)
            : active(direction)
        {
            const bool exclusive = &direction == &state.in_handshake || !state.duplex();
            if (active || state.in_handshake || state.relayed != via_relay
                || (exclusive && (state.reading || state.writing)))
            {
                throw std::logic_error("another TLS operation is pending");
            }
            active = true;
        }

        operation(const operation&) = delete;
        operation& operator=(const operation&) = delete;

        ~operation()
        {
            active = false;
        }
    };

    void check_context() const
    {
        if (context().stopped())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        if (io_context::current() != &context())
        {
            throw std::logic_error("TLS operation must execute on its owning io_context");
        }
    }

    void check(bool require_handshake = false) const
    {
        check_context();
        if (!is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::bad_file_descriptor));
        }
        if (require_handshake && (!engine || !engine->connected()))
        {
            throw std::logic_error("TLS handshake has not completed");
        }
    }

    session& protocol()
    {
        if (!engine)
        {
            throw std::logic_error("TLS handshake has not started");
        }
        return *engine;
    }

    task<std::size_t> read_some(std::span<std::byte> input, bool* waiting_for_input = nullptr)
    {
        return socket ? socket->read_some(input) : transport->read_some(input, waiting_for_input);
    }

    task<void> write_all(std::span<const std::byte> output)
    {
        return socket ? socket->write_all(output) : transport->write_all(output);
    }

    // Seal and enqueue on the owning reactor. The gate preserves record order when
    // a read generates handshake records or an alert while a write is suspended. With `half_close`, sends the
    // transport's FIN in that order instead (after leave_write()).
    task<void> send(std::span<const std::byte> data, bool half_close = false)
    {
        if (data.empty() && !half_close)
        {
            co_return;
        }
        if (output_busy)
        {
            // Allocate a gate only on contention. Once it exists, its token reserves the
            // next write for the already sealed record, even if its task hasn't resumed.
            if (!output_ready)
            {
                output_ready.emplace(context(), 1);
            }
            if (!(co_await output_ready->receive()))
            {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
            }
        }
        output_busy = true;
        try
        {
            if (half_close)
            {
                if (socket)
                {
                    co_await socket->shutdown_write();
                }
                else
                {
                    co_await transport->shutdown_write();
                }
            }
            else
            {
                co_await write_all(data);
            }
        }
        catch (...)
        {
            // A failed transport write may have sent a partial record. Wake any queued alert writer.
            close();
            throw;
        }
        if (output_ready)
        {
            (void)output_ready->try_send(true);
        }
        else
        {
            output_busy = false;
        }
    }

    static auto enqueue(channel<std::vector<std::byte>>& output, std::vector<std::byte>&& data)
    {
        return output.send(std::move(data));
    }

    std::span<const std::byte> unread_prefix() const noexcept
    {
        return std::span<const std::byte>(prefix).subspan(prefix_offset);
    }

    void clear_prefix() noexcept
    {
        std::vector<std::byte>().swap(prefix);
        prefix_offset = 0;
    }

    void recycle_input() noexcept
    {
        if (input_buffer)
        {
            (input_capacity == wire_record ? small_spare : bulk_spare) = std::move(input_buffer);
            input_capacity = 0;
        }
    }

    // With `single_record`, the session processes at most one record and the rest of the input stays in `prefix`,
    // so that handshakes and read_record() never decrypt past the record they need. Returns whether the call
    // completed an application-data record.
    task<bool> receive(
        bool* waiting_for_input = nullptr,
        channel<std::vector<std::byte>>* output = nullptr,
        std::vector<std::byte>* deferred_flight = nullptr,
        bool single_record = false,
        std::size_t read_limit = 0
    )
    {
        std::span<const std::byte> input = unread_prefix();
        session::record_input direct{};
        const bool buffered = !input.empty();
        recycle_record_buffer(pending);
        recycle_input();
        const bool bulk = socket && full_input && read_limit > wire_record;
        input_capacity = bulk ? 4 * wire_record : wire_record;
        tcp::stream::read_storage scratch{input_capacity, bulk ? bulk_spare : small_spare, input_buffer};
        if (!buffered)
        {
            std::span<std::byte> data;
            std::size_t count = 0;
            if (socket && waiting_for_input)
            {
                // Cancellation while parked leaves the ciphertext on the socket and the connection usable.
                *waiting_for_input = true;
                count = co_await socket->read_interruptible(scratch);
                data = {scratch.data.get(), scratch.size};
            }
            else
            {
                data = scratch.acquire();
                count = co_await read_some(data, waiting_for_input);
            }
            if (waiting_for_input)
            {
                *waiting_for_input = false;
            }
            if (count == 0 || count > data.size())
            {
                wire::reject("TLS EOF before close_notify");
            }
            full_input = count >= wire_record;
            direct.wire = data.first(count);
            input = direct.wire;
        }
        auto& session = protocol();
        session_output result;
        std::exception_ptr error;
        try
        {
            result = session.receive_input(
                input,
                single_record,
                std::exchange(spare_record_buffer(), {}),
                waiting_for_input && !single_record && !buffered ? &direct : nullptr
            );
        }
        catch (...)
        {
            error = std::current_exception();
        }
        if (!single_record || error)
        {
            clear_prefix();
        }
        else if (buffered)
        {
            prefix_offset += result.consumed;
            if (prefix_offset == prefix.size())
            {
                clear_prefix();
            }
        }
        else
        {
            const auto rest = input.subspan(result.consumed);
            prefix.assign(rest.begin(), rest.end());
        }
        if (direct.application.empty())
        {
            scratch.release();
        }
        else if (bulk)
        {
            // Keep the borrowed view valid in one record of storage and return the bulk block before any suspension.
            auto saved =
                small_spare ? std::move(small_spare) : std::make_unique_for_overwrite<std::byte[]>(wire_record);
            std::memcpy(saved.get(), direct.application.data(), direct.application.size());
            direct.application = {saved.get(), direct.application.size()};
            scratch.release();
            input_capacity = wire_record;
            input_buffer = std::move(saved);
        }
        if (error)
        {
            auto alert = session.take_pending_alert();
            fatal_output = !alert.empty();
            try
            {
                if (output && fatal_output)
                {
                    (void)co_await enqueue(*output, std::move(alert));
                }
                else
                {
                    co_await send(alert);
                }
            }
            catch (...) // NOLINT(bugprone-empty-catch): preserve the original TLS failure
            {
            }
            std::rethrow_exception(error);
        }
        if (deferred_flight && session.early_data_offered())
        {
            *deferred_flight = std::move(result.outbound);
        }
        else if (output && !result.outbound.empty())
        {
            if (co_await enqueue(*output, std::move(result.outbound)) != send_status::sent)
            {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled));
            }
        }
        else if (!result.outbound.empty())
        {
            co_await send(result.outbound);
        }
        early.insert(early.end(), result.early_data.begin(), result.early_data.end());
        pending = std::move(result.application);
        readable = direct.application.empty() ? std::span<const std::byte>(pending) : direct.application;
        if (pending.empty())
        {
            recycle_record_buffer(pending);
        }
        co_return result.application_record;
    }

    void disable_early_on_serial_transport()
    {
        if (!duplex())
        {
            configuration.max_early_data = 0;
            for (auto& [name, host] : configuration.server_names)
            {
                (void)name;
                if (host && host->max_early_data)
                {
                    auto serial = std::make_shared<config>(*host);
                    serial->max_early_data = 0;
                    host = std::move(serial);
                }
            }
        }
    }

    void prepare_client(std::string&& peer_name, std::optional<std::string>&& sni)
    {
        if (sni)
        {
            configuration.server_name = std::move(sni);
        }
        disable_early_on_serial_transport();
        engine.emplace(session::client(std::move(configuration), std::move(peer_name)));
    }

    task<void> send_flights(channel<std::vector<std::byte>>& output)
    {
        while (auto flight = co_await output.receive())
        {
            co_await send(*flight);
        }
    }

    void spawn_flight_writer(task_group& group, channel<std::vector<std::byte>>& output)
    {
        (void)group.spawn(send_flights(output));
    }

    void spawn_alert_writer(task_group& group, std::vector<std::byte>& alert)
    {
        (void)group.spawn(send(alert));
    }

    task<void> exchange_flights(std::vector<std::byte>&& first)
    {
        channel<std::vector<std::byte>> output(context(), 1);
        (void)output.try_send(std::move(first));
        std::exception_ptr read_error;
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                spawn_flight_writer(group, output);
                try
                {
                    while (!protocol().connected())
                    {
                        (void)co_await receive(nullptr, &output, nullptr, true);
                    }
                }
                catch (...)
                {
                    read_error = std::current_exception();
                    if (!fatal_output)
                    {
                        group.cancel();
                    }
                }
                // A fatal alert queued behind a handshake flight must be written before teardown.
                output.close();
            }
        );
        if (read_error)
        {
            std::rethrow_exception(read_error);
        }
    }

    // The first flight is produced before reading ServerHello, which advances the encryption epoch.
    task<void> start_early_exchange(std::vector<std::byte>& first, std::span<const std::byte> data)
    {
        wire::append(first, protocol().write_early(data));
        return exchange_flights(std::move(first));
    }

    task<bool> complete_handshake(std::span<const std::byte> early_data)
    {
        auto& session = protocol();
        if (mode == role::client)
        {
            auto hello = session.start();
            if (!early_data.empty() && early_data.size() <= session.early_write_capacity())
            {
                co_await start_early_exchange(hello, early_data);
                handshake_complete = true;
                co_return session.early_data_accepted();
            }
            co_await send(hello);
        }
        while (!session.connected())
        {
            std::vector<std::byte> first;
            (void)co_await receive(nullptr, nullptr, mode == role::server && duplex() ? &first : nullptr, true);
            if (!first.empty())
            {
                co_await exchange_flights(std::move(first));
            }
        }
        // A connected engine may still have a final flight to write to the transport.
        handshake_complete = true;
        co_return false;
    }

    // After the raw write side's FIN: discard input as tcp::stream::close_gracefully does, up to its default limit.
    task<void> drain_raw_input()
    {
        constexpr std::size_t discard_limit = std::size_t{64} * 1024;
        std::array<std::byte, 4096> discarded{};
        for (std::size_t total = 0; total < discard_limit;)
        {
            check();
            const auto count =
                co_await read_some(std::span(discarded).first(std::min(discarded.size(), discard_limit - total)));
            if (count == 0)
            {
                co_return;
            }
            total += count;
        }
    }

    task<void> drain_close_notify()
    {
        while (!protocol().peer_closed())
        {
            check();
            (void)co_await receive();
            co_await context().yield();
        }
    }
};

stream::stream(io_context& io, config configuration)
    : stream(tcp::stream(io), std::move(configuration), {}, role::client)
{
}

stream::stream(tcp::stream transport, config configuration, role mode)
    : stream(std::move(transport), std::move(configuration), {}, mode)
{
}

stream::stream(tcp::stream transport, config configuration, std::span<const std::byte> pre_read, role mode)
    : impl_(std::make_unique<implementation>(std::move(transport), std::move(configuration), pre_read, mode))
    , context_(&impl_->context())
{
}

stream::stream(
    std::unique_ptr<detail::transport> transport,
    config configuration,
    std::span<const std::byte> pre_read,
    role mode
)
    : impl_(std::make_unique<implementation>(std::move(transport), std::move(configuration), pre_read, mode))
    , context_(&impl_->context())
{
}

stream::~stream() = default;
stream::stream(stream&&) noexcept = default;
stream& stream::operator=(stream&&) noexcept = default;

stream::implementation& stream::state() const
{
    if (!impl_)
    {
        throw std::logic_error("moved-from TLS stream");
    }
    return *impl_;
}

io_context& stream::context() const noexcept
{
    return *context_;
}

bool stream::is_open() const noexcept
{
    return impl_ && impl_->is_open();
}

bool stream::supports_concurrent_io() const noexcept
{
    return impl_ && impl_->duplex();
}

void stream::close() noexcept
{
    if (impl_)
    {
        impl_->close();
    }
}

void stream::set_no_delay(bool enabled)
{
    auto& current = state();
    if (!current.socket)
    {
        throw std::logic_error("TCP_NODELAY requires a TCP-backed TLS stream");
    }
    current.socket->set_no_delay(enabled);
}

std::string stream::selected_protocol() const
{
    const auto& engine = state().engine;
    return engine ? std::string(engine->selected_protocol()) : std::string{};
}

std::string stream::server_name() const
{
    const auto& engine = state().engine;
    return engine ? std::string(engine->server_name()) : std::string{};
}

const crypto::certificate_chain& stream::peer_certificates() const noexcept
{
    static const crypto::certificate_chain empty;
    return impl_ && impl_->engine && impl_->engine->connected() ? impl_->engine->peer_certificates() : empty;
}

bool stream::peer_verified() const noexcept
{
    return impl_ && impl_->engine && impl_->engine->peer_verified();
}

bool stream::resumed() const noexcept
{
    return impl_ && impl_->engine && impl_->engine->resumed();
}

std::optional<negotiated_parameters> stream::negotiated() const noexcept
{
    return impl_ && impl_->handshake_complete && impl_->engine ? impl_->engine->negotiated() : std::nullopt;
}

bool stream::ech_accepted() const noexcept
{
    return impl_ && impl_->engine && impl_->engine->ech_accepted();
}

bool stream::early_data_accepted() const noexcept
{
    return impl_ && impl_->engine && impl_->engine->early_data_accepted();
}

bool stream::post_handshake_auth_available() const noexcept
{
    return impl_ && impl_->engine && impl_->mode == role::server && impl_->engine->post_handshake_auth_available();
}

task<bool> stream::request_client_certificate(client_authentication policy)
{
    // Application data the client sends before its answer, kept for later reads.
    constexpr std::size_t held_limit = std::size_t{1} << 20;
    auto& current = state();
    implementation::operation op(current, current.reading);
    current.check(true);
    current.require_tls_read();
    if (current.mode != role::server)
    {
        throw std::logic_error("only a TLS server requests client certificates");
    }
    const auto request = current.protocol().request_client_certificate(policy);
    // Plaintext a read_some left unread stays first; each record that arrives meanwhile is kept whole, so that
    // read_record() still returns record by record.
    std::vector<std::byte> unread(current.readable.begin(), current.readable.end());
    current.readable = {};
    std::size_t held = 0;
    for (const auto& record : current.held)
    {
        held += record.size();
    }
    try
    {
        co_await current.send(request);
        while (current.protocol().client_certificate_pending())
        {
            if (current.protocol().peer_closed())
            {
                wire::reject("TLS peer closed before answering a certificate request");
            }
            if (!co_await current.receive(nullptr, nullptr, nullptr, true))
            {
                continue;
            }
            if (current.readable.size() > held_limit - held)
            {
                wire::reject("TLS client sent too much data before its certificate");
            }
            held += current.readable.size();
            current.held.emplace_back(current.readable.begin(), current.readable.end());
            current.readable = {};
        }
    }
    catch (...)
    {
        close();
        throw;
    }
    recycle_record_buffer(current.pending);
    current.pending = std::move(unread);
    current.readable = current.pending;
    // A certificate the configured policy accepted; under insecure_skip_verify that is any certificate, while
    // peer_verified() stays false.
    co_return !current.protocol().peer_certificates().empty();
}

tcp::endpoint stream::remote_endpoint() const
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS remote endpoint requires a TCP transport");
    }
    return impl_->socket->remote_endpoint();
}

tcp::endpoint stream::local_endpoint() const
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS local endpoint requires a TCP transport");
    }
    return impl_->socket->local_endpoint();
}

std::shared_ptr<const proxy_protocol::header> stream::proxy_header() const noexcept
{
    return impl_ && impl_->socket ? impl_->socket->proxy_header() : nullptr;
}

void stream::require_tcp_handoff() const
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS handoff requires the original transport type");
    }
}

bool stream::handoff_requested() const noexcept
{
    return impl_ && impl_->handed_off;
}

detail::transport* stream::generic_transport() const noexcept
{
    return impl_ ? impl_->transport.get() : nullptr;
}

client_hello_handoff<tcp::stream> stream::release_tcp()
{
    if (!impl_ || !impl_->socket)
    {
        throw std::logic_error("TLS TCP release requires the original TCP transport");
    }
    if (impl_->engine || impl_->in_handshake || impl_->relayed)
    {
        throw std::logic_error("TLS TCP release requires an idle stream before handshake or after handoff");
    }
    auto prefix = std::move(impl_->prefix);
    client_hello_handoff<tcp::stream> result{std::move(*impl_->socket), std::move(prefix)};
    impl_.reset();
    return result;
}

client_hello_handoff<std::unique_ptr<detail::transport>> stream::release_generic()
{
    auto prefix = std::move(impl_->prefix);
    auto owner = std::move(impl_);
    return {std::move(owner->transport), std::move(prefix)};
}

void stream::require_transport(bool tcp) const
{
    if (tcp != state().socket.has_value())
    {
        throw std::logic_error("TLS detach requires the original transport type");
    }
}

task<std::vector<std::byte>> stream::detach_records()
{
    auto& current = state();
    implementation::operation op(current, current.in_handshake);
    current.check(true);
    if (!current.readable.empty() || !current.held.empty())
    {
        throw std::logic_error("TLS detach would discard decrypted application data");
    }
    // Send nothing: a peer that switched after our last record reads raw bytes from here on. A KeyUpdate
    // response is only owed before our next application record, and there is none after detach.
    auto remainder = current.protocol().detach();
    auto unread = std::move(remainder.unread);
    const auto rest = current.unread_prefix();
    unread.insert(unread.end(), rest.begin(), rest.end());
    current.clear_prefix();
    co_return unread;
}

task<std::vector<std::byte>> stream::leave_read()
{
    auto& current = state();
    implementation::operation op(current, current.reading);
    current.check(true);
    current.require_tls_read();
    if (!current.readable.empty() || !current.held.empty())
    {
        throw std::logic_error("leaving TLS reads would discard decrypted application data");
    }
    // At a record boundary only the session's partial record and the bytes after it are unprocessed.
    auto unread = current.protocol().leave_read();
    const auto rest = current.unread_prefix();
    unread.insert(unread.end(), rest.begin(), rest.end());
    current.clear_prefix();
    current.read_left = true;
    recycle_record_buffer(current.pending);
    current.input_buffer.reset();
    current.input_capacity = 0;
    co_return unread;
}

task<std::size_t> stream::read_raw(std::span<std::byte> buffer)
{
    auto& current = state();
    implementation::operation op(current, current.reading);
    current.check();
    if (!current.read_left)
    {
        throw std::logic_error("TLS read_raw() requires leave_read()");
    }
    if (buffer.empty())
    {
        co_return 0;
    }
    // As for TLS reads: a read cancelled while it waits for input on TCP, or on a transport whose cancelled reads
    // keep their input, leaves the stream usable; any other failure closes it.
    bool waiting_for_input = false;
    try
    {
        if (current.socket)
        {
            waiting_for_input = true;
            co_return co_await current.socket->read_interruptible(buffer);
        }
        co_return co_await current.transport->read_some(buffer, &waiting_for_input);
    }
    catch (const std::system_error& error)
    {
        if (!waiting_for_input || !is_open() || context().stopped() || error.code() != std::errc::operation_canceled)
        {
            close();
        }
        throw;
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::leave_write()
{
    auto& current = state();
    implementation::operation op(current, current.writing);
    current.check(true);
    current.require_tls_write();
    if (current.local_closed)
    {
        throw std::logic_error("TLS write direction already closed");
    }
    current.protocol().leave_write();
    current.write_left = true;
    co_return;
}

task<void> stream::write_raw(std::span<const std::byte> data)
{
    auto& current = state();
    implementation::operation op(current, current.writing);
    current.check();
    if (!current.write_left)
    {
        throw std::logic_error("TLS write_raw() requires leave_write()");
    }
    if (current.raw_closed && !data.empty())
    {
        throw std::system_error(std::make_error_code(std::errc::broken_pipe), "TLS raw write after shutdown_write");
    }
    co_await current.send(data);
}

tcp::stream stream::release_detached_tcp()
{
    auto owner = std::move(impl_);
    if (!owner->socket)
    {
        throw std::logic_error("TLS detach requires the original transport type");
    }
    return std::move(*owner->socket);
}

task<void> stream::connect(tcp::endpoint endpoint, std::string peer_name)
{
    return connect_impl(std::move(endpoint), std::move(peer_name), std::nullopt);
}

task<void> stream::connect_impl(
    tcp::endpoint endpoint,
    std::string peer_name,
    std::optional<std::string> server_name,
    tcp::connect_options transport
)
{
    auto& current = state();
    if (!current.socket || current.mode != role::client)
    {
        throw std::logic_error("TLS connect requires a TCP-backed client stream");
    }
    auto& socket = *current.socket;
    implementation::operation op(current, current.in_handshake);
    try
    {
        current.check_context();
        if (current.engine)
        {
            throw std::logic_error("TLS handshake already started");
        }
        current.prepare_client(std::move(peer_name), std::move(server_name));
        auto opening = socket.connect(std::move(endpoint), std::move(transport));
        co_await std::move(opening);
        (void)co_await current.complete_handshake({});
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::handshake(std::string peer_name)
{
    return handshake_impl(std::move(peer_name), std::nullopt, false);
}

task<void> stream::handshake_impl(std::string peer_name, std::optional<std::string> server_name, bool allow_handoff)
{
    auto& current = state();
    if (allow_handoff && current.mode != role::server)
    {
        throw std::logic_error("TLS handoff requires a server stream");
    }
    implementation::operation op(current, current.in_handshake);
    (void)co_await perform_handshake(std::move(peer_name), std::move(server_name), allow_handoff, {});
}

task<bool> stream::handshake_with_early_data(std::string peer_name, std::span<const std::byte> early_data)
{
    auto& current = state();
    if (current.mode != role::client)
    {
        throw std::logic_error("TLS early handshake requires a client stream");
    }
    implementation::operation op(current, current.in_handshake);
    co_return co_await perform_handshake(std::move(peer_name), std::nullopt, false, early_data);
}

task<bool> stream::perform_handshake(
    std::string peer_name,
    std::optional<std::string> sni,
    bool allow_handoff,
    std::span<const std::byte> early_data
)
{
    auto& current = state();
    try
    {
        current.check();
        if (current.engine || current.handed_off)
        {
            throw std::logic_error("TLS handshake already started");
        }
        if (current.mode == role::client)
        {
            current.prepare_client(std::move(peer_name), std::move(sni));
        }
        else
        {
            if (!peer_name.empty() || sni)
            {
                throw std::invalid_argument("TLS server handshake does not take a peer or SNI name");
            }
            if (current.socket && pace::detail::proxy_policy::pending(*current.socket))
            {
                co_await current.socket->prepare_proxy_header();
            }
            if (current.configuration.on_client_hello)
            {
                wire::alert_description alert = wire::alert_description::decode_error;
                bool rejected = false;
                try
                {
                    auto captured = co_await detail::inspect_client_hello_owned(current, std::move(current.prefix));
                    alert = wire::alert_description::internal_error;
                    auto decision = current.configuration.on_client_hello(captured.hello());
                    current.prefix = std::move(captured.records);
                    switch (decision.kind_)
                    {
                        case client_hello_action::kind::proceed:
                            break;
                        case client_hello_action::kind::select:
                            current.configuration = *decision.configuration_;
                            current.configuration.server_names.clear();
                            current.configuration.missing_sni = current.configuration.unknown_sni =
                                sni_policy::use_default;
                            break;
                        case client_hello_action::kind::reject:
                            rejected = true;
                            alert = wire::alert_description::handshake_failure;
                            break;
                        case client_hello_action::kind::handoff:
                            current.handed_off = allow_handoff;
                            rejected = !allow_handoff;
                            alert = wire::alert_description::handshake_failure;
                            break;
                    }
                }
                catch (const std::system_error& error)
                {
                    if (error.code() != std::errc::protocol_error)
                    {
                        throw;
                    }
                    rejected = true;
                }
                catch (...)
                {
                    rejected = true;
                }
                if (current.handed_off)
                {
                    co_return false;
                }
                if (rejected)
                {
                    auto record = crypto::detail::buffer_of(21, 3, 3, 0, 2, 2, alert);
                    co_await current.send(record);
                    throw alert_error(wire::protocol_error("TLS ClientHello rejected", alert), alert, false);
                }
            }
            current.disable_early_on_serial_transport();
            current.engine.emplace(session::server(std::move(current.configuration)));
        }
        co_return co_await current.complete_handshake(early_data);
    }
    catch (...)
    {
        close();
        throw;
    }
}

std::vector<std::byte> stream::take_early_data()
{
    auto& current = state();
    if (!current.protocol().connected())
    {
        throw std::logic_error("TLS handshake has not completed");
    }
    return std::exchange(current.early, {});
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    return read_impl(buffer, false);
}

task<std::size_t> stream::read_impl(std::span<std::byte> buffer, bool relayed)
{
    const auto plain = co_await read_view(buffer.size(), relayed);
    if (!plain.empty())
    {
        std::memcpy(buffer.data(), plain.data(), plain.size());
    }
    auto& current = state();
    if (current.readable.empty())
    {
        recycle_record_buffer(current.pending);
        // read_view() may lend the decrypted record to a protocol. Only the copying API can
        // release its last bytes before the next read, and only after consuming the entire record.
        if (current.release_after_copy && !plain.empty())
        {
            current.readable = {};
            current.recycle_input();
        }
    }
    co_return plain.size();
}

task<std::span<const std::byte>> stream::read_view(std::size_t limit, bool relayed)
{
    auto& current = state();
    implementation::operation op(current, current.reading, relayed);
    current.check(true);
    current.require_tls_read();
    if (!limit)
    {
        co_return std::span<const std::byte>{};
    }
    bool waiting_for_input = false;
    try
    {
        while (current.readable.empty() && !current.take_held() && !current.protocol().peer_closed())
        {
            (void)co_await current.receive(&waiting_for_input, nullptr, nullptr, false, limit);
        }
        const auto plain = current.readable.first(std::min(limit, current.readable.size()));
        current.readable = current.readable.subspan(plain.size());
        co_return plain;
    }
    catch (const std::system_error& error)
    {
        // Cancelling a read parked on transport input leaves the write direction usable.
        if (!waiting_for_input || !is_open() || context().stopped() || error.code() != std::errc::operation_canceled)
        {
            close();
        }
        throw;
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<std::optional<std::vector<std::byte>>> stream::read_record()
{
    auto& current = state();
    implementation::operation op(current, current.reading);
    current.check(true);
    current.require_tls_read();
    if (!current.readable.empty())
    {
        throw std::logic_error("TLS record read with unread read_some plaintext");
    }
    if (!current.held.empty())
    {
        auto record = std::move(current.held.front());
        current.held.pop_front();
        co_return record;
    }
    bool waiting_for_input = false;
    try
    {
        while (!current.protocol().peer_closed())
        {
            if (co_await current.receive(&waiting_for_input, nullptr, nullptr, true))
            {
                current.readable = {};
                co_return std::exchange(current.pending, {});
            }
        }
        co_return std::nullopt;
    }
    catch (const std::system_error& error)
    {
        // As in read_some, a read cancelled while parked on transport input leaves the stream usable.
        if (!waiting_for_input || !is_open() || context().stopped() || error.code() != std::errc::operation_canceled)
        {
            close();
        }
        throw;
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::write_all(std::span<const std::byte> data)
{
    return write_impl(data, false);
}

task<void> stream::write_impl(std::span<const std::byte> data, bool relayed, std::span<const std::string_view> parts)
{
    auto& current = state();
    implementation::operation op(current, current.writing, relayed);
    current.check(true);
    current.require_tls_write();
    if (current.key_limit)
    {
        throw record_key_exhausted();
    }
    std::size_t remaining = data.size();
    for (const auto part : parts)
    {
        remaining += part.size();
    }
    if (current.local_closed && remaining != 0)
    {
        wire::reject("TLS write after close_notify");
    }
    std::exception_ptr key_error;
    try
    {
        const auto ordinary = current.protocol().stream_write_limit(current.socket.has_value());
        const auto limit = relayed && !parts.empty() ? gathered_limit(ordinary) : ordinary;
        while (remaining != 0)
        {
            if (current.fatal_output)
            {
                wire::reject("TLS session failed during write");
            }
            const auto count = std::min(remaining, limit);
            // Keep the normal spare for contiguous writes. Gathered TLS 1.3
            // records may fill the entire destination directly from the slices.
            if (ordinary > 16384 && count >= 8192 && data.size() < count)
            {
                write_buffer<record_output> sealed;
                current.protocol().write_into(data, parts, count, sealed.bytes);
                co_await current.send(sealed.bytes);
            }
            else
            {
                write_buffer<std::vector<std::byte>> sealed;
                current.protocol().write_into(data, parts, count, sealed.bytes);
                co_await current.send(sealed.bytes);
            }
            remaining -= count;
        }
    }
    catch (const record_key_exhausted&)
    {
        current.key_limit = current.local_closed = true;
        key_error = std::current_exception();
    }
    catch (...)
    {
        if (!current.fatal_output)
        {
            close();
        }
        throw;
    }
    if (key_error)
    {
        const auto alert = current.protocol().take_pending_alert();
        co_await current.send(alert);
        std::rethrow_exception(key_error);
    }
}

task<void> stream::shutdown_write()
{
    return shutdown_write_impl(false);
}

task<void> stream::shutdown_write_impl(bool relayed)
{
    auto& current = state();
    implementation::operation op(current, current.writing, relayed);
    current.check(true);
    try
    {
        if (current.write_left)
        {
            // No close_notify after leaving TLS: the peer reads raw bytes, so end them with the transport's FIN.
            if (!std::exchange(current.raw_closed, true))
            {
                co_await current.send({}, true);
            }
            co_return;
        }
        current.local_closed = true;
        const auto alert = current.protocol().close_notify();
        co_await current.send(alert);
    }
    catch (...)
    {
        close();
        throw;
    }
}

task<void> stream::close_gracefully(std::chrono::milliseconds linger)
{
    if (linger.count() < 0)
    {
        throw std::invalid_argument("negative TLS close linger");
    }
    auto& current = state();
    implementation::operation op(current, current.in_handshake);
    bool timed_out = false;
    io_context::timer_handle timer;
    try
    {
        current.check(true);
        if (current.transport && linger == std::chrono::milliseconds::zero())
        {
            close();
            co_return;
        }
        const auto expires = std::chrono::steady_clock::now() + linger;
        timer = context().call_at(
            expires,
            [&]
            {
                timed_out = true;
                close();
            }
        );
        // After leaving TLS in either direction, no close_notify exchange: the write side sends one only while it
        // still encrypts, and nothing waits for the peer's, since one of the two directions carries raw bytes.
        const bool left = current.read_left || current.write_left;
        auto alert = current.protocol().close_notify();
        current.local_closed = true;
        if (left)
        {
            co_await current.send(alert);
            const auto remaining = std::max(
                std::chrono::ceil<std::chrono::milliseconds>(expires - std::chrono::steady_clock::now()),
                std::chrono::milliseconds::zero()
            );
            if (current.raw_closed)
            {
                // shutdown_write() already sent the FIN, and a second shutdown can fail (ENOTCONN on macOS). Discard
                // the peer's input until EOF, the linger or the limit, so that closing with unread input does not
                // reset the connection and drop the bytes still queued for the peer.
                if (linger > std::chrono::milliseconds::zero())
                {
                    co_await current.drain_raw_input();
                }
            }
            else if (current.socket)
            {
                // As a TCP stream closes gracefully: FIN, then discard the peer's input until EOF or the linger.
                co_await current.socket->close_gracefully(remaining);
            }
            else
            {
                co_await current.transport->shutdown(remaining);
            }
        }
        else if (linger > std::chrono::milliseconds::zero() && current.duplex() && !alert.empty())
        {
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    current.spawn_alert_writer(group, alert);
                    co_await current.drain_close_notify();
                }
            );
        }
        else
        {
            co_await current.send(alert);
            if (linger > std::chrono::milliseconds::zero())
            {
                co_await current.drain_close_notify();
            }
        }
        if (current.transport && !timed_out && !left)
        {
            const auto remaining = std::max(
                std::chrono::ceil<std::chrono::milliseconds>(expires - std::chrono::steady_clock::now()),
                std::chrono::milliseconds::zero()
            );
            co_await current.transport->shutdown(remaining);
        }
    }
    catch (...)
    {
        close();
        if (!timed_out || context().stopped())
        {
            throw;
        }
    }
    close();
}

stream::relay_view::relay_view(stream& owner)
    : owner_(owner)
{
    auto& current = owner_.state();
    if (current.relayed || current.in_handshake || current.reading || current.writing)
    {
        throw std::logic_error("TLS operation is already pending");
    }
    if (!current.duplex())
    {
        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
    }
    current.relayed = true;
}

stream::relay_view::~relay_view()
{
    owner_.impl_->relayed = false;
}

task<std::size_t> stream::relay_view::read_some(std::span<std::byte> bytes)
{
    return owner_.read_impl(bytes, true);
}

task<std::span<const std::byte>> stream::relay_view::read_view(std::size_t limit)
{
    return owner_.read_view(limit, true);
}

task<void> stream::relay_view::write_all(std::span<const std::byte> bytes)
{
    return owner_.write_impl(bytes, true);
}

std::size_t stream::relay_view::inline_write_limit() const
{
    auto& current = owner_.state();
    return gathered_limit(current.protocol().stream_write_limit(current.socket.has_value()));
}

task<void> stream::relay_view::write_parts(std::span<const std::string_view> parts)
{
    return owner_.write_impl({}, true, parts);
}

task<void> stream::relay_view::shutdown_write()
{
    return owner_.shutdown_write_impl(true);
}

io_context& stream::relay_view::context() const noexcept
{
    return owner_.context();
}

void stream::relay_view::close() noexcept
{
    owner_.close();
}

task<std::span<const std::byte>> detail::driver::read_view(stream& transport, std::size_t limit)
{
    return transport.read_view(limit, false);
}

task<void> detail::driver::write_parts(stream& transport, std::string_view head, std::string_view body)
{
    const std::array parts{body};
    co_await transport.write_impl(std::as_bytes(std::span(head)), false, parts);
}

std::size_t detail::driver::record_buffer_bytes(const stream& transport)
{
    const auto& state = transport.state();
    return (state.input_buffer ? state.input_capacity : 0) + state.pending.capacity() + state.prefix.capacity();
}

tcp::stream* detail::driver::tcp_transport(stream& stream) noexcept
{
    return stream.impl_ && stream.impl_->socket ? &*stream.impl_->socket : nullptr;
}

void detail::driver::set_client_alpn(stream& stream, std::initializer_list<std::string_view> protocols)
{
    auto& current = stream.state();
    if (current.in_handshake || current.engine || current.mode != role::client)
    {
        throw std::logic_error("ALPN requires a TLS client before its handshake");
    }
    current.configuration.alpn.assign(protocols.begin(), protocols.end());
}

task<stream> connect(tcp::endpoint peer, std::string expected_name, client_options options)
{
    auto handshake = [&]() -> task<stream>
    {
        std::optional<tls::config> owned;
        const auto* config = options.tls ? options.tls : &owned.emplace();
        for (unsigned attempt = 0;; ++attempt)
        {
            stream connection(this_context(), *config);
            try
            {
                co_await connection.connect_impl(peer, expected_name, std::nullopt, options.transport);
                co_return std::move(connection);
            }
            catch (const ech_retry_error& retry)
            {
                if (attempt || retry.retry_configs().empty())
                {
                    throw;
                }
                auto next = *config;
                next.ech_configs = retry.retry_configs();
                next.resume.reset();
                next.max_early_data = 0;
                owned = std::move(next);
                config = &*owned;
            }
        }
    };
    auto start = [&] { return net::client_operation(options, handshake()); };
    co_return co_await start();
}

namespace
{
task<std::vector<std::byte>> exchange_owned(
    tcp::endpoint peer,
    std::string expected_name,
    std::vector<std::byte> request,
    std::size_t reply_size,
    client_options options
)
{
    auto start = [&]
    {
        auto connection = connect(
            std::move(peer),
            std::move(expected_name),
            {.tls = options.tls, .transport = std::move(options.transport)}
        );
        auto work = net::exchange_bytes(
            std::move(connection),
            std::move(request),
            reply_size,
            options.max_reply_size.value_or(std::size_t{1024} * 1024)
        );
        return net::client_operation(options, std::move(work));
    };
    co_return co_await start();
}
} // namespace

task<std::vector<std::byte>> async_exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::span<const std::byte> request,
    std::size_t reply_size,
    client_options options
)
{
    return exchange_owned(
        std::move(peer),
        std::move(expected_name),
        {request.begin(), request.end()},
        reply_size,
        std::move(options)
    );
}

std::vector<std::byte> exchange(
    tcp::endpoint peer,
    std::string expected_name,
    std::span<const std::byte> request,
    std::size_t reply_size,
    blocking_options wait,
    client_options options
)
{
    net::require_fresh_context(options);
    return blocking_call(
        [&]
        { return async_exchange(std::move(peer), std::move(expected_name), request, reply_size, std::move(options)); },
        std::move(wait)
    );
}

task<stream> connect(io_context& io, config configuration, tcp::endpoint endpoint, std::string peer_name)
{
    for (unsigned attempt = 0;; ++attempt)
    {
        stream result(io, configuration);
        auto start = [&] { return result.connect(endpoint, peer_name); };
        try
        {
            co_await start();
            co_return result;
        }
        catch (const ech_retry_error& retry)
        {
            if (attempt || retry.retry_configs().empty())
            {
                throw;
            }
            configuration.ech_configs = retry.retry_configs();
            configuration.resume.reset();
            configuration.max_early_data = 0;
        }
    }
}

} // namespace pace::tls
