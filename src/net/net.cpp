#if defined(__APPLE__)
// Apple's switch for the RFC 3542 IPv6 socket API (IPV6_RECVPKTINFO, IPV6_TCLASS); the name is Apple's.
#define __APPLE_USE_RFC_3542 // NOLINT(bugprone-reserved-identifier, readability-identifier-naming)
#endif
#include <pace/net/tcp.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/this_context.hpp>
#include "net/adopt_socket.hpp"
#include "net/client_operation.hpp"
#include "net/gather_write.hpp"
#include "net/proxy_protocol.hpp"
#include "net/read_storage.hpp"
#include "net/socket_address.hpp"
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "net/tcp_options.hpp"
#include "runtime/owned_wait.hpp"
#include "runtime/profiling.hpp"
#include "runtime/socket_io.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#if defined(__APPLE__) && __has_include(<netinet/tcp_fsm.h>)
#include <netinet/tcp_fsm.h>
#endif
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace pace::net
{
void throw_foreign_context()
{
    throw std::logic_error("socket operation used from a different io_context");
}
} // namespace pace::net

namespace pace::tcp
{
namespace
{
using net::close_socket;
using net::interrupted;
using net::last_socket_error;
using net::socket_error_code;
using net::socket_length;
using net::would_block;

[[noreturn]] void socket_error(const char* what)
{
    net::throw_socket_error(what);
}

#if defined(_WIN32)
void bind_for_connect_ex(native_socket_type fd, const net::socket_address& peer)
{
    net::socket_address local;
    if (::getsockname(fd, local.data(), &local.length) != 0)
    {
        if (last_socket_error() != WSAEINVAL)
        {
            socket_error("getsockname before ConnectEx");
        }
        local = net::parse_socket_address(peer.native_family() == AF_INET ? "0.0.0.0" : "::", 0);
        if (::bind(fd, local.data(), local.length) != 0)
        {
            socket_error("bind before ConnectEx");
        }
    }
}

// ConnectEx can put the first application bytes in the SYN. Its OVERLAPPED and buffer
// must stay alive through cancellation, even when the socket is closed during the wait.
task<std::size_t> fast_open_send(stream& client, const net::socket_address& peer, std::span<const std::byte> bytes)
{
    const auto fd = client.native_handle();
    bind_for_connect_ex(fd, peer);
    GUID guid = WSAID_CONNECTEX;
    LPFN_CONNECTEX connect_ex{};
    DWORD count{};
    if (::WSAIoctl(
            fd,
            SIO_GET_EXTENSION_FUNCTION_POINTER,
            &guid,
            sizeof(guid),
            &connect_ex,
            sizeof(connect_ex),
            &count,
            nullptr,
            nullptr
        )
        != 0)
    {
        socket_error("lookup ConnectEx");
    }

    struct event_owner
    {
        HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        ~event_owner()
        {
            if (handle)
            {
                CloseHandle(handle);
            }
        }
    } event;

    if (!event.handle)
    {
        throw std::system_error(GetLastError(), std::system_category(), "create ConnectEx event");
    }
    OVERLAPPED request{};
    // Suppress a completion packet if an adopted handle is associated with a completion port.
    request.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(event.handle) | 1);
    const auto size = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 16384));
    if (!connect_ex(fd, peer.data(), peer.length, const_cast<std::byte*>(bytes.data()), size, &count, &request))
    {
        if (last_socket_error() != WSA_IO_PENDING)
        {
            socket_error("ConnectEx");
        }
        try
        {
            co_await client.context().wait_handle(event.handle);
        }
        catch (...)
        {
            if (client.is_open())
            {
                CancelIoEx(reinterpret_cast<HANDLE>(fd), &request);
            }
            WaitForSingleObject(event.handle, INFINITE);
            throw;
        }
        if (!client.is_open())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
        DWORD flags{};
        if (!WSAGetOverlappedResult(fd, &request, &count, FALSE, &flags))
        {
            socket_error("complete ConnectEx");
        }
    }
    if (::setsockopt(fd, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0) != 0)
    {
        socket_error("SO_UPDATE_CONNECT_CONTEXT");
    }
    co_return count;
}
#endif

// A peer can reset the connection between accept and the first option set on it. macOS and the BSDs then fail
// setsockopt and fcntl with EINVAL; other systems report the reset itself. The connection is already gone, so the
// accept loop drops it like a connection that was aborted while still queued.
bool peer_gone(const std::system_error& error) noexcept
{
    const auto code = error.code().value();
#if defined(_WIN32)
    return code == WSAECONNRESET || code == WSAECONNABORTED || code == WSAENOTCONN || code == WSAEINVAL;
#else
    return code == EINVAL || code == ECONNRESET || code == ECONNABORTED || code == ENOTCONN;
#endif
}

// Configures a socket that accept just returned. Returns false, with the socket closed, when the peer is gone.
bool configure_accepted(native_socket_type fd)
{
    try
    {
        net::configure_stream(fd);
    }
    catch (const std::system_error& error)
    {
        close_socket(fd);
        if (peer_gone(error))
        {
            return false;
        }
        throw;
    }
    catch (...)
    {
        close_socket(fd);
        throw;
    }
    return true;
}

native_socket_type accept_socket(native_socket_type listener)
{
#if defined(__linux__)
    const auto fast = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fast != invalid_socket || errno != ENOSYS)
    {
        return fast;
    }
