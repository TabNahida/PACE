#if defined(__APPLE__)
// Apple's switch for the RFC 3542 IPv6 socket API (IPV6_RECVPKTINFO, IPV6_TCLASS); the name is Apple's.
#define __APPLE_USE_RFC_3542 // NOLINT(bugprone-reserved-identifier, readability-identifier-naming)
#endif
#include <pace/net/udp.hpp>
#include "net/adopt_socket.hpp"
#include "net/client_operation.hpp"
#include "net/ip_options.hpp"
#include "net/socket_address.hpp"
#include "net/socket_ops.hpp"
#include "net/socket_result.hpp"
#include "net/tcp_options.hpp"
#include "net/udp_batch.hpp"
#include "net/udp_message.hpp"
#include "runtime/owned_wait.hpp"
#include "runtime/reactor_signal.hpp"
#include "runtime/resource_limits.hpp"
#include "runtime/socket_io.hpp"

#if defined(_WIN32)
#include <mstcpip.h>
#endif
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

namespace pace::udp
{
using namespace message_io;

namespace
{
struct notify_senders
{
    const std::unique_ptr<pace::detail::reactor_signal>& signal;

    explicit notify_senders(const std::unique_ptr<pace::detail::reactor_signal>& signal)
        : signal(signal)
    {
    }

    notify_senders(const notify_senders&) = delete;
    notify_senders& operator=(const notify_senders&) = delete;

    ~notify_senders()
    {
        if (signal)
        {
            signal->notify();
        }
    }
};

using net::close_socket;
using net::interrupted;
using net::last_socket_error;
using net::socket_error_code;
using net::socket_length;
using net::would_block;

[[noreturn]] void fail(const char* operation)
{
    net::throw_socket_error(operation);
}

void check(io_context& context, native_socket_type fd, bool asynchronous = false)
{
    if (auto error = net::socket_state(context, fd, asynchronous))
    {
        throw std::system_error(error);
    }
}

// Keep the full receive window until the socket reports truncation and the exchange accepts the sender.
// A queued small reply would otherwise retain the default 64 KiB. Avoid a second allocation for close fits.
void finish_owned_payload(std::vector<std::byte>& data, std::size_t size, const io_context& io)
{
    data.resize(size);
    if (data.capacity() < 4096 || size > data.capacity() / 4)
    {
        return;
    }
    const auto divisor = pace::detail::limits_for(io.profile()).udp_compact_divisor;
    if (divisor && size <= data.capacity() / divisor)
    {
        data.shrink_to_fit();
    }
}

#if defined(_WIN32)
// Windows reports an ICMP port unreachable for an earlier send as WSAECONNRESET (or WSAENETRESET for
// TTL expiry) on the next receive. One datagram socket serves many peers, so one departed peer must
// not fail it. Best effort: older stacks without these controls keep their behavior.
void ignore_peer_resets(native_socket_type fd)
{
    BOOL report = FALSE;
    DWORD returned = 0;
    (void)::WSAIoctl(fd, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &returned, nullptr, nullptr);
#if defined(SIO_UDP_NETRESET)
    (void)::WSAIoctl(fd, SIO_UDP_NETRESET, &report, sizeof(report), nullptr, 0, &returned, nullptr, nullptr);
#endif
}
#endif

native_socket_type create_socket(address_family family, std::optional<bool> dont_fragment = {})
{
    initialize_sockets();
#if defined(_WIN32)
    const auto fd = create_windows_socket(net::native_address_family(family), SOCK_DGRAM, IPPROTO_UDP);
#elif defined(__linux__)
    const auto fd =
        ::socket(net::native_address_family(family), SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
#else
    const auto fd = ::socket(net::native_address_family(family), SOCK_DGRAM, IPPROTO_UDP);
#endif
    if (fd == invalid_socket)
    {
        fail("UDP socket");
    }
    try
    {
#if !defined(__linux__)
        net::configure_socket(fd);
#endif
#if defined(_WIN32)
        ignore_peer_resets(fd);
#endif
        if (dont_fragment)
        {
            net::set_dont_fragment(fd, family, *dont_fragment);
        }
        if (family == address_family::ipv6)
        {
            const int yes = 1;
            if (::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&yes), sizeof(yes)) != 0)
            {
                fail("UDP IPV6_V6ONLY");
            }
        }
    }
    catch (...)
    {
        close_socket(fd);
        throw;
    }
    return fd;
}

int receive_one(native_socket_type fd, net::socket_address& sender, std::span<std::byte> buffer, bool& truncated)
{
    int count;
#if defined(_WIN32)
    count = ::recvfrom(
        fd,
        reinterpret_cast<char*>(buffer.data()),
        static_cast<int>(buffer.size()),
        0,
        sender.data(),
        &sender.length
    );
    if (count < 0 && last_socket_error() == WSAEMSGSIZE)
    {
        count = static_cast<int>(buffer.size());
        truncated = true;
    }
#else
    iovec vector{buffer.data(), buffer.size()};
    msghdr message{};
    message.msg_name = sender.data();
    message.msg_namelen = sender.length;
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    count = static_cast<int>(::recvmsg(fd, &message, 0));
    sender.length = message.msg_namelen;
    truncated = (message.msg_flags & MSG_TRUNC) != 0;
#endif
    return count;
}
} // namespace

socket::socket(io_context& context)
    : socket(context, address_family::unspecified)
{
}

socket::socket(io_context& context, address_family family)
    : context_(&context)
    , fd_(create_socket(family == address_family::unspecified ? address_family::ipv4 : family))
    , family_(family == address_family::unspecified ? address_family::ipv4 : family)
    , automatic_family_(family == address_family::unspecified)
{
}

