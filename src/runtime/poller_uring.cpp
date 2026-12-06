#include "poller_backend.hpp"

#include <system_error>
#if defined(__linux__) && defined(PACE_HAS_IO_URING)
#include "runtime/socket_io.hpp"
#include "runtime/uring_operations.hpp"
#include "runtime/uring_receive.hpp"

#include <bitset>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <string_view>
#include <unordered_map>

#include <liburing.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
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

// A private byte is zeroed by the kernel in every fork child, including before child
// atfork handlers run. A fresh ring gets its own byte, even inside that child.
class ring_owner
{
    const pid_t process_ = ::getpid();
    unsigned char* marker_ = nullptr;

public:
    ring_owner() noexcept
    {
#ifdef MADV_WIPEONFORK
        auto* page = ::mmap(nullptr, 1, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page != MAP_FAILED)
        {
            if (::madvise(page, 1, MADV_WIPEONFORK) == 0)
            {
                marker_ = static_cast<unsigned char*>(page);
                *marker_ = 1;
            }
            else
            {
                ::munmap(page, 1);
            }
        }
#endif
    }

    ring_owner(const ring_owner&) = delete;
    ring_owner& operator=(const ring_owner&) = delete;

    ~ring_owner()
    {
        if (marker_)
        {
            ::munmap(marker_, 1);
        }
    }

    [[nodiscard]] bool current() const noexcept
    {
        // The kernel changes this byte without a C++ store.
        return marker_ ? *static_cast<const volatile unsigned char*>(marker_) != 0 : ::getpid() == process_;
    }
};

class uring_poller final : public poller_backend
{
    io_uring ring_{};
    ring_owner owner_;
    int notification_ = -1;
    int failure_ = 0;
    bool wake_needs_arm_ = true;
    bool draining_ = false;
    std::uint64_t next_ = 0;
    std::unique_ptr<io_uring_probe, decltype(&io_uring_free_probe)> probe_{nullptr, io_uring_free_probe};
    bool send_zc_ = false;
    bool multishot_accept_ = false;
    bool multishot_receive_ = false;
    std::bitset<64> groups_;
    std::unordered_map<int, std::unique_ptr<uring_receive>> receives_;
    std::unordered_map<int, std::deque<int>> accepted_;
    uring_operations operations_;
    socket_io* cancellation_head_ = nullptr;

    struct subscription
    {
        int fd;
        std::uint64_t id;
        std::uint64_t token;
        int events = 0;
        subscription* next = nullptr;
    };

    std::unordered_map<std::uint64_t, subscription> pending_;
    std::unordered_map<int, std::uint64_t> current_;
    subscription* ready_head_ = nullptr;
    subscription* ready_tail_ = nullptr;

    void check_ring(int result, const char* action)
    {
        // NODROP normally queues overflowed CQEs in the kernel. Allocation of
        // that queue can fail, and EBADR is reported only once per loss.
        if (result == -EBADR || IO_URING_READ_ONCE(*ring_.cq.koverflow))
        {
            failure_ = EBADR;
            checked(-failure_, "io_uring lost completion entries");
        }
        checked(result, action);
    }

    void check_live() const
    {
        check_process();
        checked(-failure_, failure_ == EBADR ? "io_uring lost completion entries" : "io_uring failed");
    }

    int submit_entries()
    {
        int result;
        do
        {
            result = io_uring_submit(&ring_);
        } while (result == -EINTR);
        if (result < 0 && result != -EBUSY)
        {
            failure_ = -result;
        }
        check_ring(result == -EBUSY ? 0 : result, "io_uring_submit");
        return result;
    }

    io_uring_sqe* entry()
    {
        for (;;)
        {
            if (auto* sqe = io_uring_get_sqe(&ring_))
            {
                return sqe;
            }
            if (submit_entries() != -EBUSY)
            {
                if (auto* sqe = io_uring_get_sqe(&ring_))
                {
                    return sqe;
                }
                throw std::system_error(std::make_error_code(std::errc::no_buffer_space), "io_uring SQ full");
            }
            // An overflowing CQ can block new submissions. Preserve readiness
            // events in their existing subscription nodes while making room.
            reap();
        }
    }

