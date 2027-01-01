#include "poller_backend.hpp"
#include "runtime/profiling.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <stdexcept>

#if defined(__linux__)
#include "runtime/process_owner.hpp"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__) || defined(__FreeBSD__)
#include "runtime/descriptor_map.hpp"
#include "runtime/process_owner.hpp"

#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>
#elif defined(_WIN32)
#include <unordered_map>
#include <vector>
#else
#error "PACE supports Linux, macOS, Windows, and FreeBSD"
#endif

namespace pace
{
namespace
{
class native_poller final : public poller_backend
{
    struct implementation;
    std::unique_ptr<implementation> impl_;
    bool persistent_;

public:
    explicit native_poller(bool persistent);
    ~native_poller() override;
    void update(native_socket_type, bool, bool, std::uint64_t) override;
    void remove(native_socket_type) noexcept override;
#if defined(__linux__)
    void update_known(native_socket_type, bool, bool, std::uint64_t, poll_registration) override;
    void remove_known(native_socket_type, poll_registration) noexcept override;
#endif
#ifndef _WIN32
    void check_process() const override;
#endif
    std::size_t wait(std::span<poll_event>, poll_timeout) override;
    void wake() noexcept override;

    bool persistent() const noexcept override
    {
        return persistent_;
    }

    io_backend backend() const noexcept override
    {
#if defined(__linux__)
        return io_backend::epoll;
#elif defined(_WIN32)
        return io_backend::wsapoll;
#else
        return io_backend::kqueue;
#endif
    }
};

constexpr auto wake_token = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t max_batch = 256;

[[noreturn]] void fail(const char* operation)
{
#ifdef _WIN32
    throw std::system_error(::WSAGetLastError(), std::system_category(), operation);
#else
    throw std::system_error(errno, std::generic_category(), operation);
#endif
}
} // namespace

#if defined(__linux__)

struct native_poller::implementation
{
    int queue = -1;
    int notification = -1;
#if defined(SYS_epoll_pwait2) && __SIZEOF_LONG__ == 8
    bool precise_waits = true;
#endif
    // Registrations the reactor counts on, used to size a batch. The kernel drops one without notice when its
    // descriptor is closed; the reactor's record of the descriptor (poll_registration) keeps this in step.
    std::size_t subscriptions = 0;
    process_owner owner;

    implementation()
    {
        queue = ::epoll_create1(EPOLL_CLOEXEC);
        if (queue < 0)
        {
            fail("epoll_create1");
        }
        notification = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (notification < 0)
        {
            const int error = errno;
            ::close(queue);
            throw std::system_error(error, std::generic_category(), "eventfd");
        }
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u64 = wake_token;
        if (::epoll_ctl(queue, EPOLL_CTL_ADD, notification, &event) < 0)
        {
            const int error = errno;
            ::close(notification);
            ::close(queue);
            throw std::system_error(error, std::generic_category(), "epoll_ctl wakeup");
        }
    }

    implementation(const implementation&) = delete;
    implementation& operator=(const implementation&) = delete;