socket::socket(io_context& context, endpoint local, bind_options options)
    : socket(context)
{
    bind(std::move(local), options);
}

socket::socket(io_context& context, native_socket_type fd, address_family family, bool ipv6_only) noexcept
    : context_(&context)
    , fd_(fd)
    , family_(family)
    , automatic_family_(false)
    , family_selected_(true)
    , ipv6_only_(ipv6_only)
{
}

socket socket::adopt(io_context& context, native_socket_type fd)
{
    const auto family = net::inspect_socket(fd, SOCK_DGRAM);
    const bool only = family == address_family::ipv4 || net::socket_option(fd, IPPROTO_IPV6, IPV6_V6ONLY) != 0;
    const bool coalescing = receive_coalescing_enabled(fd);
    net::configure_socket(fd);
#if defined(_WIN32)
    ignore_peer_resets(fd);
#endif
    socket result(context, fd, family, only);
    result.adopted_ = true;
    result.coalescing_ = coalescing;
    return result;
}

socket::~socket()
{
    close();
}

socket::socket(socket&& other) noexcept
    : context_(other.context_)
    , fd_(std::exchange(other.fd_, invalid_socket))
    , adopted_(other.adopted_)
    , senders_(std::move(other.senders_))
    , coalescing_(other.coalescing_)
    , prefetch_reads_(other.prefetch_reads_)
    , dont_fragment_(other.dont_fragment_)
    , family_(other.family_)
    , automatic_family_(other.automatic_family_)
    , family_selected_(other.family_selected_)
    , ipv6_only_(other.ipv6_only_)
{
}

socket& socket::operator=(socket&& other) noexcept
{
    if (this != &other)
    {
        close();
        context_ = other.context_;
        fd_ = std::exchange(other.fd_, invalid_socket);
        adopted_ = other.adopted_;
        senders_ = std::move(other.senders_);
        coalescing_ = other.coalescing_;
        prefetch_reads_ = other.prefetch_reads_;
        dont_fragment_ = other.dont_fragment_;
        family_ = other.family_;
        automatic_family_ = other.automatic_family_;
        family_selected_ = other.family_selected_;
        ipv6_only_ = other.ipv6_only_;
    }
    return *this;
}

void socket::select_family(address_family family)
{
    if (family == family_)
    {
        return;
    }
    if (!automatic_family_ || family_selected_ || sending_ || receiving_)
    {
        throw std::system_error(std::make_error_code(std::errc::address_family_not_supported), "UDP socket family");
    }
    const auto replacement = create_socket(family, dont_fragment_);
    context_->release_socket(fd_);
    close_socket(std::exchange(fd_, replacement));
    family_ = family;
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): public API; the by-value signature is kept for ABI stability
void socket::bind(endpoint local, bind_options options)
{
    check(*context_, fd_);
    if (sending_ || receiving_)
    {
        throw std::logic_error("UDP bind requires an idle socket");
    }
    const auto value = net::parse_socket_address(local.address, local.port, local.family, local.scope_id);
    if (value.family() == address_family::ipv4 && !options.ipv6_only)
    {
        throw std::invalid_argument("dual-stack UDP bind requires an IPv6 endpoint");
    }
    select_family(value.family());
    if (family_ == address_family::ipv6)
    {
        const int only = options.ipv6_only ? 1 : 0;
        if (::setsockopt(fd_, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&only), sizeof(only)) != 0)
        {
            fail("UDP IPV6_V6ONLY");
        }
        ipv6_only_ = options.ipv6_only;
    }
    net::reject_tcp_only_options(options.socket);
    net::apply_ip_options(fd_, family_, options.socket);
#if !defined(SO_BINDTODEVICE)
    // Apple and Winsock select the outgoing interface separately for mapped IPv4 traffic.
    if (!options.ipv6_only && options.socket.interface_index)
    {
        try
        {
            net::bind_interface(fd_, address_family::ipv4, *options.socket.interface_index);
        }
        catch (...)
        {
            // Never return a usable dual-stack socket with only one family pinned.
            close();
            throw;
        }
    }
#endif
    const auto policy = options.socket.dont_fragment ? options.socket.dont_fragment : dont_fragment_;
    if (policy)
    {
        set_dont_fragment(*policy);
    }
    if (options.packet_info)
    {
        enable_packet_info(fd_, family_);
    }
    if (options.socket.transparent)
    {
        enable_transparent_udp(fd_, family_);
    }
    if (options.coalesce)
    {
        enable_coalescing(fd_);
        coalescing_ = true;
    }
    if (::bind(fd_, value.data(), value.length) != 0)
    {
        fail("UDP bind");
    }
    family_selected_ = true;
}

endpoint socket::local_endpoint() const
{
    check(*context_, fd_);
    net::socket_address local;
    if (::getsockname(fd_, local.data(), &local.length) != 0)
    {
        fail("UDP getsockname");
    }
    return net::socket_endpoint<endpoint>(local.data(), local.length);
}

void socket::set_dont_fragment(bool enabled)
{
    check(*context_, fd_);
    if (family_ == address_family::ipv6 && !ipv6_only_)
    {
        // IPv4-mapped traffic can have a separate kernel policy on the same descriptor.
        const auto v4 = net::ipv4_fragmentation(enabled);
        const auto previous = net::socket_option(fd_, IPPROTO_IP, v4.name);
        net::set_native_option(fd_, IPPROTO_IP, v4.name, v4.value, v4.label);
        try
        {
            net::set_dont_fragment(fd_, address_family::ipv6, enabled);
        }
        catch (...)
        {
            net::set_native_option(fd_, IPPROTO_IP, v4.name, previous, v4.label);
            throw;
        }
    }
    else
    {
        net::set_dont_fragment(fd_, family_, enabled);
    }
    dont_fragment_ = enabled;
}