    static void unlink_cancel(socket_io& operation) noexcept
    {
        if (operation.cancel_link)
        {
            *operation.cancel_link = operation.next_cancel;
            if (operation.next_cancel)
            {
                operation.next_cancel->cancel_link = operation.cancel_link;
            }
            operation.cancel_link = nullptr;
            operation.next_cancel = nullptr;
        }
    }

    void prepare_requests() noexcept
    {
        while (cancellation_head_)
        {
            auto* sqe = io_uring_get_sqe(&ring_);
            if (!sqe)
            {
                return;
            }
            auto& operation = *cancellation_head_;
            io_uring_prep_cancel64(sqe, operation.native_id, 0);
            io_uring_sqe_set_data64(sqe, 0);
            unlink_cancel(operation);
            operation.cancel_submitted = true;
        }
        // Arm on the serving thread. A wake before its first wait stays in the eventfd.
        if (wake_needs_arm_ && !draining_)
        {
            if (auto* sqe = io_uring_get_sqe(&ring_))
            {
                io_uring_prep_poll_add(sqe, notification_, POLLIN);
                io_uring_sqe_set_data64(sqe, wake_id);
                wake_needs_arm_ = false;
            }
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
                    if (!operation.cancelled_with)
                    {
                        cancel(operation);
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
            if (!operation.has_first_result && !operation.cancelled_with)
            {
                operation.has_first_result = true;
                cancel(operation);
            }
            return;
        }

        unlink_cancel(operation);
        buffers.active = false;
        operations_.erase(operation);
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
            if (!operation.cancelled_with)
            {
                outcome = buffers.next(operation);
            }
        }
        operation.complete(outcome);
    }

    void complete_operation(std::uint64_t id, int value, unsigned flags)
    {
        auto* found = operations_.find(id);
        if (!found)
        {
            return;
        }
        auto& operation = *found;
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
            if (value == -EINVAL || value == -EOPNOTSUPP || value == -ENOSYS)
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
        unlink_cancel(operation);
        operations_.erase(operation);
        if (operation.zero_copy && (value == -EOPNOTSUPP || value == -ENOSYS || value == -EINVAL))
        {
            send_zc_ = false;
        }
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

    void reap()
    {
        for (std::size_t processed = 0; processed < 4096; ++processed)
        {
            io_uring_cqe* cqe = nullptr;
            const auto peek = io_uring_peek_cqe(&ring_, &cqe);
            if (peek == -EAGAIN || peek == -EBUSY || peek == -EINTR)
            {
                break;
            }
            check_ring(peek, "io_uring_peek_cqe");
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
                wake_needs_arm_ = true;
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
                auto& info = pending->second;
                const auto active = current_.find(info.fd);
                if (active == current_.end() || active->second != id)
                {
                    pending_.erase(pending);
                    continue;
                }
                info.events = events;
                if (ready_tail_)
                {
                    ready_tail_->next = &info;
                }
                else
                {
                    ready_head_ = &info;
                }
                ready_tail_ = &info;
            }
        }
        check_ring(0, "io_uring_peek_cqe");
    }