#endif
    const auto fd = ::accept(listener, nullptr, nullptr);
    if (fd != invalid_socket && !configure_accepted(fd))
    {
        // Reported as an aborted connection, which the accept loop retries.
#if defined(_WIN32)
        ::WSASetLastError(WSAECONNABORTED);
#else
        errno = ECONNABORTED;
#endif
        return invalid_socket;
    }
    return fd;
}

bool is_listener(native_socket_type fd)
{
#if defined(__APPLE__)
    tcp_connection_info info{};
    socket_length size = sizeof(info);
    if (::getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &size) != 0)
    {
        socket_error("getsockopt(TCP_CONNECTION_INFO)");
    }
    // XNU's TCP_CONNECTION_INFO ABI uses TCPS_LISTEN = 1. The iOS SDK exports
    // the query and its structure but omits <netinet/tcp_fsm.h>.
    constexpr unsigned listen_state = 1;
#ifdef TCPS_LISTEN
    static_assert(TCPS_LISTEN == listen_state);
#endif
    return info.tcpi_state == listen_state;
#else
    return net::socket_option(fd, SOL_SOCKET, SO_ACCEPTCONN) != 0;
#endif
}

bool retry_accept(int error) noexcept
{
#if defined(_WIN32)
    // WSAENOTCONN: the completion backend could not update the context of a connection that was already reset.
    return error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAENOTCONN;
#else
    const bool aborted = error == ECONNABORTED || error == EPROTO;
#if defined(__linux__)
    // Linux reports errors from queued connections through accept itself.
    return aborted || error == ENETDOWN || error == ENOPROTOOPT || error == EHOSTDOWN || error == ENONET
           || error == EHOSTUNREACH || error == EOPNOTSUPP || error == ENETUNREACH;
#else
    return aborted;
#endif
#endif
}

bool accept_resource_pressure(int error) noexcept
{
#if defined(_WIN32)
    return error == WSAEMFILE || error == WSAENOBUFS;
#else
    return error == EMFILE || error == ENFILE || error == ENOBUFS || error == ENOMEM;
#endif
}

int set_option(native_socket_type fd, int level, int name, int value)
{
    return ::setsockopt(fd, level, name, reinterpret_cast<const char*>(&value), sizeof(value));
}

native_socket_type create_socket(address_family family)
{
    initialize_sockets();
#if defined(_WIN32)
    const auto fd = create_windows_socket(net::native_address_family(family), SOCK_STREAM, IPPROTO_TCP);
#elif defined(__linux__)
    const auto fd = ::socket(net::native_address_family(family), SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
#else
    const auto fd = ::socket(net::native_address_family(family), SOCK_STREAM, 0);
#endif
    if (fd == invalid_socket)
    {
        socket_error("socket");
    }
    try
    {
#if !defined(__linux__)
        net::configure_stream(fd);
#endif
        // Outbound mapped IPv4 destinations work consistently across systems.
        // A listener overrides this before binding, defaulting to IPv6-only.
        if (family == address_family::ipv6 && set_option(fd, IPPROTO_IPV6, IPV6_V6ONLY, 0) < 0)
        {
            socket_error("setsockopt(IPV6_V6ONLY)");
        }
    }
    catch (...)
    {
        close_socket(fd);
        throw;
    }
    return fd;
}

void check_operation(io_context& context, native_socket_type fd)
{
    if (auto error = net::socket_state(context, fd))
    {
        throw std::system_error(error);
    }
}
} // namespace

stream::stream(io_context& context)
    : stream(context, address_family::unspecified)
{
}

stream::stream(io_context& context, address_family family)
    : context_(&context)
    , fd_(create_socket(family == address_family::unspecified ? address_family::ipv4 : family))
    , family_(family == address_family::unspecified ? address_family::ipv4 : family)
    , automatic_family_(family == address_family::unspecified)
{
}

stream::stream(io_context& context, native_socket_type fd, address_family family) noexcept
    : context_(&context)
    , fd_(fd)
    , family_(family)
    , automatic_family_(false)
    , connect_started_(true)
{
}

stream stream::adopt(io_context& context, native_socket_type fd)
{
    const auto family = net::inspect_socket(fd, SOCK_STREAM);
    if (is_listener(fd))
    {
        throw std::invalid_argument("cannot adopt a listener as a TCP stream");
    }
    net::socket_address peer;
    const bool connected = ::getpeername(fd, peer.data(), &peer.length) == 0;
    if (!connected)
    {
        const int error = last_socket_error();
#if defined(_WIN32)
        if (error != WSAENOTCONN && error != WSAEINVAL)
#else
        if (error != ENOTCONN)
#endif
        {
            throw std::system_error(socket_error_code(error), "getpeername");
        }
    }
    net::configure_stream(fd);
    stream result(context, fd, family);
    result.adopted_ = true;
    result.connect_started_ = connected;
    return result;
}

stream::~stream()
{
    close();
}

stream::stream(stream&& other) noexcept
    : read_may_be_ready_(other.read_may_be_ready_)
    , prefetch_reads_(other.prefetch_reads_)
    , context_(other.context_)
    , fd_(std::exchange(other.fd_, invalid_socket))
    , adopted_(other.adopted_)
    , family_(other.family_)
    , automatic_family_(other.automatic_family_)
    , connect_started_(other.connect_started_)
    , no_delay_(other.no_delay_)
    , proxy_header_(std::move(other.proxy_header_))
    , pending_proxy_policy_(std::move(other.pending_proxy_policy_))
    , proxy_deadline_(other.proxy_deadline_)
{
}

