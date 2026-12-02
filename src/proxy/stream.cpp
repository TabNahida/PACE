#include <pace/proxy/stream.hpp>
#ifdef PACE_HAS_TLS
#include <pace/tls/stream.hpp>
#endif
#include <cstring>
#include <variant>

namespace pace::proxy
{
struct stream::implementation
{
    using transport = std::variant<
        tcp::stream,
        stream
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

    template <class T>
    implementation(T value, tcp::endpoint local, tcp::endpoint peer, bool duplex)
        : socket(std::move(value))
        , local(std::move(local))
        , peer(std::move(peer))
        , duplex(duplex)
    {
    }

    task<void> read_raw(std::span<std::byte> bytes)
    {
        return std::visit([&](auto& inner) { return pace::read_exact(inner, bytes); }, socket);
    }

    task<void> write_raw(std::span<const std::byte> bytes)
    {
        return std::visit([&](auto& inner) { return inner.write_all(bytes); }, socket);
    }
};

stream::stream(tcp::stream socket, std::string pre_read)
    : io_(&socket.context())
{
    auto local = socket.local_endpoint();
    auto peer = socket.remote_endpoint();
    impl_ = std::make_unique<implementation>(std::move(socket), std::move(local), std::move(peer), true);
    impl_->pending = std::move(pre_read);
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
    return {};
}

tcp::endpoint stream::peer_endpoint() const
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

task<void> stream::close_gracefully(std::chrono::milliseconds timeout)
{
    return std::visit([&](auto& inner) { return inner.close_gracefully(timeout); }, impl_->socket);
}

void stream::close() noexcept
{
    if (impl_)
    {
        std::visit([](auto& inner) { inner.close(); }, impl_->socket);
    }
}

task<void> stream::shutdown_write()
{
    return std::visit([](auto& inner) { return inner.shutdown_write(); }, impl_->socket);
}

std::string stream::protect_packet(std::string_view plain)
{
    return impl_->wrap ? impl_->wrap(plain) : std::string(plain);
}

std::string stream::unprotect_packet(std::string_view wire)
{
    return impl_->unwrap ? impl_->unwrap(wire, true) : std::string(wire);
}

std::size_t stream::packet_capacity(std::size_t mtu) const
{
    if (mtu > 65535)
    {
        throw std::length_error("invalid SOCKS5 packet MTU");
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

task<std::size_t> stream::read_some(std::span<std::byte> bytes)
{
    auto& state = *impl_;
    if ((!state.unwrap && state.offset == state.pending.size()) || bytes.empty())
    {
        co_return co_await std::visit([&](auto& inner) { return inner.read_some(bytes); }, state.socket);
    }
    while (state.offset == state.pending.size())
    {
        std::string record(4, '\0');
        const auto received =
            co_await std::visit([&](auto& inner) { return inner.read_some(as_writable_bytes(record)); }, state.socket);
        if (!received)
        {
            co_return 0;
        }
        co_await state.read_raw(as_writable_bytes(record).subspan(received));
        if (record[1] != 3)
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error));
        }
        record.resize(frame_size(phase::gss, record));
        co_await state.read_raw(as_writable_bytes(record).subspan(4));
        state.pending = state.unwrap(record, false);
        state.offset = 0;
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

task<void> stream::start_tls(std::string peer, const tls::context* trust)
{
#ifdef PACE_HAS_TLS
    auto local = impl_->local;
    auto remote = impl_->peer;
    std::optional<tls::context> system;
    if (!trust)
    {
        trust = &system.emplace();
    }
    tls::stream secure(std::move(*this), *trust);
    co_await secure.handshake(std::move(peer));
    impl_ = std::make_unique<implementation>(std::move(secure), std::move(local), std::move(remote), false);
#else
    (void)peer;
    (void)trust;
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "HTTPS proxy requires TLS");
    co_return;
#endif
}

task<std::string> read_frame(stream& transport, phase kind, std::size_t maximum)
{
    std::string wire;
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
        co_await pace::read_exact(transport, as_writable_bytes(wire).subspan(offset));
    }
}
} // namespace pace::proxy