void socket::set_broadcast(bool enabled)
{
    check(*context_, fd_);
    if (family_ != address_family::ipv4)
    {
        throw std::system_error(
            std::make_error_code(std::errc::operation_not_supported),
            "IPv6 does not support broadcast"
        );
    }
    const int value = enabled ? 1 : 0;
    if (::setsockopt(fd_, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&value), sizeof(value)) != 0)
    {
        fail("UDP SO_BROADCAST");
    }
    family_selected_ = true;
}

task<std::size_t> socket::send_to(std::span<const std::byte> bytes, endpoint destination)
{
    return send_impl<false>(bytes, std::move(destination), nullptr);
}

task<std::size_t> socket::send_to(std::span<const std::byte> bytes, endpoint destination, packet_info info)
{
    co_return co_await send_impl<false>(bytes, std::move(destination), &info);
}

task<result<std::size_t>> socket::send_to(as_result_t, std::span<const std::byte> bytes, endpoint destination)
{
    return send_impl<true>(bytes, std::move(destination), nullptr);
}

task<result<std::size_t>> socket::send_to(
    as_result_t,
    std::span<const std::byte> bytes,
    endpoint destination,
    packet_info info
)
{
    co_return co_await send_impl<true>(bytes, std::move(destination), &info);
}

void send_access::share(socket& port)
{
    if (!port.senders_)
    {
        port.senders_ = std::make_unique<pace::detail::reactor_signal>(*port.context_);
    }
}

task<std::size_t> send_access::send(
    socket& port,
    std::span<const std::byte> bytes,
    endpoint destination,
    const packet_info* info,
    send_access::check check
)
{
    return port.send_impl<false>(bytes, std::move(destination), info, check);
}

task<std::error_code> socket::wait_for_send()
{
    while (sending_)
    {
        if (auto error = net::socket_state(*context_, fd_, true))
        {
            co_return error;
        }
        try
        {
            co_await senders_->wait();
        }
        catch (const std::system_error& e)
        {
            co_return e.code();
        }
    }
    co_return net::socket_state(*context_, fd_, true);
}

template <bool with_result>
task<result_access::value<with_result, std::size_t>> socket::send_impl(
    std::span<const std::byte> bytes,
    endpoint destination,
    const packet_info* info,
    send_access::check check
)
{
    if (auto error = net::socket_state(*context_, fd_, true))
    {
        co_return result_access::fail<with_result, std::size_t>(error, "UDP send_to");
    }

    if (bytes.size() > 65507)
    {
        co_return result_access::fail<with_result, std::size_t>(
            std::make_error_code(std::errc::message_size),
            "UDP sendto"
        );
    }
    if (senders_ && sending_)
    {
        if (auto error = co_await wait_for_send())
        {
            co_return result_access::fail<with_result, std::size_t>(error, "UDP send_to");
        }
    }
    auto target =
        net::parse_socket_address(destination.address, destination.port, destination.family, destination.scope_id);
    if (family_ == address_family::ipv6 && !ipv6_only_ && target.family() == address_family::ipv4)
    {
        target = net::map_ipv4_address(target);
    }
    select_family(target.family());
    if constexpr (with_result)
    {
        if (sending_)
        {
            co_return result_access::fail<with_result, std::size_t>(
                std::make_error_code(std::errc::operation_in_progress),
                "UDP send_to"
            );
        }
    }
    const notify_senders wake{senders_};
    net::pending_operation guard(sending_, "another UDP operation is pending in this direction");
    family_selected_ = true;
    message_buffer message;
    if (info)
    {
        encode_control(message.control, *info, target.family());
    }
    void* payload = bytes.empty() ? static_cast<void*>(&message.empty) : const_cast<std::byte*>(bytes.data());
    for (;;)
    {
        if (auto error = net::socket_state(*context_, fd_, true))
        {
            co_return result_access::fail<with_result, std::size_t>(error, "UDP send_to");
        }
        if (!check.allowed())
        {
            co_return send_access::check::rejected;
        }
        message.prepare(target, payload, bytes.size(), false);
        socket_io_result completion{.supported = false};
#if defined(__linux__) || defined(_WIN32)
        if (socket_completion_access::enabled(*context_, adopted_))
        {
            completion = co_await socket_io{
                .context = *context_,
                .fd = fd_,
                .opcode = socket_opcode::send_message,
#if defined(_WIN32)
                .data = info ? static_cast<void*>(&message.header) : payload,
                .size = static_cast<unsigned>(bytes.size()),
                .address = target.data(),
                .address_size = target.length,
                .send_message = info ? send_extension(fd_) : nullptr
#else
                .data = &message.header,
                // A full send buffer completes with EAGAIN instead of a wait inside io_uring, so that `check` runs
                // again before the retry: a QUIC packet must not leave after its congestion window has shrunk.
                .flags = MSG_DONTWAIT
#endif
            };
        }
#endif
        int count = -1;
        if (completion.supported)
        {
            if (!completion.error)
            {
                count = static_cast<int>(completion.value);
            }
        }
        else
        {
            count = info ? send_message(fd_, message.header)
                         : static_cast<int>(::sendto(
                               fd_,
                               static_cast<const char*>(payload),
                               static_cast<int>(bytes.size()),
                               0,
                               target.data(),
                               target.length
                           ));
            if (count < 0)
            {
                completion.error = socket_error_code(last_socket_error());
            }
        }
        if (count >= 0)
        {
            if (static_cast<std::size_t>(count) != bytes.size())
            {
                co_return result_access::fail<with_result, std::size_t>(
                    std::make_error_code(std::errc::message_size),
                    "UDP sendto"
                );
            }
            co_return static_cast<std::size_t>(count);
        }
        const int error = completion.error.value();
        if (interrupted(error))
        {
            continue;
        }
        if (!would_block(error))
        {
            co_return result_access::fail<with_result, std::size_t>(completion.error, "UDP sendto");
        }
        if (check.defer)
        {
            check.defer(check.state);
        }
        if (auto reason = co_await net::socket_wait{*context_, fd_, true})
        {
            co_return result_access::fail<with_result, std::size_t>(reason, "UDP send_to");
        }
    }
}