stream& stream::operator=(stream&& other) noexcept
{
    if (this != &other)
    {
        close();
        read_may_be_ready_ = other.read_may_be_ready_;
        prefetch_reads_ = other.prefetch_reads_;
        context_ = other.context_;
        fd_ = std::exchange(other.fd_, invalid_socket);
        adopted_ = other.adopted_;
        family_ = other.family_;
        automatic_family_ = other.automatic_family_;
        connect_started_ = other.connect_started_;
        no_delay_ = other.no_delay_;
        proxy_header_ = std::move(other.proxy_header_);
        pending_proxy_policy_ = std::move(other.pending_proxy_policy_);
        proxy_deadline_ = other.proxy_deadline_;
    }
    return *this;
}

task<void> stream::connect(endpoint destination, connect_options options)
{
    return connect_impl<false>(std::move(destination), std::move(options));
}

task<result<void>> stream::connect(as_result_t, endpoint destination, connect_options options)
{
    return connect_impl<true>(std::move(destination), std::move(options));
}

template <bool with_result>
task<result_access::value<with_result, void>> stream::connect_impl(
    endpoint destination,
    connect_options options,
    std::span<const std::byte> first_write
)
{
    if (auto error = net::socket_state(*context_, fd_))
    {
        co_return result_access::fail<with_result, void>(error, "TCP connect");
    }

    auto address =
        net::parse_socket_address(destination.address, destination.port, destination.family, destination.scope_id);
    if (connect_started_)
    {
        throw std::logic_error("TCP connect may only be started once per stream");
    }
    if (address.family() != family_)
    {
        if (!automatic_family_)
        {
            co_return result_access::fail<with_result, void>(
                std::make_error_code(std::errc::address_family_not_supported),
                "TCP connect family"
            );
        }
        const auto replacement = create_socket(address.family());
        try
        {
            if (no_delay_ && set_option(replacement, IPPROTO_TCP, TCP_NODELAY, 1) < 0)
            {
                socket_error("setsockopt(TCP_NODELAY)");
            }
        }
        catch (...)
        {
            close_socket(replacement);
            throw;
        }
        context_->release_socket(fd_);
        close_socket(std::exchange(fd_, replacement));
        family_ = address.family();
    }
    connect_started_ = true;
    net::apply_tcp_options(fd_, family_, options.socket);
    if (options.socket.fast_open)
    {
        net::enable_client_fast_open(fd_);
    }
    if (options.pre_connect)
    {
        options.pre_connect(native_handle());
        if (auto error = net::socket_state(*context_, fd_))
        {
            co_return result_access::fail<with_result, void>(error, "TCP connect");
        }
    }
#if defined(_WIN32)
    if (first_write.empty() && socket_completion_access::enabled(*context_, adopted_))
    {
        try
        {
            bind_for_connect_ex(fd_, address);
        }
        catch (const std::system_error& error)
        {
            co_return result_access::fail<with_result, void>(error.code(), "bind before ConnectEx");
        }
        auto completion = co_await socket_io{
            .context = *context_,
            .fd = fd_,
            .opcode = socket_opcode::connect,
            .address = address.data(),
            .address_size = address.length
        };
        if (completion.supported)
        {
            if (completion.error)
            {
                co_return result_access::fail<with_result, void>(completion.error, "ConnectEx");
            }
            co_return result_access::success<with_result>();
        }
    }
#endif
    std::size_t queued = 0;
    int status;
    do
    {
#if defined(_WIN32)
        if (!first_write.empty())
        {
            queued = co_await fast_open_send(*this, address, first_write);
            status = 0;
        }
        else
#elif defined(__FreeBSD__)
        if (!first_write.empty())
        {
            // An addressed first send starts a nonblocking TCP connect. The
            // remaining bytes must wait for the handshake, even after a successful sendto.
            const auto sent = ::sendto(
                fd_,
                first_write.data(),
                std::min<std::size_t>(first_write.size(), 16384),
                0,
                address.data(),
                address.length
            );
            if (sent >= 0)
            {
                queued = static_cast<std::size_t>(sent);
                status = EINPROGRESS;
                break;
            }
            status = -1;
        }
        else
#elif defined(__APPLE__)
        if (!first_write.empty())
        {
            iovec data{const_cast<std::byte*>(first_write.data()), std::min<std::size_t>(first_write.size(), 16384)};
            sa_endpoints_t endpoints{};
            endpoints.sae_dstaddr = address.data();
            endpoints.sae_dstaddrlen = address.length;
            status = ::connectx(fd_, &endpoints, SAE_ASSOCID_ANY, CONNECT_DATA_IDEMPOTENT, &data, 1, &queued, nullptr);
        }
        else
#endif
        {
            status = ::connect(fd_, address.data(), address.length);
        }
        status = status < 0 ? last_socket_error() : 0;
    } while (interrupted(status));
    if (status != 0)
    {
#if defined(_WIN32)
        const bool failed = status != WSAEWOULDBLOCK && status != WSAEINPROGRESS && status != WSAEALREADY;
#else
        const bool failed = status != EINPROGRESS && status != EALREADY;
#endif
        if (failed)
        {
            co_return result_access::fail<with_result, void>(socket_error_code(status), "connect");
        }
        if (auto reason = co_await net::socket_wait{*context_, fd_, true})
        {
            co_return result_access::fail<with_result, void>(reason, "TCP connect");
        }
        if (auto error = net::socket_state(*context_, fd_))
        {
            co_return result_access::fail<with_result, void>(error, "TCP connect");
        }

        int error = 0;
        socket_length length = sizeof(error);
        if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) < 0)
        {
            co_return result_access::fail<with_result, void>(
                socket_error_code(last_socket_error()),
                "getsockopt(SO_ERROR)"
            );
        }
        if (error != 0)
        {
            co_return result_access::fail<with_result, void>(socket_error_code(error), "connect");
        }
    }
    if (queued < first_write.size())
    {
        co_return co_await write_impl<with_result>(first_write.subspan(queued));
    }
    co_return result_access::success<with_result>();
}