    ~implementation()
    {
        ::close(notification);
        ::close(queue);
    }
};

void native_poller::update(native_socket_type fd, bool readable, bool writable, std::uint64_t token)
{
    update_known(fd, readable, writable, token, poll_registration::unknown);
}

void native_poller::update_known(
    native_socket_type fd,
    bool readable,
    bool writable,
    std::uint64_t token,
    poll_registration known
)
{
    profiling::scope timing(profiling::stage::poller_update);
    if (token == wake_token)
    {
        throw std::invalid_argument("poller token UINT64_MAX is reserved");
    }
    check_process();
    if (!readable && !writable)
    {
        remove_known(fd, known);
        return;
    }
    epoll_event event{};
    event.events = persistent_ ? 0U : EPOLLONESHOT;
    if (readable)
    {
        event.events |= EPOLLIN | EPOLLRDHUP;
    }
    if (writable)
    {
        event.events |= EPOLLOUT;
    }
    event.data.u64 = token;
    // Start with the operation the caller's record predicts and fall back to the other one, so a record that the
    // kernel no longer matches (a descriptor closed and its number reused) repairs itself.
    const bool add_first = known == poll_registration::absent;
    if (::epoll_ctl(impl_->queue, add_first ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, fd, &event) == 0)
    {
        if (add_first)
        {
            ++impl_->subscriptions;
        }
        return;
    }
    if (errno != (add_first ? EEXIST : ENOENT))
    {
        fail(add_first ? "epoll_ctl add" : "epoll_ctl modify");
    }
    if (::epoll_ctl(impl_->queue, add_first ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &event) < 0)
    {
        fail(add_first ? "epoll_ctl modify" : "epoll_ctl add");
    }
    // Adding back a registration the caller still counts replaces the one the kernel dropped.
    if (known == poll_registration::unknown)
    {
        ++impl_->subscriptions;
    }
}

void native_poller::remove(native_socket_type fd) noexcept
{
    remove_known(fd, poll_registration::unknown);
}

void native_poller::remove_known(native_socket_type fd, poll_registration known) noexcept
{
    if (!impl_->owner.current())
    {
        return;
    }
    // A failed removal of a registration the caller counts means the kernel dropped it at close.
    const bool removed = ::epoll_ctl(impl_->queue, EPOLL_CTL_DEL, fd, nullptr) == 0;
    if ((removed || known == poll_registration::present) && impl_->subscriptions)
    {
        --impl_->subscriptions;
    }
}

std::size_t native_poller::wait(std::span<poll_event> output, poll_timeout delay)
{
    if (output.empty())
    {
        return 0;
    }
    check_process();
    // epoll_wait initializes every returned entry; only [0, count) is read.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): epoll_wait fills the entries it returns
    std::array<epoll_event, max_batch> events;
    auto capacity = std::min(output.size(), events.size());
    if (persistent_)
    {
        // Level-triggered descriptors still ready at delivery go back on the kernel ready list.
        // Returning part of the list rotates pending peers ahead of the sockets this turn services.
        capacity = std::min(capacity, std::max<std::size_t>(1, impl_->subscriptions / 2));
    }
    const auto wait_ready = [&]
    {
#if defined(SYS_epoll_pwait2) && __SIZEOF_LONG__ == 8
        // Older kernels and restricted containers can lack epoll_pwait2.
        // Keep ordinary zero, infinite and whole-millisecond polls unchanged.
        if (delay.rounding_ns && impl_->precise_waits)
        {
            const timespec duration{delay.seconds(), delay.nanoseconds()};
            const auto count = ::syscall(
                SYS_epoll_pwait2,
                impl_->queue,
                events.data(),
                static_cast<int>(capacity),
                &duration,
                nullptr,
                0L
            );
            if (count >= 0 || (errno != ENOSYS && errno != EPERM))
            {
                return static_cast<int>(count);
            }
            impl_->precise_waits = false;
        }
#endif
        return ::epoll_wait(impl_->queue, events.data(), static_cast<int>(capacity), delay.milliseconds);
    };
    const int count = wait_ready();
    if (count < 0)
    {
        if (errno == EINTR)
        {
            return 0;
        }
        fail("epoll_wait");
    }
    std::size_t size = 0;
    for (int i = 0; i < count; ++i)
    {
        const auto& event = events[static_cast<std::size_t>(i)];
        if (event.data.u64 == wake_token)
        {
            std::uint64_t value;
            while (::read(impl_->notification, &value, sizeof(value)) < 0 && errno == EINTR)
            {
            }
            continue;
        }
        output[size++] = {
            event.data.u64,
            (event.events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP)) != 0,
            (event.events & EPOLLOUT) != 0,
            (event.events & (EPOLLERR | EPOLLHUP)) != 0
        };
    }
    return size;
}

void native_poller::wake() noexcept
{
    if (!impl_->owner.current())
    {
        return;
    }
    const std::uint64_t value = 1;
    while (::write(impl_->notification, &value, sizeof(value)) < 0 && errno == EINTR)
    {
    }
}

#elif defined(__APPLE__) || defined(__FreeBSD__)

struct native_poller::implementation
{
    int queue = -1;
    process_owner owner;

    struct interest
    {
        std::uint64_t token = 0;
        unsigned filters = 0;
        std::size_t event_index = max_batch;

        bool operator==(const interest&) const = default;
    };

    // Indexed by descriptor: every delivered event looks its descriptor up.
    descriptor_map<interest> interests;