task<datagram> socket::receive_from(std::span<std::byte> buffer)
{
    return receive_impl<false>(buffer, nullptr);
}

task<datagram> socket::receive_from(std::span<std::byte> buffer, packet_info& info)
{
    return receive_impl<false>(buffer, &info);
}

task<result<datagram>> socket::receive_from(as_result_t, std::span<std::byte> buffer)
{
    return receive_impl<true>(buffer, nullptr);
}

task<result<datagram>> socket::receive_from(as_result_t, std::span<std::byte> buffer, packet_info& info)
{
    return receive_impl<true>(buffer, &info);
}

// Default owned reads can share a single spare per worker. The operation owns it during a
// completion-based receive. A readiness wait has no outstanding kernel access and can give it back.
struct owned_receive
{
    static constexpr std::size_t window = 65536;
    static inline thread_local std::vector<std::byte> spare;
    std::vector<std::byte> data;
    bool pooled;

    owned_receive(std::size_t capacity, const io_context& io)
        : pooled(capacity == window && pace::detail::limits_for(io.profile()).reuse_udp_window)
    {
        if (!pooled)
        {
            data.resize(capacity);
        }
    }

    task<datagram> read(socket& port)
    {
        return pooled ? port.receive_impl<false>(this, nullptr) : port.receive_from(data);
    }

    std::span<std::byte> acquire()
    {
        if (data.empty())
        {
            data = std::move(spare);
            data.resize(window);
        }
        return data;
    }

    void park() noexcept
    {
        spare = std::move(data);
    }

    packet finish(datagram received, const io_context& io)
    {
        if (pooled && received.size <= window / 4)
        {
            const auto payload = std::span(data).first(received.size);
            packet result{{payload.begin(), payload.end()}, std::move(received.sender), received.truncated};
            park();
            return result;
        }
        finish_owned_payload(data, received.size, io);
        return {std::move(data), std::move(received.sender), received.truncated};
    }
};

template <bool with_result, class Buffer>
task<result_access::value<with_result, datagram>> socket::receive_impl(Buffer storage, packet_info* info)
{
    if (auto error = net::socket_state(*context_, fd_, true))
    {
        co_return result_access::fail<with_result, datagram>(error, "UDP receive_from");
    }

    if (coalescing_ && !info)
    {
        throw std::logic_error("UDP coalescing requires receive_from with packet_info");
    }
    if constexpr (with_result)
    {
        if (receiving_)
        {
            co_return result_access::fail<with_result, datagram>(
                std::make_error_code(std::errc::operation_in_progress),
                "UDP receive_from"
            );
        }
    }
    net::pending_operation guard(receiving_, "another UDP operation is pending in this direction");
    constexpr bool pooled = std::is_same_v<Buffer, owned_receive*>;
    std::span<std::byte> buffer;
    if constexpr (!pooled)
    {
        buffer = storage;
        if (buffer.empty())
        {
            throw std::invalid_argument("UDP receive buffer must not be empty");
        }
    }
    family_selected_ = true;
    for (;;)
    {
        if (auto error = net::socket_state(*context_, fd_, true))
        {
            co_return result_access::fail<with_result, datagram>(error, "UDP receive_from");
        }
        if constexpr (pooled)
        {
            buffer = storage->acquire();
        }
        net::socket_address sender;
        bool truncated = false;
        const auto capacity = std::min<std::size_t>(buffer.size(), INT_MAX);
        message_buffer message;
        message.prepare(sender, buffer.data(), capacity, info != nullptr);
        socket_io_result completion{.supported = false};
#if defined(__linux__) || defined(_WIN32)
        if (socket_completion_access::enabled(*context_, adopted_))
        {
            completion = co_await socket_io{
                .context = *context_,
                .fd = fd_,
                .opcode = socket_opcode::receive_message,
#if defined(_WIN32)
                .data = info ? static_cast<void*>(&message.header) : buffer.data(),
                .size = static_cast<unsigned>(capacity),
                .address = sender.data(),
                .received_address_size = &sender.length,
                .truncated = &truncated,
                .receive_message = info ? receive_extension(fd_) : nullptr,
#else
                .data = &message.header,
#endif
                .prefetch = prefetch_reads_
            };
        }
#endif
        int count = -1;
        if (completion.supported)
        {
            if (!completion.error)
            {
                count = static_cast<int>(completion.value);
#if defined(_WIN32)
                if (info)
#endif
                {
                    message.decode(sender, truncated, info);
                }
            }
        }
        else
        {
            if (info)
            {
                count = receive_message(fd_, message.header, capacity);
                if (count >= 0)
                {
                    message.decode(sender, truncated, info);
                }
            }
            else
            {
                count = receive_one(fd_, sender, buffer.first(capacity), truncated);
            }
            if (count < 0)
            {
                completion.error = socket_error_code(last_socket_error());
            }
        }
        if (count >= 0)
        {
            co_return datagram{
                std::min(static_cast<std::size_t>(count), capacity),
                net::socket_endpoint<endpoint>(sender.data(), sender.length),
                truncated
            };
        }
        const int error = completion.error.value();
        if (interrupted(error))
        {
            continue;
        }
        if (!would_block(error))
        {
            co_return result_access::fail<with_result, datagram>(completion.error, "UDP receive");
        }
        if constexpr (pooled)
        {
            buffer = {};
            storage->park();
        }
        if (auto reason = co_await net::socket_wait{*context_, fd_, false})
        {
            co_return result_access::fail<with_result, datagram>(reason, "UDP receive_from");
        }
    }
}