task<std::size_t> stream::read_some(std::span<std::byte> buffer)
{
    return read_impl<false>(buffer);
}

task<std::size_t> stream::read_interruptible(std::span<std::byte> buffer)
{
    return read_impl<false>(buffer, false);
}

task<std::size_t> stream::read_interruptible(read_storage& storage)
{
    return read_impl<false, true>({}, false, &storage);
}

task<result<std::size_t>> stream::read_some(as_result_t, std::span<std::byte> buffer)
{
    return read_impl<true>(buffer);
}

task<void> stream::prepare_proxy_header()
{
    if (pending_proxy_policy_)
    {
        net::pending_operation guard(reading_, "another TCP read is pending");
        auto policy = std::move(pending_proxy_policy_);
        try
        {
            proxy_header_ = co_await with_deadline(deadline(proxy_deadline_), net::read_proxy_header(*this, *policy));
        }
        catch (...)
        {
            close();
            throw;
        }
    }
}

namespace
{
auto receive_bytes(native_socket_type fd, std::span<std::byte> buffer, unsigned capacity)
{
    return profiling::measure(
        profiling::stage::recv,
        [&]
        {
#ifdef __APPLE__
            return ::read(fd, buffer.data(), capacity);
#else
            return ::recv(fd, reinterpret_cast<char*>(buffer.data()), static_cast<int>(capacity), 0);
#endif
        }
    );
}
} // namespace

std::optional<std::size_t> read_hint::try_read(stream& socket, storage& scratch)
{
    if (auto error = net::socket_state(*socket.context_, socket.fd_))
    {
        throw std::system_error(error.code(), "TCP read_some");
    }
    const auto buffer = scratch.acquire();
    const auto capacity = static_cast<unsigned>(std::min<std::size_t>(buffer.size(), INT_MAX));
    for (;;)
    {
        const auto count = receive_bytes(socket.fd_, buffer, capacity);
        if (count >= 0)
        {
            socket.read_may_be_ready_ = std::cmp_equal(count, capacity);
            return static_cast<std::size_t>(count);
        }
        const auto error = last_socket_error();
        if (interrupted(error))
        {
            continue;
        }
        scratch.release();
        if (!would_block(error))
        {
            throw std::system_error(socket_error_code(error), "recv");
        }
        socket.read_may_be_ready_ = false;
        return std::nullopt;
    }
}

template <bool with_result, bool deferred>
task<result_access::value<with_result, std::size_t>> stream::read_impl(
    std::span<std::byte> buffer,
    bool use_completion,
    read_storage* storage
)
{
    if (auto error = net::socket_state(*context_, fd_))
    {
        co_return result_access::fail<with_result, std::size_t>(error, "TCP read_some");
    }

    if constexpr (with_result)
    {
        if (reading_)
        {
            co_return result_access::fail<with_result, std::size_t>(
                std::make_error_code(std::errc::operation_in_progress),
                "TCP read"
            );
        }
    }
    const auto length = deferred ? storage->size : buffer.size();
    if (pending_proxy_policy_ && length != 0)
    {
        try
        {
            co_await prepare_proxy_header();
        }
        catch (const std::system_error& error)
        {
            if constexpr (!with_result)
            {
                throw;
            }
            co_return result_access::fail<with_result, std::size_t>(error.code(), "TCP PROXY header");
        }
    }
    if constexpr (!deferred)
    {
        // Keep the posted receive out of the readiness-only coroutine frame.
        if (length && use_completion && socket_completion_access::enabled(*context_, adopted_))
        {
            const auto completion = co_await posted_read(*this, buffer);
            if (completion.supported)
            {
                if (completion.error)
                {
                    co_return result_access::fail<with_result, std::size_t>(completion.error, "TCP read_some");
                }
                co_return static_cast<std::size_t>(completion.value);
            }
        }
    }
    net::pending_operation guard(reading_, "another TCP read is pending");
    if (length == 0)
    {
        co_return 0;
    }
    const auto capacity = static_cast<unsigned>(std::min<std::size_t>(length, INT_MAX));
    bool wait = !read_may_be_ready_;
    for (;;)
    {
        if (wait)
        {
            if (auto reason = co_await net::socket_wait{*context_, fd_, false})
            {
                co_return result_access::fail<with_result, std::size_t>(reason, "TCP read_some");
            }
            wait = false;
        }
        if (auto error = net::socket_state(*context_, fd_))
        {
            co_return result_access::fail<with_result, std::size_t>(error, "TCP read_some");
        }

        if constexpr (deferred)
        {
            buffer = storage->acquire();
        }
        const auto count = receive_bytes(fd_, buffer, capacity);
        if (count >= 0)
        {
            read_may_be_ready_ = std::cmp_equal(count, capacity);
            co_return static_cast<std::size_t>(count);
        }
        const auto error = last_socket_error();
        if (interrupted(error))
        {
            continue;
        }
        if (!would_block(error))
        {
            co_return result_access::fail<with_result, std::size_t>(socket_error_code(error), "recv");
        }
        if constexpr (deferred)
        {
            buffer = {};
            storage->release();
        }
        wait = true;
    }
}