    implementation()
    {
        queue = ::kqueue();
        if (queue < 0)
        {
            fail("kqueue");
        }
        if (::fcntl(queue, F_SETFD, FD_CLOEXEC) < 0)
        {
            const int error = errno;
            ::close(queue);
            throw std::system_error(error, std::generic_category(), "fcntl kqueue");
        }
        struct kevent event{};
        EV_SET(&event, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (::kevent(queue, &event, 1, nullptr, 0, nullptr) < 0)
        {
            const int error = errno;
            ::close(queue);
            throw std::system_error(error, std::generic_category(), "kevent wakeup");
        }
    }

    implementation(const implementation&) = delete;
    implementation& operator=(const implementation&) = delete;

    ~implementation()
    {
        // A kqueue is not inherited: in a fork child this number is free or names something else.
        if (owner.current())
        {
            ::close(queue);
        }
    }

    void erase(native_socket_type fd, short filter) noexcept
    {
        struct kevent change{};
        EV_SET(&change, static_cast<std::uintptr_t>(fd), filter, EV_DELETE, 0, 0, nullptr);
        while (::kevent(queue, &change, 1, nullptr, 0, nullptr) < 0 && errno == EINTR)
        {
        }
    }
};

void native_poller::update(native_socket_type fd, bool readable, bool writable, std::uint64_t token)
{
    profiling::scope timing(profiling::stage::poller_update);
    static_assert(sizeof(std::uintptr_t) >= sizeof(token), "PACE kqueue requires a 64-bit target");
    if (token == wake_token)
    {
        throw std::invalid_argument("poller token UINT64_MAX is reserved");
    }
    check_process();
    if (!readable && !writable)
    {
        remove(fd);
        return;
    }
    auto& interest = impl_->interests.slot(fd);
    const auto previous = interest.filters;
    std::array<struct kevent, 2> changes{};
    int count = 0;
    // NOLINTNEXTLINE(performance-no-int-to-ptr): kevent's udata is a pointer; the token round-trips through it
    auto* data = reinterpret_cast<void*>(static_cast<std::uintptr_t>(token));
    const auto flags = persistent_ ? EV_ADD | EV_ENABLE : EV_ADD | EV_ENABLE | EV_ONESHOT;
    if (readable)
    {
        EV_SET(
            &changes[static_cast<std::size_t>(count)],
            static_cast<std::uintptr_t>(fd),
            EVFILT_READ,
            flags,
            0,
            0,
            data
        );
        ++count;
    }
    else if (previous & 1U)
    {
        impl_->erase(fd, EVFILT_READ);
    }
    if (writable)
    {
        EV_SET(
            &changes[static_cast<std::size_t>(count)],
            static_cast<std::uintptr_t>(fd),
            EVFILT_WRITE,
            flags,
            0,
            0,
            data
        );
        ++count;
    }
    else if (previous & 2U)
    {
        impl_->erase(fd, EVFILT_WRITE);
    }
    interest.token = token;
    interest.filters = (readable ? 1U : 0U) | (writable ? 2U : 0U);
    int result;
    do
    {
        result = ::kevent(impl_->queue, changes.data(), count, nullptr, 0, nullptr);
    } while (result < 0 && errno == EINTR);
    if (result < 0)
    {
        const int error = errno;
        remove(fd);
        throw std::system_error(error, std::generic_category(), "kevent update");
    }
}

void native_poller::remove(native_socket_type fd) noexcept
{
    if (!impl_->owner.current())
    {
        return;
    }
    auto* const entry = impl_->interests.find(fd);
    if (!entry)
    {
        // Releases a record that was claimed but never filled (a failed update).
        impl_->interests.erase(fd);
        return;
    }
    if (entry->filters & 1U)
    {
        impl_->erase(fd, EVFILT_READ);
    }
    if (entry->filters & 2U)
    {
        impl_->erase(fd, EVFILT_WRITE);
    }
    impl_->interests.erase(fd);
}

std::size_t native_poller::wait(std::span<poll_event> output, poll_timeout delay)
{
    if (output.empty())
    {
        return 0;
    }
    check_process();
    // kevent initializes every returned entry; unused capacity is never read.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): kevent fills the entries it returns
    std::array<struct kevent, max_batch> events;
    const timespec timeout{delay.seconds(), delay.nanoseconds()};
    const int count = ::kevent(
        impl_->queue,
        nullptr,
        0,
        events.data(),
        static_cast<int>(std::min(output.size(), events.size())),
        delay.milliseconds < 0 ? nullptr : &timeout
    );
    if (count < 0)
    {
        if (errno == EINTR)
        {
            return 0;
        }
        fail("kevent wait");
    }

    struct delivered_interest
    {
        native_socket_type fd;
        implementation::interest* interest;
    };

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): only the first `size` entries are read
    std::array<delivered_interest, max_batch> delivered;
    std::size_t size = 0;
    std::size_t bidirectional = 0;
    for (int i = 0; i < count; ++i)
    {
        const auto& event = events[static_cast<std::size_t>(i)];
        if (event.filter == EVFILT_USER)
        {
            continue;
        }
        const auto fd = static_cast<native_socket_type>(event.ident);
        auto* const entry = impl_->interests.find(fd);
        const auto token = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(event.udata));
        if (!entry || entry->token != token)
        {
            continue;
        }
        auto& interest = *entry;
        const bool readable = event.filter == EVFILT_READ;
        const bool writable = event.filter == EVFILT_WRITE;
        const bool error = (event.flags & EV_ERROR) || ((event.flags & EV_EOF) && event.fflags != 0);
        const unsigned filter = readable ? 1U : 2U;
        if (!(interest.filters & filter))
        {
            continue;
        }
        if (interest.filters == filter)
        {
            // A single filter has no counterpart to merge or delete.
            if (!persistent_)
            {
                interest.filters = 0;
            }
            output[size++] = {token, readable, writable, error};
            continue;
        }
        if (interest.event_index == max_batch)
        {
            interest.event_index = size;
            delivered[bidirectional++] = {fd, &interest};
            output[size++] = {token, false, false, false};
        }
        auto& result = output[interest.event_index];
        result.readable |= readable;
        result.writable |= writable;
        result.error |= error;
    }
    // In one-shot mode the kernel removed the delivered filters. Disarm any undelivered counterpart.
    for (std::size_t i = 0; i < bidirectional; ++i)
    {
        const auto [fd, interest] = delivered[i];
        const auto& result = output[interest->event_index];
        interest->event_index = max_batch;
        if (persistent_)
        {
            continue;
        }
        if (!result.readable)
        {
            impl_->erase(fd, EVFILT_READ);
        }
        if (!result.writable)
        {
            impl_->erase(fd, EVFILT_WRITE);
        }
        interest->filters = 0;
    }
    return size;
}