task<std::size_t> socket::send_batch(std::span<const outgoing_datagram> messages)
{
    check(*context_, fd_, true);
    if (sending_)
    {
        throw std::logic_error("another UDP operation is pending in this direction");
    }
    if (messages.empty())
    {
        co_return 0;
    }
    constexpr std::size_t limit = 32;
    messages = messages.first(std::min(limit, messages.size()));
    std::array<net::socket_address, limit> targets{};
#if defined(__linux__)
    std::array<mmsghdr, limit> native{};
    std::array<iovec, limit> vectors{};
#endif
    for (std::size_t i = 0; i < messages.size(); ++i)
    {
        const auto& [bytes, peer] = messages[i];
        if (bytes.size() > 65507)
        {
            throw std::system_error(std::make_error_code(std::errc::message_size));
        }
        auto& target = targets[i];
        target = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
        if (family_ == address_family::ipv6 && !ipv6_only_ && target.family() == address_family::ipv4)
        {
            target = net::map_ipv4_address(target);
        }
        if (target.family() != targets[0].family())
        {
            throw std::invalid_argument("UDP send_batch requires one address family");
        }
#if defined(__linux__)
        vectors[i] = {const_cast<std::byte*>(bytes.data()), bytes.size()};
        auto& header = native[i].msg_hdr;
        header.msg_name = target.data();
        header.msg_namelen = target.length;
        header.msg_iov = &vectors[i];
        header.msg_iovlen = 1;
#endif
    }
    if (senders_ && sending_)
    {
        if (auto error = co_await wait_for_send())
        {
            throw std::system_error(error, "UDP send_batch");
        }
    }
    select_family(targets[0].family());
    const notify_senders wake{senders_};
    net::pending_operation guard(sending_, "another UDP operation is pending in this direction");
    family_selected_ = true;
    for (;;)
    {
        check(*context_, fd_, true);
#if defined(__linux__)
        const auto count = ::sendmmsg(fd_, native.data(), static_cast<unsigned>(messages.size()), 0);
        if (count > 0)
        {
            co_return static_cast<std::size_t>(count);
        }
#else
        std::size_t count = 0;
        for (; count < messages.size(); ++count)
        {
            const auto bytes = messages[count].bytes;
            if (::sendto(
                    fd_,
                    bytes.empty() ? "" : reinterpret_cast<const char*>(bytes.data()),
                    static_cast<int>(bytes.size()),
                    0,
                    targets[count].data(),
                    targets[count].length
                )
                < 0)
            {
                break;
            }
        }
        if (count)
        {
            co_return count;
        }
#endif
        const auto error = last_socket_error();
        if (interrupted(error))
        {
            continue;
        }
        if (!would_block(error))
        {
            throw std::system_error(socket_error_code(error), "UDP send_batch");
        }
        co_await owned_wait(context_->wait_writable(fd_));
    }
}

task<std::size_t> socket::receive_batch(std::span<incoming_datagram> messages)
{
    check(*context_, fd_, true);
    net::pending_operation guard(receiving_, "another UDP operation is pending in this direction");
    if (coalescing_)
    {
        throw std::logic_error("UDP coalescing requires receive_from with packet_info");
    }
    if (messages.empty())
    {
        co_return 0;
    }
    constexpr std::size_t limit = 32;
    messages = messages.first(std::min(limit, messages.size()));
    std::array<net::socket_address, limit> senders{};
#if defined(__linux__)
    std::array<mmsghdr, limit> native{};
    std::array<iovec, limit> vectors{};
#endif
    if (std::any_of(messages.begin(), messages.end(), [](const auto& message) { return message.buffer.empty(); }))
    {
        throw std::invalid_argument("UDP receive_batch buffers must not be empty");
    }
#if defined(__linux__)
    for (std::size_t i = 0; i < messages.size(); ++i)
    {
        const auto buffer = messages[i].buffer;
        vectors[i] = {buffer.data(), std::min<std::size_t>(buffer.size(), INT_MAX)};
        auto& header = native[i].msg_hdr;
        header.msg_name = senders[i].data();
        header.msg_namelen = senders[i].length;
        header.msg_iov = &vectors[i];
        header.msg_iovlen = 1;
    }
#endif
    family_selected_ = true;
    for (;;)
    {
        check(*context_, fd_, true);
#if defined(__linux__)
        const int received =
            ::recvmmsg(fd_, native.data(), static_cast<unsigned>(messages.size()), MSG_DONTWAIT, nullptr);
        const std::size_t count = received > 0 ? static_cast<std::size_t>(received) : 0;
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& header = native[i].msg_hdr;
            messages[i].received = {
                native[i].msg_len,
                net::socket_endpoint<endpoint>(senders[i].data(), header.msg_namelen),
                (header.msg_flags & MSG_TRUNC) != 0
            };
        }
#else
        std::size_t count = 0;
        for (; count < messages.size(); ++count)
        {
            bool truncated = false;
            auto buffer = messages[count].buffer;
            auto& sender = senders[count];
            const int size =
                receive_one(fd_, sender, buffer.first(std::min<std::size_t>(buffer.size(), INT_MAX)), truncated);
            if (size < 0)
            {
                break;
            }
            messages[count].received = {
                static_cast<std::size_t>(size),
                net::socket_endpoint<endpoint>(sender.data(), sender.length),
                truncated
            };
        }
#endif
        if (count > 0)
        {
            co_return count;
        }
        const auto error = last_socket_error();
        if (interrupted(error))
        {
            continue;
        }
        if (!would_block(error))
        {
            throw std::system_error(socket_error_code(error), "UDP receive_batch");
        }
        co_await owned_wait(context_->wait_readable(fd_));
    }
}