task<void> stream::write_all(std::span<const std::byte> bytes)
{
    return write_impl<false>(bytes);
}

task<result<void>> stream::write_all(as_result_t, std::span<const std::byte> bytes)
{
    return write_impl<true>(bytes);
}

#ifndef _WIN32
task<void> gather_write::send(
    stream& socket,
    std::span<const std::byte> first,
    std::span<const std::byte> second,
    std::size_t* progress
)
{
    return socket.write_impl<false, true>(first, second, progress);
}
#endif

template <bool with_result, bool gathered>
task<result_access::value<with_result, void>> stream::write_impl(
    std::span<const std::byte> bytes,
    std::span<const std::byte> tail,
    std::size_t* progress
)
{
    constexpr std::size_t write_quantum = std::size_t{1024} * 1024;
    auto budget = write_quantum;
    if constexpr (with_result)
    {
        if (writing_)
        {
            co_return result_access::fail<with_result, void>(
                std::make_error_code(std::errc::operation_in_progress),
                "TCP write"
            );
        }
    }
    net::pending_operation guard(writing_, "another TCP write is pending");
    for (;;)
    {
        if (auto error = net::socket_state(*context_, fd_))
        {
            co_return result_access::fail<with_result, void>(error, "TCP write_all");
        }

        if constexpr (gathered)
        {
            if (bytes.empty())
            {
                bytes = std::exchange(tail, {});
            }
        }
        if (bytes.empty())
        {
            co_return result_access::success<with_result>();
        }
#if defined(MSG_NOSIGNAL)
        constexpr int flags = MSG_NOSIGNAL;
#else
        constexpr int flags = 0;
#endif
        const auto size = static_cast<unsigned>(std::min(bytes.size(), budget));
        auto opcode = socket_opcode::send;
        void* data = const_cast<std::byte*>(bytes.data());
#ifndef _WIN32
        std::array<iovec, gathered ? 2 : 0> vectors{};
        msghdr message{};
        if constexpr (gathered)
        {
            if (!tail.empty() && size < budget)
            {
                vectors[0] = {data, size};
                vectors[1] = {const_cast<std::byte*>(tail.data()), std::min(budget - size, tail.size())};
                message.msg_iov = vectors.data();
                message.msg_iovlen = vectors.size();
                opcode = socket_opcode::send_message;
                data = &message;
            }
        }
#endif
        socket_io_result completion{.supported = false};
        if (socket_completion_access::enabled(*context_, adopted_))
        {
            completion = co_await socket_io{
                .context = *context_,
                .fd = fd_,
                .opcode = opcode,
                .data = data,
                .size = size,
                .flags = flags,
                .allow_zero_copy = !adopted_
            };
            // A close cannot cancel a positive completion already dequeued by the reactor.
            if (!is_open())
            {
                if (progress && completion.supported && !completion.error && completion.value > 0)
                {
                    *progress += static_cast<std::size_t>(completion.value);
                }
                co_return result_access::fail<with_result, void>(
                    std::make_error_code(std::errc::operation_canceled),
                    "TCP write_all"
                );
            }
        }
        if (!completion.supported)
        {
            const auto count = profiling::measure(
                profiling::stage::send,
                [&]
                {
#ifndef _WIN32
                    if constexpr (gathered)
                    {
                        if (opcode == socket_opcode::send_message)
                        {
                            return ::sendmsg(fd_, &message, flags);
                        }
                    }
#endif
                    return ::send(fd_, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(size), flags);
                }
            );
            if (count < 0)
            {
                completion.error = socket_error_code(last_socket_error());
            }
            else
            {
                completion.value = static_cast<native_socket_type>(count);
            }
        }
        const auto count = completion.value;
        if (!completion.error && count > 0)
        {
            const auto sent = static_cast<std::size_t>(count);
            if constexpr (gathered)
            {
                if (progress)
                {
                    *progress += sent;
                }
                if (sent >= bytes.size())
                {
                    tail = tail.subspan(sent - bytes.size());
                    bytes = {};
                }
                else
                {
                    bytes = bytes.subspan(sent);
                }
            }
            else
            {
                bytes = bytes.subspan(sent);
            }
            if (bytes.empty() && (!gathered || tail.empty()))
            {
                co_return result_access::success<with_result>();
            }
            budget -= sent;
            if (budget == 0)
            {
                co_await context_->yield();
                if (!is_open())
                {
                    co_return result_access::fail<with_result, void>(
                        std::make_error_code(std::errc::operation_canceled),
                        "TCP write_all"
                    );
                }
                budget = write_quantum;
                continue;
            }
            // A short non-blocking send usually exhausted the TCP send queue.
            // Await writable on the remaining suffix as for EAGAIN. Level
            // readiness also covers space freed since send() returned.
            if (sent == size || completion.supported || gathered || adopted_)
            {
                continue;
            }
        }
        else if (!completion.error)
        {
            co_return result_access::fail<with_result, void>(
                std::make_error_code(std::errc::broken_pipe),
                "TCP write_all"
            );
        }
        else
        {
            const auto error = completion.error.value();
            if (interrupted(error))
            {
                continue;
            }
            if (!would_block(error))
            {
                co_return result_access::fail<with_result, void>(completion.error, "send");
            }
        }
        if (auto reason = co_await net::socket_wait{*context_, fd_, true})
        {
            co_return result_access::fail<with_result, void>(reason, "TCP write_all");
        }
        // Readiness may have queued the write before close() cancels the socket's waits.
        if (!is_open())
        {
            co_return result_access::fail<with_result, void>(
                std::make_error_code(std::errc::operation_canceled),
                "TCP write_all"
            );
        }
        budget = write_quantum;
    }
}

