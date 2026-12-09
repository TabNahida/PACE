#include <pace/net/relay.hpp>
#include <pace/proxy/stream.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#include "tls/protocol_driver.hpp"
#endif
#include <cstring>
#include <variant>

namespace pace::proxy
{
struct stream::implementation
{
    using transport = std::variant<
        tcp::stream,
        stream,
        http::tunnel,
        any_stream
#ifdef PACE_HAS_TLS
        ,
        tls::stream
#endif
        >;
    transport socket;
    tcp::endpoint local, peer;
    std::function<std::string(std::string_view)> wrap;
    std::function<std::string(std::string_view, bool datagram)> unwrap;
    std::function<std::size_t(std::size_t)> capacity;
    std::string pending;
    std::size_t offset{};
    bool duplex;
#ifdef PACE_HAS_TLS
    struct tls_view
    {
        decltype(relay_access::endpoint(std::declval<tls::stream&>())) stream;

        explicit tls_view(tls::stream& value)
            : stream(relay_access::endpoint(value))
        {
        }
    };

    std::unique_ptr<tls_view> secure_view;
#endif

    template <class T>
    implementation(T value, tcp::endpoint local, tcp::endpoint peer, bool duplex)
        : socket(std::in_place_type<T>, std::move(value))
        , local(std::move(local))
        , peer(std::move(peer))
        , duplex(duplex)
    {
    }

    task<std::size_t> read(std::span<std::byte> bytes, bool interruptible)
    {
#ifdef PACE_HAS_TLS
        if (secure_view)
        {
            return secure_view->stream.read_some(bytes);
        }
#endif
        return std::visit(
            [&](auto& inner)
            {
                using inner_type = std::remove_cvref_t<decltype(inner)>;
                if constexpr (std::same_as<inner_type, any_stream>)
                {
                    if (interruptible)
                    {
                        using access = pace::detail::interruptible_access;
                        return access::reads_interruptibly(inner) ? access::read(inner, bytes)
                                                                  : read_closing(inner, bytes);
                    }
                }
                else if constexpr (requires { inner.read_interruptible(bytes); })
                {
                    if (interruptible)
                    {
                        return inner.read_interruptible(bytes);
                    }
                }
                else if constexpr (std::same_as<inner_type, http::tunnel>)
                {
                    if (interruptible)
                    {
                        return read_closing(inner, bytes);
                    }
                }
                return inner.read_some(bytes);
            },
            socket
        );
    }

    // For a transport whose cancelled read may already have consumed input (a type-erased HTTP tunnel, or an
    // any_stream over a stream without interruptible reads): closes it when the read ends with an error.
    template <class Transport>
    static task<std::size_t> read_closing(Transport& transport, std::span<std::byte> bytes)
    {
        try
        {
            co_return co_await transport.read_some(bytes);
        }
        catch (...)
        {
            transport.close();
            throw;
        }
    }

    task<void> read_exact(std::span<std::byte> bytes, bool interruptible)
    {
        while (!bytes.empty())
        {
            const auto count = co_await read(bytes, interruptible);
            if (!count)
            {
                throw std::system_error(std::make_error_code(std::errc::connection_reset));
            }
            bytes = bytes.subspan(count);
        }
    }