#if defined(__linux__)
batch_mode batch_access::mode()
{
    if (const char* value = std::getenv("PACE_QUIC_UDP"))
    {
        if (std::string_view(value) == "single")
        {
            return batch_mode::single;
        }
        if (std::string_view(value) == "mmsg")
        {
            return batch_mode::mmsg;
        }
    }
    return batch_mode::offload;
}

bool batch_access::enable_ring_receives(socket& port)
{
    const char* mode = std::getenv("PACE_URING_MODE");
    port.prefetch_reads_ =
        mode && std::string_view(mode) == "multishot" && port.context().backend() == io_backend::io_uring;
    return port.prefetch_reads_;
}

bool batch_access::enable_gro(socket& port)
{
    if (mode() != batch_mode::offload)
    {
        return false;
    }
    try
    {
        enable_coalescing(port.fd_);
        port.coalescing_ = true;
        return true;
    }
    catch (const std::system_error& error)
    {
        if (error.code() == std::errc::no_protocol_option || error.code() == std::errc::operation_not_supported
            || error.code() == std::errc::invalid_argument || error.code() == std::errc::permission_denied)
        {
            return false;
        }
        throw;
    }
}

task<void> batch_access::wait_readable(socket& port)
{
    check(*port.context_, port.fd_, true);
    net::pending_operation guard(port.receiving_, "another UDP operation is pending in this direction");
    // A batch consumes data via recvmmsg. Poll through the existing socket
    // operation so completion backends can track it without a second fd watch.
    if (socket_completion_access::enabled(*port.context_, port.adopted_))
    {
        const auto ready =
            co_await socket_io{.context = *port.context_, .fd = port.fd_, .opcode = socket_opcode::poll_read};
        if (ready.error)
        {
            throw std::system_error(ready.error, "UDP wait_readable");
        }
        if (ready.supported)
        {
            co_return;
        }
    }
    co_await owned_wait(port.context_->wait_readable(port.fd_));
}

receive_batch::receive_batch(std::span<batch_input> inputs)
    : slots(inputs.first(std::min(inputs.size(), native_batch_size)))
{
    for (std::size_t i = 0; i < slots.size(); ++i)
    {
        messages[i].prepare(peers[i], slots[i].storage.data(), slots[i].storage.size(), true);
        headers[i].msg_hdr = messages[i].header;
    }
}

namespace
{
// recvmmsg often returns consecutive packets from one peer. Keep the canonical text of one kernel
// address per worker. The key includes the address family, port and IPv6 scope.
const endpoint& batch_sender(const net::socket_address& peer)
{
    struct sender
    {
        net::socket_address address;
        endpoint value;
    };

    static thread_local std::optional<sender> last;
    if (!last || last->address.length != peer.length
        || std::memcmp(last->address.data(), peer.data(), peer.length) != 0)
    {
        auto value = net::socket_endpoint<endpoint>(peer.data(), peer.length);
        last.emplace(sender{peer, std::move(value)});
    }
    return last->value;
}
} // namespace

std::size_t batch_access::try_receive(socket& port, receive_batch& batch, bool local_address)
{
    check(*port.context_, port.fd_, true);
    net::pending_operation guard(port.receiving_, "another UDP operation is pending in this direction");
    // The policy falls back to receive_from, which also waits when the queue is empty.
    const auto count =
        ::recvmmsg(port.fd_, batch.headers.data(), static_cast<unsigned>(batch.slots.size()), MSG_DONTWAIT, nullptr);
    // Restore every kernel-written length before decoding any result, including when a control message is truncated.
    const auto received = count > 0 ? static_cast<std::size_t>(count) : 0;
    for (std::size_t i = 0; i < received; ++i)
    {
        auto& header = batch.headers[i].msg_hdr;
        auto& message = batch.messages[i];
        message.header = header;
        header.msg_namelen = sizeof(sockaddr_storage);
        header.msg_controllen = message.control.bytes.size();
    }
    for (std::size_t i = 0; i < received; ++i)
    {
        auto& slot = batch.slots[i];
        auto& peer = batch.peers[i];
        batch.messages[i].decode(peer, slot.received.truncated, &slot.info, local_address);
        slot.received.size = batch.headers[i].msg_len;
        slot.received.sender = batch_sender(peer);
    }
    return received;
}

namespace
{
std::string_view batch_source(const batch_output& packet) noexcept
{
    return packet.source ? std::string_view(packet.source->local_address) : std::string_view{};
}

// UDP_SEGMENT permits a short final datagram. A new route, ECN mark,
// larger payload, or kernel segment/size limit starts another message.
bool can_segment(const batch_output& first, const batch_output& next, std::size_t count) noexcept
{
    const auto length = next.bytes.size();
    const auto size = first.bytes.size();
    if (!first.segmentable || !next.segmentable || !length || length > size || size > max_gso_payload
        || count >= max_gso_segments || count * size + length > max_gso_payload || first.ect0 != next.ect0)
    {
        return false;
    }
    if (first.peer == next.peer && first.source == next.source)
    {
        return true;
    }
    return first.peer->port == next.peer->port && first.peer->family == next.peer->family
           && first.peer->scope_id == next.peer->scope_id && first.peer->address == next.peer->address
           && batch_source(first) == batch_source(next);
}
} // namespace