void stream::set_no_delay(bool enabled)
{
    check_operation(*context_, fd_);
    const int value = enabled ? 1 : 0;
    if (set_option(fd_, IPPROTO_TCP, TCP_NODELAY, value) < 0)
    {
        socket_error("setsockopt(TCP_NODELAY)");
    }
    no_delay_ = enabled;
}

endpoint stream::local_endpoint() const
{
    check_operation(*context_, fd_);
    net::socket_address address;
    if (::getsockname(fd_, address.data(), &address.length) < 0)
    {
        socket_error("getsockname");
    }
    return net::socket_endpoint<endpoint>(address.data(), address.length);
}

endpoint stream::remote_endpoint() const
{
    check_operation(*context_, fd_);
    if (pending_proxy_policy_)
    {
        throw std::logic_error("TCP peer unknown until the pending PROXY header is read; await prepare_proxy_header()");
    }
    if (proxy_header_ && proxy_header_->source)
    {
        return *proxy_header_->source;
    }
    return socket_peer();
}

endpoint stream::socket_peer() const
{
    check_operation(*context_, fd_);
    net::socket_address address;
    if (::getpeername(fd_, address.data(), &address.length) < 0)
    {
        socket_error("getpeername");
    }
    return net::socket_endpoint<endpoint>(address.data(), address.length);
}

task<void> stream::close_gracefully(std::chrono::milliseconds linger, std::size_t discard_limit)
{
    if (linger.count() < 0)
    {
        throw std::invalid_argument("negative TCP close linger");
    }
    try
    {
        check_operation(*context_, fd_);
        net::pending_operation guard(reading_, "another TCP read is pending");
#if defined(_WIN32)
        constexpr int send_side = SD_SEND;
#else
        constexpr int send_side = SHUT_WR;
#endif
        int result;
        do
        {
            result = ::shutdown(fd_, send_side);
        } while (result < 0 && interrupted(last_socket_error()));
        if (result < 0)
        {
            socket_error("shutdown(send)");
        }
        if (linger.count() == 0 || discard_limit == 0)
        {
            close();
            co_return;
        }

        const auto started = std::chrono::steady_clock::now();
        const auto allowed_time = std::chrono::duration<long double>(linger);
        bool expired = false;
        auto deadline = context_->call_after(
            linger,
            [this, &expired]
            {
                expired = true;
                close();
            }
        );
        std::array<char, 4096> discarded{};
        std::size_t total = 0;
        while (!expired && total < discard_limit
               && std::chrono::duration<long double>(std::chrono::steady_clock::now() - started) < allowed_time)
        {
            check_operation(*context_, fd_);
            const auto wanted = static_cast<int>(std::min(discarded.size(), discard_limit - total));
            const auto count =
                profiling::measure(profiling::stage::recv, [&] { return ::recv(fd_, discarded.data(), wanted, 0); });
            if (count == 0)
            {
                break;
            }
            if (count > 0)
            {
                total += static_cast<std::size_t>(count);
                continue;
            }
            const auto error = last_socket_error();
            if (interrupted(error))
            {
                continue;
            }
            if (!would_block(error))
            {
                socket_error("recv during graceful close");
            }
            try
            {
                co_await owned_wait(context_->wait_readable(fd_));
            }
            catch (const std::system_error&)
            {
                // Timeout closes and cancels the readiness wait. If readiness
                // was already queued, the loop's expiry check avoids using the
                // closed handle; an independent context stop still propagates.
                if (expired && !context_->stopped())
                {
                    break;
                }
                throw;
            }
        }
        if (context_->stopped())
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
    }
    catch (...)
    {
        close();
        throw;
    }
    close();
}

void stream::close() noexcept
{
    if (fd_ != invalid_socket)
    {
        socket_completion_access::close(*context_, std::exchange(fd_, invalid_socket));
    }
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): public API; the by-value signature is kept for ABI stability
listener::listener(io_context& context, endpoint endpoint, listen_options options)
    : context_(&context)
{
    const auto address = net::parse_socket_address(endpoint.address, endpoint.port, endpoint.family, endpoint.scope_id);
    if (options.backlog <= 0)
    {
        throw std::invalid_argument("listen backlog must be positive");
    }
    if (address.family() == address_family::ipv4 && !options.ipv6_only)
    {
        throw std::invalid_argument("dual-stack listen requires an IPv6 endpoint");
    }
    if (options.proxy_protocol)
    {
        proxy_policy_ = std::make_shared<detail::proxy_policy>(*options.proxy_protocol);
    }
    family_ = address.family();
    fd_ = create_socket(family_);
    try
    {
        if (family_ == address_family::ipv6
            && set_option(fd_, IPPROTO_IPV6, IPV6_V6ONLY, options.ipv6_only ? 1 : 0) < 0)
        {
            socket_error("setsockopt(IPV6_V6ONLY)");
        }
#if defined(_WIN32)
        if (set_option(fd_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1) < 0)
        {
            socket_error("setsockopt(SO_EXCLUSIVEADDRUSE)");
        }
#else
        if (set_option(fd_, SOL_SOCKET, SO_REUSEADDR, 1) < 0)
        {
            socket_error("setsockopt(SO_REUSEADDR)");
        }
#endif
#if defined(SO_REUSEPORT_LB)
        if (options.reuse_port && set_option(fd_, SOL_SOCKET, SO_REUSEPORT_LB, 1) < 0)
        {
            socket_error("setsockopt(SO_REUSEPORT_LB)");
        }
#elif defined(SO_REUSEPORT)
        if (options.reuse_port && set_option(fd_, SOL_SOCKET, SO_REUSEPORT, 1) < 0)
        {
            socket_error("setsockopt(SO_REUSEPORT)");
        }
#else
        if (options.reuse_port)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "SO_REUSEPORT");
        }
