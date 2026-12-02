#include "quic/backends.hpp"

#include <variant>

// OpenSSL owns both TLS and packet protection in its QUIC objects. When both
// engines are built, retain those objects for legacy contexts and use ngtcp2's
// CRYPTO interface for tls::config. Public streams keep their transport alive.
namespace pace::quic
{
namespace
{
template <class OpenSSL, class Native>
struct handle
{
    template <class T, class... Args>
    explicit handle(std::in_place_type_t<T> tag, Args&&... args)
        : value(tag, std::forward<Args>(args)...)
    {
    }

    template <class F>
    decltype(auto) visit(F&& f)
    {
        return std::visit(std::forward<F>(f), value);
    }

    std::variant<OpenSSL, Native> value;
};
} // namespace

struct configuration : handle<quic_ossl::context, quic_ng::context>
{
    using handle::handle;
};

struct engine : handle<quic_ossl::listener, quic_ng::listener>
{
    using handle::handle;
};

struct connection_state : handle<quic_ossl::connection, quic_ng::connection>
{
    using handle::handle;
};

struct stream_state : handle<quic_ossl::stream, quic_ng::stream>
{
    using handle::handle;
};

namespace
{
template <class Box, class T>
auto boxed(T&& object)
{
    return std::make_shared<Box>(std::in_place_type<std::decay_t<T>>, std::forward<T>(object));
}

template <class Box, class T>
task<std::shared_ptr<Box>> boxed_task(task<T> value)
{
    co_return boxed<Box>(co_await std::move(value));
}

template <class T>
auto optional_stream(std::optional<T> stream)
{
    return stream ? boxed<stream_state>(std::move(*stream)) : nullptr;
}
} // namespace

context::context(role mode)
    : state_(std::make_shared<configuration>(std::in_place_type<quic_ossl::context>, mode))
{
}

context::context(role mode, const tls::config& settings)
    : state_(std::make_shared<configuration>(std::in_place_type<quic_ng::context>, mode, settings))
    , verifies_peer_(!settings.insecure_skip_verify)
{
}

void context::set_max_datagram_frame_size(std::size_t bytes)
{
    state_->visit([&](auto& c) { c.set_max_datagram_frame_size(bytes); });
}

void context::load_verify_file(const std::string& path)
{
    state_->visit([&](auto& c) { c.load_verify_file(path); });
}

void context::use_certificate_chain(const std::string& chain, const std::string& key)
{
    state_->visit([&](auto& ctx) { ctx.use_certificate_chain(chain, key); });
}

void context::set_alpn_protocols(const std::vector<std::string>& protocols)
{
    state_->visit([&](auto& c) { c.set_alpn_protocols(protocols); });
}

connection::connection(io_context& io, const context_type& c)
    : state_(c.state_->visit(
          [&](auto& cfg)
          {
              using backend = std::conditional_t<
                  std::is_same_v<std::decay_t<decltype(cfg)>, quic_ossl::context>,
                  quic_ossl::connection,
                  quic_ng::connection>;
              return std::make_shared<connection_state>(std::in_place_type<backend>, io, cfg);
          }
      ))
{
}

listener::listener(io_context& io, udp::endpoint local, const context_type& c)
    : state_(c.state_->visit(
          [&](auto& cfg)
          {
              using backend = std::conditional_t<
                  std::is_same_v<std::decay_t<decltype(cfg)>, quic_ossl::context>,
                  quic_ossl::listener,
                  quic_ng::listener>;
              return std::make_shared<engine>(std::in_place_type<backend>, io, std::move(local), cfg);
          }
      ))
{
}

listener::~listener() = default;

connection::connection(std::shared_ptr<connection_state> s)
    : state_(std::move(s))
{
}

stream::stream(std::shared_ptr<stream_state> s)
    : state_(std::move(s))
{
}

connection::connection(connection&&) noexcept = default;
connection& connection::operator=(connection&&) noexcept = default;
connection::~connection() = default;
stream::stream(stream&&) noexcept = default;
stream& stream::operator=(stream&&) noexcept = default;
stream::~stream() = default;

task<connection> listener::accept(std::chrono::milliseconds timeout)
{
    co_return connection(
        co_await state_->visit([&](auto& l) { return boxed_task<connection_state>(l.accept(timeout)); })
    );
}

task<void> connection::connect(udp::endpoint peer, std::string name, std::chrono::milliseconds timeout)
{
    return state_->visit([&](auto& c) { return c.connect(std::move(peer), std::move(name), timeout); });
}

task<stream> connection::connect_early(
    udp::endpoint peer,
    std::string name,
    std::string request,
    std::chrono::milliseconds timeout
)
{
    if (auto* native = std::get_if<quic_ng::connection>(&state_->value))
    {
        co_return stream(
            boxed<stream_state>(
                co_await native->connect_early(std::move(peer), std::move(name), std::move(request), timeout)
            )
        );
    }
    co_await connect(std::move(peer), std::move(name), timeout);
    auto s = co_await open_stream();
    co_await s.write_all(as_bytes(request));
    co_return s;
}

task<stream> connection::open_stream(stream_type type)
{
    co_return stream(co_await state_->visit([&](auto& c) { return boxed_task<stream_state>(c.open_stream(type)); }));
}

task<stream> connection::accept_stream()
{
    co_return stream(co_await state_->visit([](auto& c) { return boxed_task<stream_state>(c.accept_stream()); }));
}

std::optional<stream> connection::try_open_stream(stream_type type)
{
    if (auto s =
            state_->visit([&](auto& c) { return optional_stream(pace::quic::quic_driver::try_open_stream(c, type)); }))
    {
        return stream(std::move(s));
    }
    return {};
}

std::optional<stream> connection::try_accept_stream()
{
    if (auto s = state_->visit([](auto& c) { return optional_stream(pace::quic::quic_driver::try_accept_stream(c)); }))
    {
        return stream(std::move(s));
    }
    return {};
}

void quic_driver::wake(quic::connection& c)
{
    c.state_->visit(
        [](auto& conn)
        {
            if constexpr (std::is_same_v<std::decay_t<decltype(conn)>, quic_ossl::connection>)
            {
                quic_ossl::quic_driver::wake(conn);
            }
            else
            {
                quic_ng::quic_driver::wake(conn);
            }
        }
    );
}

std::uint64_t stream::id() const noexcept
{
    return state_->visit([&](auto& impl) -> std::uint64_t { return impl.id(); });
}

bool stream::is_unidirectional() const noexcept
{
    return state_->visit([&](auto& impl) -> bool { return impl.is_unidirectional(); });
}

bool stream::is_local() const noexcept
{
    return state_->visit([&](auto& impl) -> bool { return impl.is_local(); });
}

io_context& stream::context() const noexcept
{
    return state_->visit([&](auto& impl) -> io_context& { return impl.context(); });
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    return state_->visit([&](auto& impl) -> task<std::size_t> { return impl.read_some(buffer); });
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    return state_->visit([&](auto& impl) -> task<void> { return impl.write_all(bytes); });
}

task<void> stream::shutdown_write()
{
    return state_->visit([&](auto& impl) -> task<void> { return impl.shutdown_write(); });
}

void stream::close() noexcept
{
    if (!state_)
    {
        return;
    }
    state_->visit([&](auto& impl) -> void { return impl.close(); });
}

task<void> stream::wait_events()
{
    return state_->visit([&](auto& impl) -> task<void> { return pace::quic::quic_driver::wait_events(impl); });
}

std::optional<std::uint64_t> stream::peer_reset() const noexcept
{
    return state_->visit([](const auto& impl) { return pace::quic::quic_driver::peer_reset(impl); });
}

std::optional<std::uint64_t> stream::peer_stop() const noexcept
{
    return state_->visit([](const auto& impl) { return pace::quic::quic_driver::peer_stop(impl); });
}

bool stream::send_complete() const noexcept
{
    return state_->visit([](const auto& impl) { return pace::quic::quic_driver::send_complete(impl); });
}

bool stream::stop_read(std::uint64_t application_error)
{
    return state_->visit([&](auto& impl) { return pace::quic::quic_driver::stop_read(impl, application_error); });
}

std::optional<std::size_t> stream::try_read(std::span<std::byte> buffer, bool defer_credit)
{
    return state_->visit(
        [&](auto& impl) -> std::optional<std::size_t>
        { return pace::quic::quic_driver::try_read(impl, buffer, defer_credit); }
    );
}

void stream::credit(std::size_t bytes)
{
    state_->visit([&](auto& impl) { pace::quic::quic_driver::credit(impl, bytes); });
}

std::size_t stream::try_write(std::span<const std::byte> bytes)
{
    return state_->visit([&](auto& impl) -> std::size_t { return pace::quic::quic_driver::try_write(impl, bytes); });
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
    return state_->visit(
        [&](auto& impl) -> std::uint64_t { return pace::quic::quic_driver::pending_write_bytes(impl); }
    );
}

void stream::finish_write()
{
    state_->visit([&](auto& impl) -> void { return impl.finish_write(); });
}

void stream::reset(std::uint64_t error) noexcept
{
    if (!state_)
    {
        return;
    }
    state_->visit([&](auto& impl) -> void { return impl.reset(error); });
}

bool connection::datagrams_negotiated() const noexcept
{
    return state_->visit([](const auto& impl) { return quic_driver::datagrams_negotiated(impl); });
}

std::size_t connection::max_datagram_size() const
{
    return state_->visit([](const auto& impl) { return impl.max_datagram_size(); });
}

std::size_t connection::max_receive_datagram_size() const noexcept
{
    return state_->visit([](const auto& impl) { return quic_driver::max_receive_datagram_size(impl); });
}

udp::endpoint connection::bound_endpoint() const
{
    return state_->visit([](const auto& impl) { return quic_driver::bound_endpoint(impl); });
}

void connection::send_datagram(std::span<const std::byte> data)
{
    state_->visit([&](auto& impl) { impl.send_datagram(data); });
}

task<std::vector<std::byte>> connection::receive_datagram()
{
    return state_->visit([](auto& impl) { return impl.receive_datagram(); });
}

std::optional<std::vector<std::byte>> connection::try_receive_datagram()
{
    return state_->visit([](auto& impl) { return quic_driver::try_receive_datagram(impl); });
}

std::optional<udp::endpoint> connection::observed_peer() const
{
    return state_->visit([](const auto& impl) { return quic_driver::observed_peer(impl); });
}

void connection::limit_udp_payload(std::size_t size)
{
    state_->visit([&](auto& impl) { quic_driver::limit_udp_payload(impl, size); });
}

std::string connection::server_name() const
{
    return state_->visit([](const auto& impl) { return pace::quic::quic_driver::server_name(impl); });
}

std::string connection::selected_protocol() const
{
    return state_->visit([&](auto& impl) -> std::string { return impl.selected_protocol(); });
}

task<void> connection::wait_events()
{
    return state_->visit([&](auto& impl) -> task<void> { return pace::quic::quic_driver::wait_events(impl); });
}

io_context& connection::context() const noexcept
{
    return state_->visit([&](auto& impl) -> io_context& { return impl.context(); });
}

bool connection::is_open() const noexcept
{
    if (!state_)
    {
        return false;
    }
    return state_->visit([&](auto& impl) -> bool { return impl.is_open(); });
}

std::uint64_t connection::peer_bidi_limit() const
{
    return state_->visit([](const auto& impl) { return pace::quic::quic_driver::peer_bidi_limit(impl); });
}

bool connection::close_gracefully(std::uint64_t application_error)
{
    return state_->visit([&](auto& impl)
                         { return pace::quic::quic_driver::close_gracefully(impl, application_error); });
}

void connection::close(std::uint64_t error) noexcept
{
    if (!state_)
    {
        return;
    }
    state_->visit([&](auto& impl) -> void { return impl.close(error); });
}

io_context& listener::context() const noexcept
{
    return state_->visit([&](auto& impl) -> io_context& { return impl.context(); });
}

udp::endpoint listener::local_endpoint() const
{
    return state_->visit([&](auto& impl) -> udp::endpoint { return impl.local_endpoint(); });
}

bool listener::is_open() const noexcept
{
    if (!state_)
    {
        return false;
    }
    return state_->visit([&](auto& impl) -> bool { return impl.is_open(); });
}

void listener::close() noexcept
{
    if (!state_)
    {
        return;
    }
    state_->visit([&](auto& impl) -> void { return impl.close(); });
}

bool connection::resumed() const noexcept
{
    if (!state_)
    {
        return false;
    }
    auto* impl = std::get_if<quic_ng::connection>(&state_->value);
    return impl && impl->resumed();
}

bool connection::ech_accepted() const noexcept
{
    if (!state_)
    {
        return false;
    }
    auto* impl = std::get_if<quic_ng::connection>(&state_->value);
    return impl && impl->ech_accepted();
}

bool connection::early_data_accepted() const noexcept
{
    if (!state_)
    {
        return false;
    }
    auto* impl = std::get_if<quic_ng::connection>(&state_->value);
    return impl && impl->early_data_accepted();
}

bool stream::received_early_data() const noexcept
{
    if (!state_)
    {
        return false;
    }
    auto* impl = std::get_if<quic_ng::stream>(&state_->value);
    return impl && impl->received_early_data();
}
} // namespace pace::quic