void native_poller::wake() noexcept
{
    if (!impl_->owner.current())
    {
        return;
    }
    struct kevent event{};
    EV_SET(&event, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    while (::kevent(impl_->queue, &event, 1, nullptr, 0, nullptr) < 0 && errno == EINTR)
    {
    }
}

#elif defined(_WIN32)

struct native_poller::implementation
{
    SOCKET notification = INVALID_SOCKET;
    SOCKET notifier = INVALID_SOCKET;
    std::vector<WSAPOLLFD> descriptors;
    std::vector<std::uint64_t> tokens;
    std::unordered_map<native_socket_type, std::size_t> indices;

    implementation()
    {
        initialize_sockets();
        try
        {
            notification = create_windows_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (notification == INVALID_SOCKET)
            {
                fail("socket wakeup receiver");
            }
            notifier = create_windows_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (notifier == INVALID_SOCKET)
            {
                fail("socket wakeup sender");
            }
            sockaddr_in endpoint{};
            endpoint.sin_family = AF_INET;
            endpoint.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(notification, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR)
            {
                fail("bind wakeup");
            }
            int length = sizeof(endpoint);
            if (::getsockname(notification, reinterpret_cast<sockaddr*>(&endpoint), &length) == SOCKET_ERROR)
            {
                fail("getsockname wakeup");
            }
            if (::connect(notifier, reinterpret_cast<sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR)
            {
                fail("connect wakeup");
            }
            u_long nonblocking = 1;
            if (::ioctlsocket(notification, FIONBIO, &nonblocking) == SOCKET_ERROR
                || ::ioctlsocket(notifier, FIONBIO, &nonblocking) == SOCKET_ERROR)
            {
                fail("ioctlsocket wakeup");
            }
            descriptors.push_back({notification, POLLRDNORM, 0});
            tokens.push_back(wake_token);
        }
        catch (...)
        {
            if (notification != INVALID_SOCKET)
            {
                ::closesocket(notification);
            }
            if (notifier != INVALID_SOCKET)
            {
                ::closesocket(notifier);
            }
            throw;
        }
    }

    ~implementation()
    {
        ::closesocket(notifier);
        ::closesocket(notification);
    }

    void erase(std::size_t index) noexcept
    {
        indices.erase(static_cast<native_socket_type>(descriptors[index].fd));
        if (index + 1 != descriptors.size())
        {
            descriptors[index] = descriptors.back();
            tokens[index] = tokens.back();
            indices.find(static_cast<native_socket_type>(descriptors[index].fd))->second = index;
        }
        descriptors.pop_back();
        tokens.pop_back();
    }
};

void native_poller::update(native_socket_type fd, bool readable, bool writable, std::uint64_t token)
{
    profiling::scope timing(profiling::stage::poller_update);
    if (token == wake_token)
    {
        throw std::invalid_argument("poller token UINT64_MAX is reserved");
    }
    if (!readable && !writable)
    {
        remove(fd);
        return;
    }
    short events = 0;
    if (readable)
    {
        events |= POLLRDNORM;
    }
    if (writable)
    {
        events |= POLLWRNORM;
    }
    if (const auto entry = impl_->indices.find(fd); entry != impl_->indices.end())
    {
        impl_->descriptors[entry->second].events = events;
        impl_->tokens[entry->second] = token;
        return;
    }
    const auto index = impl_->descriptors.size();
    impl_->descriptors.push_back({static_cast<SOCKET>(fd), events, 0});
    try
    {
        impl_->tokens.push_back(token);
        try
        {
            impl_->indices.emplace(fd, index);
        }
        catch (...)
        {
            impl_->tokens.pop_back();
            throw;
        }
    }
    catch (...)
    {
        impl_->descriptors.pop_back();
        throw;
    }
}

void native_poller::remove(native_socket_type fd) noexcept
{
    const auto entry = impl_->indices.find(fd);
    if (entry != impl_->indices.end())
    {
        impl_->erase(entry->second);
    }
}

std::size_t native_poller::wait(std::span<poll_event> output, poll_timeout delay)
{
    if (output.empty())
    {
        return 0;
    }
    int ready = ::WSAPoll(impl_->descriptors.data(), static_cast<ULONG>(impl_->descriptors.size()), delay.milliseconds);
    if (ready == SOCKET_ERROR)
    {
        if (::WSAGetLastError() == WSAEINTR)
        {
            return 0;
        }
        fail("WSAPoll");
    }
    if (impl_->descriptors[0].revents)
    {
        --ready;
        std::array<char, 256> bytes{};
        // Bound draining so a producer flood cannot starve coroutine execution.
        for (std::size_t i = 0; i < max_batch; ++i)
        {
            if (::recv(impl_->notification, bytes.data(), static_cast<int>(bytes.size()), 0) <= 0)
            {
                break;
            }
        }
    }
    std::size_t size = 0;
    const auto collect = [&](std::size_t index, short events)
    {
        output[size++] = {
            impl_->tokens[index],
            (events & (POLLRDNORM | POLLRDBAND | POLLHUP)) != 0,
            (events & POLLWRNORM) != 0,
            (events & (POLLERR | POLLHUP | POLLNVAL)) != 0
        };
        impl_->erase(index);
    };
    // Rearmed sockets are appended. A lone event is often on the last socket.
    if (ready == 1 && impl_->descriptors.size() > 1 && impl_->descriptors.back().revents)
    {
        collect(impl_->descriptors.size() - 1, impl_->descriptors.back().revents);
        return size;
    }
    std::size_t index = 1;
    while (ready > 0 && index < impl_->descriptors.size() && size < output.size())
    {
        const auto events = impl_->descriptors[index].revents;
        if (!events)
        {
            ++index;
            continue;
        }
        --ready;
        collect(index, events);
    }
    return size;
}

void native_poller::wake() noexcept
{
    const char byte = 1;
    ::send(impl_->notifier, &byte, 1, 0);
}

#endif

#ifndef _WIN32
// A fork child shares the parent's epoll instance and has no copy of its kqueue. Either way the child must leave
// the poller alone: removing a registration or closing the queue's number would act on something it does not own.
void native_poller::check_process() const
{
    if (!impl_->owner.current())
    {
        throw std::system_error(
            std::make_error_code(std::errc::operation_not_permitted),
            "io_context inherited across fork; create a context in the child"
        );
    }
}
#endif

native_poller::native_poller(bool persistent)
    : impl_(std::make_unique<implementation>())
    , persistent_(persistent)
{
#if defined(_WIN32)
    if (persistent)
    {
        throw std::invalid_argument("persistent polling is unavailable on this platform");
    }
#endif
}

native_poller::~native_poller() = default;

std::unique_ptr<poller_backend> make_native_poller(bool persistent)
{
    return std::make_unique<native_poller>(persistent);
}
} // namespace pace