#endif
        net::apply_tcp_options(fd_, family_, options.socket);
        if (::bind(fd_, address.data(), address.length) < 0)
        {
            socket_error("bind");
        }
        if (::listen(fd_, options.backlog) < 0)
        {
            socket_error("listen");
        }
        if (options.socket.fast_open)
        {
            net::enable_listener_fast_open(fd_, options.backlog);
        }
    }
    catch (...)
    {
        close_socket(std::exchange(fd_, invalid_socket));
        throw;
    }
}

listener::listener(io_context& context, native_socket_type fd, address_family family) noexcept
    : context_(&context)
    , fd_(fd)
    , family_(family)
{
}

listener listener::adopt(io_context& context, native_socket_type fd)
{
    const auto family = net::inspect_socket(fd, SOCK_STREAM);
    if (!is_listener(fd))
    {
        throw std::invalid_argument("adopt requires a listening TCP socket");
    }
    net::configure_stream(fd);
    listener result(context, fd, family);
    result.adopted_ = true;
    return result;
}

listener::~listener()
{
    close();
}

listener::listener(listener&& other) noexcept
    : context_(other.context_)
    , fd_(std::exchange(other.fd_, invalid_socket))
    , adopted_(other.adopted_)
    , family_(other.family_)
    , accept_attempts_(other.accept_attempts_)
    , proxy_policy_(std::move(other.proxy_policy_))
{
}

listener& listener::operator=(listener&& other) noexcept
{
    if (this != &other)
    {
        close();
        context_ = other.context_;
        fd_ = std::exchange(other.fd_, invalid_socket);
        adopted_ = other.adopted_;
        family_ = other.family_;
        accept_attempts_ = other.accept_attempts_;
        proxy_policy_ = std::move(other.proxy_policy_);
    }
    return *this;
}

task<stream> listener::accept()
{
    return accept_impl<false>();
}

task<result<stream>> listener::accept(as_result_t)
{
    return accept_impl<true>();
}

template <bool with_result>
task<result_access::value<with_result, stream>> listener::accept_impl()
{
    constexpr unsigned accept_quantum = 64;
    constexpr auto resource_backoff = std::chrono::milliseconds(50);
    if constexpr (with_result)
    {
        if (accepting_)
        {
            co_return result_access::fail<with_result, stream>(
                std::make_error_code(std::errc::operation_in_progress),
                "TCP accept"
            );
        }
    }
    net::pending_operation guard(accepting_, "another TCP accept is pending");

    struct accept_wait
    {
        cancellation_source source;
        cancellation_source*& slot;

        explicit accept_wait(cancellation_source*& active)
            : slot(active)
        {
            slot = &source;
        }

        accept_wait(const accept_wait&) = delete;
        accept_wait& operator=(const accept_wait&) = delete;

        ~accept_wait()
        {
            slot = nullptr;
        }
    };

    for (;;)
    {
        if (auto error = net::socket_state(*context_, fd_))
        {
            co_return result_access::fail<with_result, stream>(error, "TCP accept");
        }

        if (accept_attempts_ == accept_quantum)
        {
            accept_attempts_ = 0;
            co_await context_->yield();
            if (fd_ == invalid_socket)
            {
                co_return result_access::fail<with_result, stream>(
                    std::make_error_code(std::errc::operation_canceled),
                    "TCP accept"
                );
            }
            continue;
        }
        ++accept_attempts_;
        native_socket_type accepted = invalid_socket;
        std::error_code failure;
        socket_io_result completion{.supported = false};
        if (socket_completion_access::enabled(*context_, adopted_))
        {
            socket_io operation{
                .context = *context_,
                .fd = fd_,
                .opcode = socket_opcode::accept,
                // Only Winsock needs an IP family to create the accepted socket.
                .flags = family_ == address_family::unspecified ? AF_UNSPEC : net::native_address_family(family_)
            };
            completion = co_await operation;
            if (!completion.supported && operation.multishot_accept)
            {
                continue; // The backend disabled multishot. Retry as a single accept.
            }
        }
        if (completion.supported)
        {
            failure = completion.error;
            if (!failure)
            {
                accepted = completion.value;
#if defined(_WIN32)
                if (!configure_accepted(accepted))
                {
                    continue; // The peer reset the connection before it could be configured.
                }
#endif
            }
        }
        else
        {
            accepted = profiling::measure(profiling::stage::accept, [&] { return accept_socket(fd_); });
            if (accepted == invalid_socket)
            {
                failure = socket_error_code(last_socket_error());
            }
        }
        if (accepted != invalid_socket)
        {
            auto connection = stream(*context_, accepted, family_);
            connection.adopted_ = adopted_;
            if (proxy_policy_)
            {
                try
                {
                    if (!proxy_policy_->trusts(connection.socket_peer()))
                    {
                        continue;
                    }
                }
                catch (const std::system_error&)
                {
                    continue;
                }
                connection.pending_proxy_policy_ = proxy_policy_;
                connection.proxy_deadline_ = deadline::after(proxy_policy_->timeout).time();
            }
            co_return std::move(connection);
        }
        const auto error = failure.value();
        if (interrupted(error) || retry_accept(error))
        {
            continue;
        }
        accept_attempts_ = 0;
        if (would_block(error))
        {
            if (auto reason = co_await net::socket_wait{*context_, fd_, false})
            {
                co_return result_access::fail<with_result, stream>(reason, "TCP accept");
            }
        }
        else if (accept_resource_pressure(error))
        {
            accept_wait wait(accept_backoff_);
            co_await with_cancellation(
                wait.source.token(),
                [io = context_, resource_backoff]() -> task<void> { co_await io->sleep_for(resource_backoff); }
            );
        }
        else
        {
            co_return result_access::fail<with_result, stream>(failure, "accept");
        }
    }
}