bool send_batch::append(const batch_output& packet, bool gso) noexcept
{
    auto* previous = messages_used_ ? &messages_[messages_used_ - 1] : nullptr;
    const bool extend =
        gso && previous && !short_tail_ && can_segment(previous->first, packet, count_ - previous->start);
    const bool contiguous = extend && storage_ && storage_ == packet.storage && tail_ == packet.bytes.data();
    if ((!extend && messages_used_ == messages_.size()) || (!contiguous && vectors_used_ == vectors_.size()))
    {
        return false;
    }
    if (!extend)
    {
        messages_[messages_used_++] = {packet, count_, count_, vectors_used_};
    }
    auto& current = messages_[messages_used_ - 1];
    if (contiguous)
    {
        vectors_[vectors_used_ - 1].iov_len += packet.bytes.size();
    }
    else
    {
        auto* bytes = packet.bytes.empty() ? &empty_ : const_cast<std::byte*>(packet.bytes.data());
        vectors_[vectors_used_++] = {bytes, packet.bytes.size()};
    }
    storage_ = packet.storage;
    tail_ = storage_ && !packet.bytes.empty() ? packet.bytes.data() + packet.bytes.size() : nullptr;
    short_tail_ = packet.bytes.size() != current.first.bytes.size();
    current.end = ++count_;
    return true;
}

std::size_t batch_access::segment_count(std::span<const batch_output> packets)
{
    if (packets.empty())
    {
        return 0;
    }
    const auto& first = packets.front();
    std::size_t count = 1;
    for (const auto& next : packets.subspan(1))
    {
        if (!can_segment(first, next, count))
        {
            break;
        }
        ++count;
        if (next.bytes.size() < first.bytes.size())
        {
            break;
        }
    }
    return count;
}

namespace
{
// Reuse the parsed address for a run of datagrams to one endpoint. Keep the IPv4 mapping
// decision in the key because a worker can send on IPv4 and dual-stack sockets in one turn.
const net::socket_address& batch_destination(const endpoint& peer, bool dual_stack)
{
    struct destination
    {
        endpoint peer;
        net::socket_address native;
        bool dual_stack;
    };

    static thread_local std::optional<destination> last;
    if (!last || last->dual_stack != dual_stack || last->peer.family != peer.family
        || last->peer.scope_id != peer.scope_id || last->peer.address != peer.address)
    {
        auto native = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
        if (dual_stack && native.family() == address_family::ipv4)
        {
            native = net::map_ipv4_address(native);
        }
        last.emplace(destination{peer, native, dual_stack});
    }
    else if (last->peer.port != peer.port)
    {
        // Several clients can share one host. Keep its parsed address and
        // IPv6 scope even while their destination ports alternate.
        const auto port = htons(peer.port);
        const auto offset = last->native.family() == address_family::ipv4 ? offsetof(sockaddr_in, sin_port)
                                                                          : offsetof(sockaddr_in6, sin6_port);
        std::memcpy(reinterpret_cast<std::byte*>(&last->native.storage) + offset, &port, sizeof(port));
        last->peer.port = peer.port;
    }
    return last->native;
}

// Across peers on a wildcard listener the outgoing source is often
// unchanged. Keep one encoding each for plain and segmented messages.
const control_buffer& batch_control(const batch_output& packet, bool segmented, address_family family)
{
    struct encoding
    {
        address_family family = address_family::unspecified;
        packet_info info;
        control_buffer control;
    };

    static thread_local std::array<encoding, 2> cached;
    auto& last = cached[segmented ? 1 : 0];
    const auto source = batch_source(packet);
    const auto segment = segmented ? static_cast<std::uint16_t>(packet.bytes.size()) : std::uint16_t{};
    if (last.family != family || last.info.segment_size != segment || last.info.ecn.has_value() != packet.ect0
        || last.info.local_address != source)
    {
        // Validate a replacement before publishing its key. A rejected
        // source must not make a subsequent lookup reuse stale controls.
        packet_info info;
        info.local_address = source;
        if (packet.ect0)
        {
            info.ecn = 2;
        }
        info.segment_size = segment;
        control_buffer control;
        encode_control(control, info, family);
        last.info = std::move(info);
        last.control = control;
        last.family = family;
    }
    return last.control;
}
} // namespace

std::size_t batch_access::try_send(socket& port, std::span<const batch_output> packets, bool gso)
{
    send_batch batch;
    for (const auto& packet : packets.first(std::min(packets.size(), max_gso_segments)))
    {
        if (!batch.append(packet, gso))
        {
            break;
        }
    }
    return try_send(port, batch);
}