    std::size_t take_ready(std::span<poll_event> output) noexcept
    {
        std::size_t count = 0;
        while (ready_head_ && count < output.size())
        {
            const auto info = *ready_head_;
            ready_head_ = info.next;
            if (!ready_head_)
            {
                ready_tail_ = nullptr;
            }
            pending_.erase(info.id);
            const auto active = current_.find(info.fd);
            if (active == current_.end() || active->second != info.id)
            {
                continue;
            }
            current_.erase(active);
            output[count++] = {
                info.token,
                info.events >= 0 && (info.events & (POLLIN | POLLRDHUP | POLLHUP)),
                info.events >= 0 && (info.events & POLLOUT),
                info.events < 0 || (info.events & (POLLERR | POLLHUP | POLLNVAL))
            };
        }
        return count;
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
        // Each reactor regularly enters the kernel. Let it run completion work at those boundaries
        // and let liburing's nonblocking peek flush pending work when the CQ is empty.
        params.flags = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
        auto result = io_uring_queue_init_params(uring_operations::batch_size, &ring_, &params);
        if (result < 0)
        {
            params = {};
            result = io_uring_queue_init_params(uring_operations::batch_size, &ring_, &params);
        }
        checked(result, "io_uring_queue_init");
        try
        {
            if (!(params.features & IORING_FEAT_NODROP))
            {
                throw std::system_error(std::make_error_code(std::errc::not_supported), "io_uring requires NODROP");
            }
            // Confirm that this process can enter the ring before selecting the backend. The creating
            // thread may differ from the serving thread, so leave the first poll request to wait().
            do
            {
                result = io_uring_get_events(&ring_);
            } while (result == -EINTR);
            check_ring(result, "io_uring initial enter");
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
                multishot_accept_ =
                    !setting("PACE_URING_ACCEPT", "single") && kernel_at_least(5, 19) && supports(IORING_OP_ACCEPT);
                multishot_receive_ = kernel_at_least(6, 0) && setting("PACE_URING_MODE", "multishot");
                send_zc_ =
                    setting("PACE_TCP_ZEROCOPY", "uring") && kernel_at_least(6, 0) && supports(IORING_OP_SEND_ZC);
            }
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
        if (!owner_.current())
        {
            for (auto& [fd, buffers] : receives_)
            {
                buffers->discard_inherited();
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

    void check_process() const override
    {
        if (!owner_.current())
        {
            throw std::system_error(
                std::make_error_code(std::errc::operation_not_permitted),
                "io_uring context inherited across fork; create a context in the child"
            );
        }
    }

    void start_drain() noexcept override
    {
        draining_ = true;
    }

    void update(native_socket_type fd, bool read, bool write, std::uint64_t token) override
    {
        check_live();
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
        pending_.emplace(id, subscription{fd, id, token});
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
        check_live();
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
        const auto id = operation_id | ++next_;
        operation.native_id = id;
        operations_.insert(operation);
        io_uring_sqe* sqe;
        try
        {
            sqe = entry();
        }
        catch (...)
        {
            operations_.erase(operation);
            throw;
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
                operation.multishot_accept = multishot_accept_;
                if (operation.multishot_accept)
                {
                    io_uring_prep_multishot_accept(sqe, operation.fd, nullptr, nullptr, accept_flags);
                }
                else
                {
                    io_uring_prep_accept(sqe, operation.fd, nullptr, nullptr, accept_flags);
                }
                break;
            default:
                std::terminate();
        }
        io_uring_sqe_set_data64(sqe, id);
        return true;
    }

    void cancel(socket_io& operation) noexcept override
    {
        if (!owner_.current() || failure_)
        {
            return;
        }
        if (operation.zero_copy)
        {
            // A submitted TCP send can retain bytes while the peer's receive window is closed.
            // Disconnect to purge queued data, keeping the descriptor alive until the notification.
            const sockaddr disconnect{.sa_family = AF_UNSPEC, .sa_data = {}};
            while (::connect(operation.fd, &disconnect, sizeof(disconnect)) < 0 && errno == EINTR)
            {
            }
        }
        if (!operation.cancel_link && !operation.cancel_submitted)
        {
            operation.next_cancel = cancellation_head_;
            operation.cancel_link = &cancellation_head_;
            if (cancellation_head_)
            {
                cancellation_head_->cancel_link = &operation.next_cancel;
            }
            cancellation_head_ = &operation;
        }
    }

    void remove(native_socket_type fd) noexcept override
    {
        if (!owner_.current() || failure_)
        {
            return;
        }
        const auto it = current_.find(fd);
        if (it == current_.end())
        {
            return;
        }
        const auto id = it->second;
        current_.erase(it);
        if (draining_)
        {
            return;
        }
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
        if (!owner_.current() || failure_)
        {
            return;
        }
        remove(fd);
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
        check_live();
        prepare_requests();
        const bool busy = submit_entries() == -EBUSY;
        if (!busy && !cancellation_head_ && (draining_ || !wake_needs_arm_) && !ready_head_ && timeout != 0)
        {
            __kernel_timespec duration{.tv_sec = timeout / 1000, .tv_nsec = (timeout % 1000) * 1000000LL};
            io_uring_cqe* first = nullptr;
            const auto result = io_uring_wait_cqe_timeout(&ring_, &first, timeout < 0 ? nullptr : &duration);
            if (result != -EINTR && result != -ETIME && result != -EAGAIN && result != -EBUSY)
            {
                check_ring(result, "io_uring_wait_cqe");
            }
        }
        reap();
        return take_ready(output);
    }

    void wake() noexcept override
    {
        if (!owner_.current())
        {
            return;
        }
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