endpoint listener::local_endpoint() const
{
    check_operation(*context_, fd_);
    net::socket_address address;
    if (::getsockname(fd_, address.data(), &address.length) < 0)
    {
        socket_error("getsockname");
    }
    return net::socket_endpoint<endpoint>(address.data(), address.length);
}

void listener::close() noexcept
{
    if (fd_ != invalid_socket)
    {
        if (accept_backoff_)
        {
            accept_backoff_->request_cancellation();
        }
        socket_completion_access::close(*context_, std::exchange(fd_, invalid_socket));
    }
}

namespace
{
template <bool with_result>
task<result_access::value<with_result, stream>> connect_stream(endpoint destination, connect_options transport)
{
    stream socket(this_context());
    if constexpr (with_result)
    {
        auto connected = co_await socket.connect(as_result, std::move(destination), std::move(transport));
        if (!connected)
        {
            co_return result<stream>::failure(connected.error());
        }
    }
    else
    {
        co_await socket.connect(std::move(destination), std::move(transport));
    }
    co_return std::move(socket);
}
} // namespace

task<stream> connect(endpoint destination, client_options options)
{
    co_return co_await net::client_operation(
        options,
        connect_stream<false>(std::move(destination), std::move(options.transport))
    );
}

task<result<stream>> connect(as_result_t, endpoint destination, client_options options)
{
    co_return co_await net::client_operation(
        options,
        connect_stream<true>(std::move(destination), std::move(options.transport))
    );
}

struct exchange_access
{
    static task<std::vector<std::byte>> run(
        endpoint peer,
        std::vector<std::byte> request,
        std::size_t reply_size,
        client_options options
    );
};

task<std::vector<std::byte>> async_exchange(
    endpoint peer,
    std::span<const std::byte> request,
    std::size_t reply_size,
    client_options options
)
{
    return exchange_access::run(
        std::move(peer),
        std::vector<std::byte>(request.begin(), request.end()),
        reply_size,
        std::move(options)
    );
}

task<std::vector<std::byte>> exchange_access::run(
    endpoint peer,
    std::vector<std::byte> request,
    std::size_t reply_size,
    client_options options
)
{
    std::vector<std::byte> first_write;
    if (options.transport.socket.fast_open)
    {
        first_write.swap(request);
    }
    auto dial = [&]() -> task<stream>
    {
        stream client(this_context());
        co_await client.connect_impl<false>(std::move(peer), std::move(options.transport), first_write);
        co_return std::move(client);
    };
    auto connection = dial();
    auto work = net::exchange_bytes(
        std::move(connection),
        std::move(request),
        reply_size,
        options.max_reply_size.value_or(std::size_t{1024} * 1024)
    );
    co_return co_await net::client_operation(options, std::move(work));
}

std::vector<std::byte> exchange(
    endpoint peer,
    std::span<const std::byte> request,
    std::size_t reply_size,
    blocking_options wait,
    client_options options
)
{
    net::require_fresh_context(options);
    return blocking_call(
        [&] { return async_exchange(std::move(peer), request, reply_size, std::move(options)); },
        std::move(wait)
    );
}

task<void> stream::read_exact(std::span<std::byte> buffer)
{
    while (!buffer.empty())
    {
        const auto size = co_await read_some(buffer);
        if (!size)
        {
            throw std::system_error(
                std::make_error_code(std::errc::connection_reset),
                "EOF before read_exact completed"
            );
        }
        buffer = buffer.subspan(size);
    }
}

task<std::vector<std::byte>> stream::read_exact(std::size_t size, std::size_t maximum)
{
    if (size > maximum)
    {
        throw std::length_error("read_exact exceeds maximum");
    }
    std::vector<std::byte> buffer(size);
    co_await read_exact(std::span<std::byte>(buffer));
    co_return buffer;
}

task<void> stream::shutdown_write()
{
    check_operation(*context_, fd_);
#if defined(_WIN32)
    constexpr int send_side = SD_SEND;
#else
    constexpr int send_side = SHUT_WR;
#endif
    int result;
    do
    {
        result = ::shutdown(fd_, send_side);
    } while (result < 0 && interrupted(last_socket_error()));
    if (result < 0)
    {
        socket_error("shutdown(send)");
    }
    co_return;
}

static_assert(byte_stream<stream>);
} // namespace pace::tcp