std::size_t batch_access::try_send(socket& port, send_batch& batch)
{
    check(*port.context_, port.fd_, true);
    net::pending_operation guard(port.sending_, "another UDP operation is pending in this direction");
    const bool dual_stack = port.family_ == address_family::ipv6 && !port.ipv6_only_;
    const auto count = batch.messages_used_;
    if (!count)
    {
        return 0;
    }
    const auto& first = batch.messages_.front().first;
    if (batch.size() == 1 && !first.ect0 && !first.source)
    {
        const auto& target = batch_destination(*first.peer, dual_stack);
        return ::sendto(port.fd_, first.bytes.data(), first.bytes.size(), MSG_DONTWAIT, target.data(), target.length)
                       >= 0
                   ? 1
                   : 0;
    }

    struct destination
    {
        sockaddr_storage peer;
        alignas(control_header) decltype(control_buffer::bytes) control;
    };

    // Each submitted header owns the address and control prefixes it names.
    // The next group can change either cached value before sendmmsg runs.
    // NOLINTBEGIN(cppcoreguidelines-pro-type-member-init)
    std::array<destination, native_batch_size> destinations;
    std::array<mmsghdr, native_batch_size> headers;
    // NOLINTEND(cppcoreguidelines-pro-type-member-init)
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& group = batch.messages_[i];
        auto& dest = destinations[i];
        const auto& target = batch_destination(*group.first.peer, dual_stack);
        std::memcpy(&dest.peer, target.data(), target.length);
        headers[i] = {};
        auto& header = headers[i].msg_hdr;
        header.msg_name = &dest.peer;
        header.msg_namelen = target.length;
        const auto end = i + 1 < count ? batch.messages_[i + 1].vector : batch.vectors_used_;
        header.msg_iov = &batch.vectors_[group.vector];
        header.msg_iovlen = static_cast<decltype(header.msg_iovlen)>(end - group.vector);
        const bool segmented = group.end - group.start > 1;
        if (segmented || group.first.ect0 || group.first.source)
        {
            const auto& control = batch_control(group.first, segmented, target.family());
            if (control.used)
            {
                std::memcpy(dest.control.data(), control.bytes.data(), control.used);
                header.msg_control = dest.control.data();
                header.msg_controllen = static_cast<socklen_t>(control.used);
            }
        }
    }
    if (count == 1)
    {
        return ::sendmsg(port.fd_, &headers[0].msg_hdr, MSG_DONTWAIT) >= 0 ? batch.size() : 0;
    }
    const auto sent = ::sendmmsg(port.fd_, headers.data(), static_cast<unsigned>(count), MSG_DONTWAIT);
    return sent > 0 ? batch.messages_[static_cast<std::size_t>(sent) - 1].end : 0;
}
#endif

void socket::close() noexcept
{
    if (fd_ != invalid_socket)
    {
        socket_completion_access::close(*context_, std::exchange(fd_, invalid_socket));
    }
}

static task<packet> exchange_datagram(endpoint peer, std::vector<std::byte> request, std::size_t capacity)
{
    if (capacity == 0)
    {
        throw std::invalid_argument("UDP receive capacity must be positive");
    }
    if (capacity > 65536)
    {
        throw std::length_error("UDP receive capacity exceeds 64 KiB");
    }
    if (peer.port == 0)
    {
        throw std::invalid_argument("UDP peer port must be nonzero");
    }
    const auto native = net::parse_socket_address(peer.address, peer.port, peer.family, peer.scope_id);
    const auto expected = net::socket_endpoint<endpoint>(native.data(), native.length);
    auto& io = this_context();
    socket connection(io, native.family());
    co_await connection.send_to(request, peer);
    owned_receive data(capacity, io);
    unsigned skipped = 0;
    for (;;)
    {
        auto reply = co_await data.read(connection);
        if (reply.sender.address == expected.address && reply.sender.port == expected.port
            && reply.sender.family == expected.family && reply.sender.scope_id == expected.scope_id)
        {
            co_return data.finish(std::move(reply), io);
        }
        if (++skipped == 16)
        {
            skipped = 0;
            co_await io.yield();
        }
    }
}

// Out of line: GCC 16 cannot merge inline coroutine bodies reached from two named modules.
namespace
{
task<std::size_t> send_owned(socket& target, std::vector<std::byte> bytes, endpoint destination)
{
    co_return co_await target.send_to(bytes, std::move(destination));
}
} // namespace

task<std::size_t> socket::send(std::span<const std::byte> bytes, endpoint destination)
{
    return send_owned(*this, std::vector<std::byte>(bytes.begin(), bytes.end()), std::move(destination));
}

task<packet> socket::receive(std::size_t capacity)
{
    if (capacity == 0)
    {
        throw std::invalid_argument("UDP receive capacity must be positive");
    }
    if (capacity > 65536)
    {
        throw std::length_error("UDP receive capacity exceeds 64 KiB");
    }
    owned_receive storage(capacity, context());
    auto received = co_await storage.read(*this);
    co_return storage.finish(std::move(received), context());
}

namespace
{
task<packet> exchange_owned(endpoint peer, std::vector<std::byte> request, client_options options)
{
    auto work = exchange_datagram(std::move(peer), std::move(request), options.max_reply_size.value_or(65536));
    co_return co_await net::client_operation(options, std::move(work));
}
} // namespace

task<packet> async_exchange(endpoint peer, std::span<const std::byte> request, client_options options)
{
    return exchange_owned(std::move(peer), {request.begin(), request.end()}, std::move(options));
}

packet exchange(endpoint peer, std::span<const std::byte> request, blocking_options wait, client_options options)
{
    net::require_fresh_context(options);
    return blocking_call([&] { return async_exchange(std::move(peer), request, std::move(options)); }, std::move(wait));
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): every client call takes client_options by value
std::size_t send(endpoint peer, std::span<const std::byte> message, blocking_options wait, client_options options)
{
    net::require_fresh_context(options);
    return blocking_call(
        [&]() -> task<std::size_t>
        {
            auto socket = open();
            co_return co_await socket.send_to(message, std::move(peer));
        },
        std::move(wait)
    );
}
} // namespace pace::udp
