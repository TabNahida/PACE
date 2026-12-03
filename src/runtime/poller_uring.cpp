#include "poller_backend.hpp"

#include <system_error>
#if defined(__linux__) && defined(PACE_HAS_IO_URING)
#include "runtime/socket_io.hpp"
#include "runtime/uring_receive.hpp"

#include <array>
#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <string_view>
#include <unordered_map>

#include <liburing.h>
#include <linux/errqueue.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace pace
{
namespace
{
constexpr std::uint64_t operation_id = std::uint64_t{1} << 63;
constexpr auto wake_id = std::numeric_limits<std::uint64_t>::max();

bool setting(const char* variable, std::string_view value)
{
    const auto* text = std::getenv(variable);
    return text && text == value;
}

bool kernel_at_least(unsigned major, unsigned minor)
{
    utsname name{};
    unsigned found_major = 0, found_minor = 0;
    return ::uname(&name) == 0 && std::sscanf(name.release, "%u.%u", &found_major, &found_minor) == 2
           && (found_major > major || (found_major == major && found_minor >= minor));
}

void checked(int result, const char* op)
{
    if (result < 0)
    {
        throw std::system_error(-result, std::generic_category(), op);
    }
}

class uring_poller final : public poller_backend
{
    io_uring ring_{};
    int notification_ = -1;
    std::uint64_t next_ = 0;
    std::unique_ptr<io_uring_probe, decltype(&io_uring_free_probe)> probe_{nullptr, io_uring_free_probe};
    bool send_zc_ = false;
    bool send_msg_zc_ = false;
    std::unordered_map<int, std::uint32_t> send_sequences_;
    bool multishot_accept_ = false;
    bool multishot_receive_ = false;
    std::bitset<64> groups_;
    std::unordered_map<int, std::unique_ptr<uring_receive>> receives_;
    std::unordered_map<int, std::deque<int>> accepted_;
    std::unordered_map<std::uint64_t, socket_io*> operations_;
    socket_io* cancellation_head_ = nullptr;

    struct subscription
    {
        int fd;
        std::uint64_t token;
    };

    std::unordered_map<std::uint64_t, subscription> pending_;
    std::unordered_map<int, std::uint64_t> current_;

    void submit()
    {
        int result;
        do
        {
            result = io_uring_submit(&ring_);
        } while (result == -EINTR);
        checked(result, "io_uring_submit");
    }

    io_uring_sqe* entry()
    {
        auto* sqe = io_uring_get_sqe(&ring_);
        if (!sqe)
        {
            submit();
            sqe = io_uring_get_sqe(&ring_);
        }
        if (!sqe)
        {
            throw std::system_error(std::make_error_code(std::errc::no_buffer_space), "io_uring SQ full");
        }
        return sqe;
    }

    void arm_wake()
    {
        auto* sqe = entry();
        io_uring_prep_poll_add(sqe, notification_, POLLIN);
        io_uring_sqe_set_data64(sqe, wake_id);
    }

    void flush_cancellations()
    {
        while (cancellation_head_)
        {
            auto& operation = *cancellation_head_;
            auto* sqe = entry();
            io_uring_prep_cancel64(sqe, operation.native_id, 0);
            io_uring_sqe_set_data64(sqe, 0);
            cancellation_head_ = operation.next_cancel;
            operation.next_cancel = nullptr;
        }
    }

    void collect_accept(socket_io& operation, int accepted)
    {
        if (operation.closing || operation.context.stopped())
        {
            ::close(accepted);
        }
        else
        {
            try
            {
                accepted_[operation.fd].push_back(accepted);
            }
            catch (...)
            {
                ::close(accepted);
                throw;
            }
        }
    }

    void collect_accept_completion(socket_io& operation, int& value, unsigned flags)
    {
        if (value >= 0)
        {
            if (operation.has_first_result)
            {
                collect_accept(operation, value);
            }
            else
            {
                operation.first_result = value;
                operation.has_first_result = true;
                if (flags & IORING_CQE_F_MORE)
                {
                    // Keep the sockets already accepted by this submission. Cancel before we hand the first
                    // socket to users so a slow listener cannot accumulate an unbounded queue between calls.
                    if (!operation.canceled_with)
                    {
                        cancel(operation);
                        flush_cancellations();
                    }
                }
            }
        }
        if (operation.has_first_result)
        {
            value = operation.first_result;
        }
    }

    uring_receive* receive_group(const socket_io& operation)
    {
        if (const auto found = receives_.find(operation.fd); found != receives_.end())
        {
            return found->second.get();
        }
        if (!multishot_receive_)
        {
            return nullptr;
        }
        for (unsigned group = 0; group < groups_.size(); ++group)
        {
            if (!groups_.test(group))
            {
                auto buffers =
                    std::make_unique<uring_receive>(ring_, group, operation.opcode == socket_opcode::receive_message);
                if (!*buffers)
                {
                    multishot_receive_ = false;
                    return nullptr;
                }
                auto inserted = receives_.emplace(operation.fd, std::move(buffers)).first;
                groups_.set(group);
                return inserted->second.get();
            }
        }
        return nullptr;
    }

    void release_receive(int fd)
    {
        if (const auto found = receives_.find(fd); found != receives_.end())
        {
            groups_.reset(found->second->group());
            receives_.erase(found);
        }
    }

    void complete_receive(socket_io& operation, int value, unsigned flags)
    {
        auto& buffers = *receives_.at(operation.fd);
        buffers.save(value, flags);
        if (flags & IORING_CQE_F_MORE)
        {
            if (!operation.has_first_result && !operation.canceled_with)
            {
                operation.has_first_result = true;
                cancel(operation);
                flush_cancellations();
            }
            return;
        }

        buffers.active = false;
        operations_.erase(operation.native_id);
        socket_io_result outcome;
        if (operation.closing)
        {
            release_receive(operation.fd);
        }
        else if ((value == -EINVAL || value == -EOPNOTSUPP || value == -ENOSYS) && !buffers.cached())
        {
            multishot_receive_ = false;
            release_receive(operation.fd);
            outcome.supported = false;
        }
        else
        {
            // ENOBUFS means every published slot was used. A new submission will replenish it.
            if (value < 0 && value != -ENOBUFS && value != -ECANCELED)
            {
                buffers.remember_error(-value);
            }
            if (!operation.canceled_with)
            {
                outcome = buffers.next(operation);
            }
        }
        operation.complete(outcome);
    }

    bool enable_msg_zero_copy(int fd)
    {
        const auto [slot, inserted] = send_sequences_.try_emplace(fd);
        constexpr int enabled = 1;
        if (inserted && ::setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &enabled, sizeof(enabled)) != 0)
        {
            send_sequences_.erase(slot);
            return false;
        }
        return true;
    }

    static void prepare_error_poll(io_uring_sqe& sqe, const socket_io& operation)
    {
        io_uring_prep_poll_add(&sqe, operation.fd, POLLERR);
        io_uring_sqe_set_data64(&sqe, operation.native_id);
    }

    bool start_msg_zero_copy(io_uring_sqe& sqe, socket_io& operation)
    {
        const auto count =
            ::send(operation.fd, operation.data, operation.size, operation.flags | MSG_ZEROCOPY | MSG_DONTWAIT);
        if (count > 0)
        {
            operation.first_result = static_cast<int>(count);
            operation.send_sequence = send_sequences_.at(operation.fd)++;
            operation.msg_zero_copy = true;
            prepare_error_poll(sqe, operation);
            return true;
        }
        const int error = count == 0 ? 0 : errno;
        io_uring_prep_nop(&sqe);
        io_uring_sqe_set_data64(&sqe, 0);
        operations_.erase(operation.native_id);
        if (error != ENOBUFS && error != EOPNOTSUPP && error != EINVAL)
        {
            operation.result = {.error = {error, std::generic_category()}};
        }
        return false;
    }

    static bool msg_notification(const socket_io& operation)
    {
        for (;;)
        {
            alignas(cmsghdr) std::array<std::byte, 1024> data;
            msghdr message{};
            message.msg_control = data.data();
            message.msg_controllen = data.size();
            if (::recvmsg(operation.fd, &message, MSG_ERRQUEUE | MSG_DONTWAIT) < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return false;
            }
            for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header))
            {
                const bool control = (header->cmsg_level == IPPROTO_IP && header->cmsg_type == IP_RECVERR)
                                     || (header->cmsg_level == IPPROTO_IPV6 && header->cmsg_type == IPV6_RECVERR);
                if (control && header->cmsg_len >= CMSG_LEN(sizeof(sock_extended_err)))
                {
                    sock_extended_err notification;
                    std::memcpy(&notification, CMSG_DATA(header), sizeof(notification));
                    // Unsigned subtraction also handles a sequence range crossing UINT32_MAX.
                    if (notification.ee_origin == SO_EE_ORIGIN_ZEROCOPY && notification.ee_errno == 0
                        && operation.send_sequence - notification.ee_info
                               <= notification.ee_data - notification.ee_info)
                    {
                        return true;
                    }
                }
            }
        }
    }

    void complete_operation(std::uint64_t id, int value, unsigned flags)
    {
        const auto found = operations_.find(id);
        auto& operation = *found->second;
        if (operation.msg_zero_copy)
        {
            if (!msg_notification(operation))
            {
                prepare_error_poll(*entry(), operation);
                return;
            }
            operations_.erase(found);
            operation.complete({.value = operation.first_result});
            return;
        }
        if (operation.multishot_receive)
        {
            complete_receive(operation, value, flags);
            return;
        }
        if (operation.multishot_accept)
        {
            collect_accept_completion(operation, value, flags);
            if (flags & IORING_CQE_F_MORE)
            {
                return;
            }
            if (value == -EINVAL)
            {
                multishot_accept_ = false;
            }
        }
        if (operation.zero_copy)
        {
            if (flags & IORING_CQE_F_MORE)
            {
                operation.first_result = value;
                return;
            }
            if (flags & IORING_CQE_F_NOTIF)
            {
                value = operation.first_result;
            }
        }
        operations_.erase(found);
        if (value == -EOPNOTSUPP || value == -ENOSYS
            || ((operation.zero_copy || operation.multishot_accept) && value == -EINVAL))
        {
            operation.complete({.error = {}, .supported = false});
        }
        else if (value < 0)
        {
            operation.complete({.error = {-value, std::generic_category()}});
        }
        else
        {
            operation.complete({.value = value, .error = {}});
        }
    }

    bool supports(int opcode) const noexcept
    {
        return probe_ && io_uring_opcode_supported(probe_.get(), opcode);
    }