    task<void> write_raw(std::span<const std::byte> bytes)
    {
#ifdef PACE_HAS_TLS
        if (secure_view)
        {
            return secure_view->stream.write_all(bytes);
        }
#endif
        return std::visit([&](auto& inner) { return inner.write_all(bytes); }, socket);
    }
};

stream::stream(tcp::stream socket, std::span<const std::byte> pre_read)
    : io_(&socket.context())
{
    auto local = socket.local_endpoint();
    auto peer = socket.remote_endpoint();
    impl_ = std::make_unique<implementation>(std::move(socket), std::move(local), std::move(peer), true);
    impl_->pending = as_string_view(pre_read);
}

stream::stream(adopt_tag, any_stream transport, std::span<const std::byte> pre_read)
    : io_(&transport.context())
{
    tcp::endpoint local{.address = {}};
    tcp::endpoint peer{.address = {}};
    if (const auto* socket = transport.target<tcp::stream>())
    {
        local = socket->local_endpoint();
        peer = socket->remote_endpoint();
    }
    const bool duplex = transport.supports_concurrent_io();
    impl_ = std::make_unique<implementation>(std::move(transport), std::move(local), std::move(peer), duplex);
    impl_->pending = as_string_view(pre_read);
}

stream::stream(http::tunnel transport, tcp::endpoint local, tcp::endpoint peer)
    : impl_(std::make_unique<implementation>(std::move(transport), std::move(local), std::move(peer), true))
    , io_(&std::get<http::tunnel>(impl_->socket).context())
{
}

stream::~stream() = default;
stream::stream(stream&&) noexcept = default;
stream& stream::operator=(stream&&) noexcept = default;

io_context& stream::context() const noexcept
{
    return *io_;
}

std::string stream::selected_protocol() const
{
#ifdef PACE_HAS_TLS
    if (const auto* tls = std::get_if<tls::stream>(&impl_->socket))
    {
        return tls->selected_protocol();
    }
#endif
    if (const auto* transport = std::get_if<any_stream>(&impl_->socket))
    {
        return transport->selected_protocol();
    }
    return {};
}

tcp::endpoint stream::remote_endpoint() const
{
    return impl_->peer;
}

tcp::endpoint stream::local_endpoint() const
{
    return impl_->local;
}

bool stream::is_open() const noexcept
{
    return impl_ && std::visit([](const auto& inner) { return inner.is_open(); }, impl_->socket);
}

bool stream::supports_concurrent_io() const noexcept
{
    return impl_ && impl_->duplex;
}

void stream::replay(std::string_view bytes)
{
    std::string pending(bytes);
    pending.append(impl_->pending, impl_->offset, std::string::npos);
    impl_->pending = std::move(pending);
    impl_->offset = 0;
}

task<void> stream::close_gracefully(std::chrono::milliseconds linger)
{
    if (linger.count() < 0)
    {
        throw std::invalid_argument("negative proxy stream close linger");
    }
#ifdef PACE_HAS_TLS
    impl_->secure_view.reset();
#endif
    if (auto* inner = std::get_if<http::tunnel>(&impl_->socket))
    {
        try
        {
            co_await with_deadline(
                deadline::after(linger),
                [&]() -> task<void>
                {
                    co_await inner->shutdown_write();
                    std::array<std::byte, 4096> bytes{};
                    while (co_await inner->read_some(bytes))
                    {
                        co_await this_context().yield();
                    }
                }
            );
        }
        catch (const std::system_error& error)
        {
            inner->close();
            if (error.code() != std::errc::timed_out)
            {
                throw;
            }
        }
        inner->close();
        co_return;
    }
    co_await std::visit(
        [&](auto& inner) -> task<void>
        {
            if constexpr (!std::same_as<std::remove_cvref_t<decltype(inner)>, http::tunnel>)
            {
                co_await inner.close_gracefully(linger);
            }
            // Keep the already-handled tunnel specialization a coroutine on MSVC.
            co_return;
        },
        impl_->socket
    );
}

void stream::close() noexcept
{
    if (impl_)
    {
#ifdef PACE_HAS_TLS
        if (impl_->secure_view)
        {
            impl_->secure_view->stream.close();
            return;
        }
#endif
        std::visit([](auto& inner) { inner.close(); }, impl_->socket);
    }
}

task<void> stream::shutdown_write()
{
#ifdef PACE_HAS_TLS
    if (impl_->secure_view)
    {
        return impl_->secure_view->stream.shutdown_write();
    }
#endif
    return std::visit([](auto& inner) { return inner.shutdown_write(); }, impl_->socket);
}

std::vector<std::byte> stream::protect_packet(std::span<const std::byte> plain)
{
    if (!impl_->wrap)
    {
        return {plain.begin(), plain.end()};
    }
    const auto wire = impl_->wrap(as_string_view(plain));
    const auto bytes = as_bytes(wire);
    return {bytes.begin(), bytes.end()};
}

std::vector<std::byte> stream::unprotect_packet(std::span<const std::byte> wire)
{
    if (!impl_->unwrap)
    {
        return {wire.begin(), wire.end()};
    }
    const auto plain = impl_->unwrap(as_string_view(wire), true);
    const auto bytes = as_bytes(plain);
    return {bytes.begin(), bytes.end()};
}

std::size_t stream::packet_capacity(std::size_t mtu) const
{
    if (mtu > 65535)
    {
        throw std::invalid_argument("invalid SOCKS5 packet MTU");
    }
    return impl_->capacity ? impl_->capacity(mtu) : mtu;
}

void stream::protect(
    std::function<std::string(std::string_view)> wrap,
    std::function<std::string(std::string_view, bool datagram)> unwrap,
    std::function<std::size_t(std::size_t)> capacity
)
{
    auto local = impl_->local;
    auto peer = impl_->peer;
    const auto duplex = impl_->duplex;
    auto layer = std::make_unique<implementation>(std::move(*this), std::move(local), std::move(peer), duplex);
    layer->capacity = std::move(capacity);
    layer->wrap = std::move(wrap);
    layer->unwrap = std::move(unwrap);
    impl_ = std::move(layer);
}

tcp::stream* stream::relay_socket(bool reading) noexcept
{
    if (!impl_ || impl_->wrap || impl_->unwrap || impl_->offset != impl_->pending.size())
    {
        return nullptr;
    }
    if (auto* socket = std::get_if<tcp::stream>(&impl_->socket))
    {
        return socket->is_open() ? socket : nullptr;
    }
    if (auto* inner = std::get_if<stream>(&impl_->socket))
    {
        return inner->relay_socket(reading);
    }
    if (auto* transport = std::get_if<any_stream>(&impl_->socket))
    {
        return relay_access::forwarded_socket(*transport, reading);
    }
    return nullptr;
}

task<std::size_t> stream::read_some(std::span<std::byte> bytes)
{
    return read_impl(bytes, false);
}

task<std::size_t> stream::read_interruptible(std::span<std::byte> bytes)
{
    return read_impl(bytes, true);
}

task<std::size_t> stream::read_impl(std::span<std::byte> bytes, bool interruptible)
{
    auto& state = *impl_;
    if ((!state.unwrap && state.offset == state.pending.size()) || bytes.empty())
    {
        co_return co_await state.read(bytes, interruptible);
    }
    while (state.offset == state.pending.size())
    {
        std::string record(4, '\0');
        const auto received = co_await state.read(as_writable_bytes(record), interruptible);
        if (!received)
        {
            co_return 0;
        }
        try
        {
            co_await state.read_exact(as_writable_bytes(record).subspan(received), interruptible);
            if (record[1] != 3)
            {
                throw std::system_error(std::make_error_code(std::errc::protocol_error));
            }
            record.resize(socks5::wire::frame_size(socks5::wire::phase::gss, as_bytes(record)));
            co_await state.read_exact(as_writable_bytes(record).subspan(4), interruptible);
            state.pending = state.unwrap(record, false);
            state.offset = 0;
        }
        catch (...)
        {
            close();
            throw;
        }
    }
    auto count = std::min(bytes.size(), state.pending.size() - state.offset);
    std::memcpy(bytes.data(), state.pending.data() + state.offset, count);
    state.offset += count;
    co_return count;
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    if (!impl_->wrap)
    {
        co_await impl_->write_raw(bytes);
        co_return;
    }
    while (!bytes.empty())
    {
        auto part = bytes.first(std::min<std::size_t>(bytes.size(), 16384));
        auto wire = impl_->wrap({reinterpret_cast<const char*>(part.data()), part.size()});
        co_await impl_->write_raw(as_bytes(wire));
        bytes = bytes.subspan(part.size());
    }
}

task<void> stream::start_tls(std::string peer, const tls::config* trust)
{
    return start_proxy_tls(std::move(peer), trust, false);
}

task<void> stream::start_proxy_tls(std::string peer, const tls::config* trust, bool negotiate_http2, bool http1_only)
{
#ifdef PACE_HAS_TLS
    auto local = impl_->local;
    auto remote = impl_->peer;
    std::optional<tls::config> system;
    if (!trust)
    {
        trust = &system.emplace();
    }
    tls::stream secure(std::move(*this), *trust, {}, tls::role::client);
    if (negotiate_http2)
    {
        tls::detail::driver::set_client_alpn(secure, {"h2", "http/1.1"});
    }
    else if (http1_only)
    {
        tls::detail::driver::set_client_alpn(secure, {"http/1.1"});
    }
    co_await secure.handshake(std::move(peer));
    const bool duplex = secure.supports_concurrent_io();
    impl_ = std::make_unique<implementation>(std::move(secure), std::move(local), std::move(remote), duplex);
    impl_->secure_view = std::make_unique<implementation::tls_view>(std::get<tls::stream>(impl_->socket));
#else
    (void)peer;
    (void)trust;
    (void)negotiate_http2;
    (void)http1_only;
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "HTTPS proxy requires TLS");
    co_return;
#endif
}

task<std::vector<std::byte>> detail::read_frame(stream& transport, socks5::wire::phase kind, std::size_t maximum)
{
    std::vector<std::byte> wire;
    for (;;)
    {
        auto size = frame_size(kind, wire);
        if (size > maximum)
        {
            throw std::system_error(std::make_error_code(std::errc::message_size));
        }
        if (wire.size() == size)
        {
            co_return wire;
        }
        auto offset = wire.size();
        wire.resize(size);
        co_await pace::read_exact(transport, std::span<std::byte>(wire).subspan(offset));
    }
}
} // namespace pace::proxy