public:
    uring_poller()
    {
        // A submission batch is not a connection limit. Flush full batches in
        // entry(); keep per-worker locked memory small even with many reactors.
        io_uring_params params{};
        checked(io_uring_queue_init_params(256, &ring_, &params), "io_uring_queue_init");
        try
        {
            if (!(params.features & IORING_FEAT_NODROP))
            {
                throw std::system_error(std::make_error_code(std::errc::not_supported), "io_uring requires NODROP");
            }
            notification_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (notification_ < 0)
            {
                throw std::system_error(errno, std::generic_category(), "io_uring eventfd");
            }
            if (!setting("PACE_URING_MODE", "readiness"))
            {
                probe_.reset(io_uring_get_probe_ring(&ring_));
                if (!supports(IORING_OP_ASYNC_CANCEL))
                {
                    probe_.reset();
                }
                multishot_accept_ = kernel_at_least(5, 19) && supports(IORING_OP_ACCEPT);
                multishot_receive_ = kernel_at_least(6, 0) && setting("PACE_URING_MODE", "multishot");
                send_zc_ =
                    setting("PACE_TCP_ZEROCOPY", "uring") && kernel_at_least(6, 0) && supports(IORING_OP_SEND_ZC);
                send_msg_zc_ =
                    setting("PACE_TCP_ZEROCOPY", "msg") && kernel_at_least(4, 14) && supports(IORING_OP_POLL_ADD);
            }
            arm_wake();
            submit();
        }
        catch (...)
        {
            if (notification_ >= 0)
            {
                ::close(notification_);
            }
            io_uring_queue_exit(&ring_);
            throw;
        }
    }

    ~uring_poller() override
    {
        for (const auto& [listener, queue] : accepted_)
        {
            for (const auto accepted : queue)
            {
                ::close(accepted);
            }
        }
        receives_.clear();
        io_uring_queue_exit(&ring_);
        ::close(notification_);
    }

    bool persistent() const noexcept override
    {
        return false;
    }

    io_backend backend() const noexcept override
    {
        return io_backend::io_uring;
    }

    void update(native_socket_type fd, bool read, bool write, std::uint64_t token) override
    {
        if (token == wake_id)
        {
            throw std::invalid_argument("reserved poll token");
        }
        remove(fd);
        if (!read && !write)
        {
            return;
        }
        if (next_ >= operation_id - 2)
        {
            throw std::overflow_error("io_uring subscription identity exhausted");
        }
        const auto id = ++next_;
        pending_.emplace(id, subscription{fd, token});
        try
        {
            current_.emplace(fd, id);
        }
        catch (...)
        {
            pending_.erase(id);
            throw;
        }
        io_uring_sqe* sqe;
        try
        {
            sqe = entry();
        }
        catch (...)
        {
            current_.erase(fd);
            pending_.erase(id);
            throw;
        }
        io_uring_prep_poll_add(sqe, fd, static_cast<unsigned>((read ? POLLIN | POLLRDHUP : 0) | (write ? POLLOUT : 0)));
        io_uring_sqe_set_data64(sqe, id);
    }

    bool completion_io() const noexcept override
    {
        return bool(probe_);
    }

    bool submit(socket_io& operation) override
    {
        if (operation.opcode == socket_opcode::accept)
        {
            const auto queued = accepted_.find(operation.fd);
            if (queued != accepted_.end() && !queued->second.empty())
            {
                operation.result = {.value = queued->second.front()};
                queued->second.pop_front();
                return false; // Already complete.
            }
        }
        const bool large_write =
            operation.opcode == socket_opcode::send && operation.allow_zero_copy && operation.size >= 64 * 1024;
        const auto send_opcode = send_zc_ && large_write ? IORING_OP_SEND_ZC : IORING_OP_SEND;
        constexpr auto accept_flags = SOCK_NONBLOCK | SOCK_CLOEXEC;
        constexpr auto unsupported = -1;
        const int opcode = [&]
        {
            switch (operation.opcode)
            {
                case socket_opcode::receive:
                    return static_cast<int>(IORING_OP_RECV);
                case socket_opcode::send:
                    return static_cast<int>(send_opcode);
                case socket_opcode::receive_message:
                    return static_cast<int>(IORING_OP_RECVMSG);
                case socket_opcode::send_message:
                    return static_cast<int>(IORING_OP_SENDMSG);
                case socket_opcode::accept:
                    return static_cast<int>(IORING_OP_ACCEPT);
                case socket_opcode::connect:
                    return unsupported;
            }
            return unsupported;
        }();
        if (opcode == unsupported || !supports(opcode))
        {
            return false;
        }

        auto* buffers = operation.prefetch ? receive_group(operation) : nullptr;
        if (buffers && buffers->cached())
        {
            operation.result = buffers->next(operation);
            return false; // Already complete.
        }

        if (next_ >= operation_id - 2)
        {
            throw std::overflow_error("io_uring operation identity exhausted");
        }
        const bool use_msg_zc = send_msg_zc_ && large_write && enable_msg_zero_copy(operation.fd);
        const auto id = operation_id | ++next_;
        const auto slot = operations_.emplace(id, &operation).first;
        io_uring_sqe* sqe;
        try
        {
            sqe = entry();
        }
        catch (...)
        {
            operations_.erase(slot);
            throw;
        }
        operation.native_id = id;
        if (use_msg_zc)
        {
            return start_msg_zero_copy(*sqe, operation);
        }
        if (buffers)
        {
            operation.multishot_receive = true;
            buffers->prepare(*sqe, operation);
            io_uring_sqe_set_data64(sqe, id);
            return true;
        }
        switch (opcode)
        {
            case IORING_OP_RECV:
                io_uring_prep_recv(sqe, operation.fd, operation.data, operation.size, operation.flags);
                break;
            case IORING_OP_SEND:
                io_uring_prep_send(sqe, operation.fd, operation.data, operation.size, operation.flags);
                break;
            case IORING_OP_SEND_ZC:
                operation.zero_copy = true;
                io_uring_prep_send_zc(sqe, operation.fd, operation.data, operation.size, operation.flags, 0);
                break;
            case IORING_OP_RECVMSG:
                io_uring_prep_recvmsg(sqe, operation.fd, static_cast<msghdr*>(operation.data), operation.flags);
                break;
            case IORING_OP_SENDMSG:
                io_uring_prep_sendmsg(sqe, operation.fd, static_cast<msghdr*>(operation.data), operation.flags);
                break;
            case IORING_OP_ACCEPT:
                io_uring_prep_accept(sqe, operation.fd, nullptr, nullptr, accept_flags);
                break;
            default:
                std::terminate();
        }
        io_uring_sqe_set_data64(sqe, id);
        return true;
    }

    void cancel(socket_io& operation) noexcept override
    {
        if (operation.zero_copy || operation.msg_zero_copy)
        {
            // A submitted TCP send can retain bytes while the peer's receive window is closed.
            // Disconnect to purge queued data, keeping the descriptor alive until the notification.
            const sockaddr disconnect{.sa_family = AF_UNSPEC, .sa_data = {}};
            while (::connect(operation.fd, &disconnect, sizeof(disconnect)) < 0 && errno == EINTR)
            {
            }
        }
        if (operation.msg_zero_copy)
        {
            // The error-queue poll must remain armed to observe buffer release.
            return;
        }
        operation.next_cancel = cancellation_head_;
        cancellation_head_ = &operation;
    }

    void remove(native_socket_type fd) noexcept override
    {
        const auto it = current_.find(fd);
        if (it == current_.end())
        {
            return;
        }
        const auto id = it->second;
        current_.erase(it);
        // CQEs carry identities, never pointers into a destroyed awaiter. Late
        // poll/cancel completions are discarded even after descriptor reuse.
        try
        {
            auto* sqe = entry();
            io_uring_prep_poll_remove(sqe, id);
            io_uring_sqe_set_data64(sqe, 0);
        }
        catch (...)
        { /* A closed descriptor or queue destruction also ends the poll. */
        }
    }

    void forget(native_socket_type fd) noexcept override
    {
        remove(fd);
        send_sequences_.erase(fd);
        if (const auto found = receives_.find(fd); found != receives_.end() && !found->second->active)
        {
            release_receive(fd);
        }
        if (const auto queued = accepted_.extract(fd))
        {
            for (const auto accepted : queued.mapped())
            {
                ::close(accepted);
            }
        }
    }

    std::size_t wait(std::span<poll_event> output, int timeout) override
    {
        if (output.empty())
        {
            return 0;
        }
        flush_cancellations();
        submit();
        io_uring_cqe* first = nullptr;
        auto result = io_uring_peek_cqe(&ring_, &first);
        if (result == -EAGAIN && timeout != 0)
        {
            __kernel_timespec duration{};
            duration.tv_sec = timeout / 1000;
            duration.tv_nsec = (timeout % 1000) * 1000000LL;
            result = io_uring_wait_cqe_timeout(&ring_, &first, timeout < 0 ? nullptr : &duration);
        }
        if (result == -EINTR || result == -ETIME || result == -EAGAIN)
        {
            return 0;
        }
        checked(result, "io_uring_wait_cqe");
        std::size_t count = 0;
        for (std::size_t processed = 0; processed < 4096 && count < output.size(); ++processed)
        {
            io_uring_cqe* cqe = nullptr;
            if (io_uring_peek_cqe(&ring_, &cqe) < 0)
            {
                break;
            }
            const auto id = io_uring_cqe_get_data64(cqe);
            const int events = cqe->res;
            const unsigned flags = cqe->flags;
            io_uring_cqe_seen(&ring_, cqe);
            if (id == wake_id)
            {
                std::uint64_t value;
                while (::read(notification_, &value, sizeof(value)) < 0 && errno == EINTR)
                {
                }
                arm_wake();
            }
            else if (id & operation_id)
            {
                complete_operation(id, events, flags);
            }
            else if (id)
            {
                const auto pending = pending_.find(id);
                if (pending == pending_.end())
                {
                    continue;
                }
                const auto info = pending->second;
                pending_.erase(pending);
                const auto active = current_.find(info.fd);
                if (active == current_.end() || active->second != id)
                {
                    continue;
                }
                current_.erase(active);
                output[count++] = {
                    info.token,
                    bool(events & (POLLIN | POLLRDHUP | POLLHUP)),
                    bool(events & POLLOUT),
                    events < 0 || bool(events & (POLLERR | POLLHUP | POLLNVAL))
                };
            }
        }
        return count;
    }

    void wake() noexcept override
    {
        const std::uint64_t value = 1;
        while (::write(notification_, &value, sizeof(value)) < 0 && errno == EINTR)
        {
        }
    }
};
} // namespace

std::unique_ptr<poller_backend> make_uring_poller()
{
    return std::make_unique<uring_poller>();
}
} // namespace pace
#else
namespace pace
{
std::unique_ptr<poller_backend> make_uring_poller()
{
    throw std::system_error(
        std::make_error_code(std::errc::not_supported),
        "io_uring requires a Linux build with --uring=y"
    );
}
} // namespace pace
#endif
