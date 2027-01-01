#include "poller_backend.hpp"

#include <system_error>
#ifdef _WIN32
#include "runtime/socket_io.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <windows.h>

namespace pace
{
namespace
{
// ABI of SOCK_NOTIFY_REGISTRATION; kept local so older SDK/MinGW headers can
// compile the dynamically loaded Windows build 20348+ API.
struct registration_info
{
    SOCKET socket;
    void* completionKey;
    UINT16 eventFilter;
    UINT8 operation;
    UINT8 triggerFlags;
    DWORD registrationResult;
};
#ifdef SOCK_NOTIFY_REGISTER_EVENT_IN
static_assert(sizeof(registration_info) == sizeof(SOCK_NOTIFY_REGISTRATION));
static_assert(offsetof(registration_info, eventFilter) == offsetof(SOCK_NOTIFY_REGISTRATION, eventFilter));
#endif
using process_notifications =
    DWORD(WSAAPI*)(HANDLE, UINT32, registration_info*, UINT32, ULONG, OVERLAPPED_ENTRY*, UINT32*);
constexpr UINT8 enable = 1, remove_registration = 4, oneshot_level = 1 | 4;
constexpr UINT16 input = 1, output = 2, hangup = 4, error_event = 0x40, removed = 0x80;

class iocp_poller final : public poller_backend
{
    HANDLE port_ = nullptr;
    process_notifications process_ = nullptr;

    struct subscription
    {
        SOCKET fd;
        std::uint64_t token;
        UINT16 interests = 0;
        bool removing = false;
    };

    std::uintptr_t next_ = 0;
    std::unordered_map<SOCKET, std::uintptr_t> current_;
    std::unordered_map<std::uintptr_t, subscription> live_;
    std::unordered_map<OVERLAPPED*, socket_io*> operations_;
    std::unordered_set<SOCKET> attached_;
    bool overlapped_ = true;
    bool draining_ = false;

    template <class Function>
    static Function extension(SOCKET fd, GUID id)
    {
        Function function = nullptr;
        DWORD returned = 0;
        ::WSAIoctl(
            fd,
            SIO_GET_EXTENSION_FUNCTION_POINTER,
            &id,
            sizeof(id),
            &function,
            sizeof(function),
            &returned,
            nullptr,
            nullptr
        );
        return function;
    }

    static int start(socket_io& operation, DWORD& count)
    {
        const auto fd = operation.fd;
        auto* request = &operation.overlapped;
        auto* buffer = &operation.buffer;
        switch (operation.opcode)
        {
            case socket_opcode::receive:
                return WSARecv(fd, buffer, 1, &count, &operation.receive_flags, request, nullptr);
            case socket_opcode::send:
                return WSASend(fd, buffer, 1, &count, 0, request, nullptr);
            case socket_opcode::receive_message:
                if (operation.receive_message)
                {
                    return operation
                        .receive_message(fd, static_cast<WSAMSG*>(operation.data), &count, request, nullptr);
                }
                return WSARecvFrom(
                    fd,
                    buffer,
                    1,
                    &count,
                    &operation.receive_flags,
                    operation.address,
                    operation.received_address_size,
                    request,
                    nullptr
                );
            case socket_opcode::send_message:
                if (operation.send_message)
                {
                    return operation
                        .send_message(fd, static_cast<WSAMSG*>(operation.data), 0, &count, request, nullptr);
                }
                return WSASendTo(fd, buffer, 1, &count, 0, operation.address, operation.address_size, request, nullptr);
            case socket_opcode::accept:
                if (auto accept = extension<LPFN_ACCEPTEX>(fd, WSAID_ACCEPTEX))
                {
                    operation.accepted = create_windows_socket(operation.flags, SOCK_STREAM, IPPROTO_TCP);
                    if (operation.accepted == invalid_socket)
                    {
                        return SOCKET_ERROR;
                    }
                    constexpr DWORD address_size = sizeof(sockaddr_storage) + 16;
                    return accept(
                               fd,
                               operation.accepted,
                               operation.accept_addresses,
                               0,
                               address_size,
                               address_size,
                               &count,
                               request
                           )
                               ? 0
                               : SOCKET_ERROR;
                }
                break;
            case socket_opcode::connect:
                if (auto connect = extension<LPFN_CONNECTEX>(fd, WSAID_CONNECTEX))
                {
                    return connect(
                               fd,
                               operation.address,
                               operation.address_size,
                               operation.data,
                               operation.size,
                               &count,
                               request
                           )
                               ? 0
                               : SOCKET_ERROR;
                }
                break;
        }
        WSASetLastError(WSAEOPNOTSUPP);
        return SOCKET_ERROR;
    }

    static socket_io_result result_for(socket_io& operation, DWORD count, int error, DWORD flags = 0) noexcept
    {
        const auto fd = operation.fd;
        if (operation.opcode == socket_opcode::receive_message && (!error || error == WSAEMSGSIZE))
        {
            if (operation.receive_message)
            {
                auto& message_flags = static_cast<WSAMSG*>(operation.data)->dwFlags;
                message_flags |= flags;
                // Some providers report WSAEMSGSIZE without setting an output flag.
                if (error == WSAEMSGSIZE && !(message_flags & (MSG_TRUNC | MSG_CTRUNC)))
                {
                    message_flags |= MSG_TRUNC;
                }
                flags = message_flags;
            }
            else
            {
                *operation.truncated = (flags & MSG_TRUNC) != 0 || error == WSAEMSGSIZE;
            }
            if (error == WSAEMSGSIZE && ((flags & MSG_TRUNC) || !operation.receive_message))
            {
                count = operation.size;
            }
            error = 0;
        }
        if (operation.opcode == socket_opcode::accept)
        {
            if (!error
                && ::setsockopt(
                       operation.accepted,
                       SOL_SOCKET,
                       SO_UPDATE_ACCEPT_CONTEXT,
                       reinterpret_cast<const char*>(&fd),
                       sizeof(fd)
                   ) == 0)
            {
                return {.value = operation.accepted, .error = {}};
            }
            if (!error)
            {
                error = WSAGetLastError();
            }
            if (operation.accepted != invalid_socket)
            {
                ::closesocket(operation.accepted);
            }
        }
        if (!error && operation.opcode == socket_opcode::connect
            && ::setsockopt(fd, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0) != 0)
        {
            error = WSAGetLastError();
        }
        return {.value = count, .error = {error, std::system_category()}};
    }

    static socket_io_result overlapped_result(socket_io& operation, DWORD transferred) noexcept
    {
        DWORD flags = 0;
        const int error = WSAGetOverlappedResult(operation.fd, &operation.overlapped, &transferred, FALSE, &flags)
                              ? 0
                              : WSAGetLastError();
        return result_for(operation, transferred, error, flags);
    }

    DWORD enable_notifications(std::uintptr_t key, const subscription& state) noexcept
    {
        registration_info info{state.fd, reinterpret_cast<void*>(key), state.interests, enable, oneshot_level, 0};
        const auto result = process_(port_, 1, &info, 0, 0, nullptr, nullptr);
        return result ? result : info.registrationResult;
    }

    void check(DWORD error, const char* message)
    {
        if (error)
        {
            throw std::system_error(static_cast<int>(error), std::system_category(), message);
        }
    }

public:
    iocp_poller()
    {
#ifndef _WIN64
        // The SDK-only probe fails with WSAEINVAL for every registration under
        // WoW64 on Server 2025. Keep the verified WSAPoll path for 32-bit builds.
        throw std::system_error(
            std::make_error_code(std::errc::not_supported),
            "IOCP socket notifications require a 64-bit PACE build"
        );
#endif
        if (const auto* mode = std::getenv("PACE_IOCP_MODE"))
        {
            overlapped_ = std::string_view(mode) != "readiness";
        }
        initialize_sockets();
        const auto module = GetModuleHandleW(L"ws2_32.dll");
        // Through a generic function pointer: GCC warns on a direct cast between unrelated function types.
        process_ = reinterpret_cast<process_notifications>(
            reinterpret_cast<void (*)()>(GetProcAddress(module, "ProcessSocketNotifications"))
        );
        if (!process_)
        {
            throw std::system_error(
                std::make_error_code(std::errc::not_supported),
                "IOCP socket notifications require Windows build 20348+"
            );
        }
        port_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (!port_)
        {
            check(GetLastError(), "CreateIoCompletionPort");
        }
    }

    ~iocp_poller() override
    {
        // The reactor drains overlapped operations before destroying the port.
        CloseHandle(port_);
    }

    bool persistent() const noexcept override
    {
        return false;
    }

    io_backend backend() const noexcept override
    {
        return io_backend::iocp;
    }

    void update(native_socket_type fd, bool read, bool write, std::uint64_t token) override
    {
        if (token == std::numeric_limits<std::uint64_t>::max())
        {
            throw std::invalid_argument("reserved poll token");
        }
        if (!read && !write)
        {
            remove(fd);
            return;
        }
        std::uintptr_t id;
        bool inserted = false;
        const auto it = current_.find(fd);
        if (it == current_.end())
        {
            if (next_ == std::numeric_limits<std::uintptr_t>::max())
            {
                throw std::overflow_error("IOCP key identity exhausted");
            }
            id = ++next_;
            live_.emplace(id, subscription{fd, token});
            try
            {
                current_.emplace(fd, id);
            }
            catch (...)
            {
                live_.erase(id);
                throw;
            }
            inserted = true;
        }
        else
        {
            id = it->second;
        }
        auto& state = live_.at(id);
        state.token = token;
        state.interests = static_cast<UINT16>((read ? input : 0) | (write ? output : 0) | hangup);
        // A completion key may change only after REMOVE has been dequeued.
        // Cancellation followed immediately by another wait must defer rearm.
        if (state.removing)
        {
            return;
        }
        if (const auto error = enable_notifications(id, state))
        {
            if (inserted)
            {
                current_.erase(fd);
                live_.erase(id);
            }
            check(error, "ProcessSocketNotifications register");
        }
    }

    void start_drain() noexcept override
    {
        draining_ = true;
    }

    bool completion_io() const noexcept override
    {
        return overlapped_;
    }

    bool submit(socket_io& operation) override
    {
        const auto [it, inserted] = attached_.insert(operation.fd);
        if (inserted)
        {
            const auto handle = reinterpret_cast<HANDLE>(operation.fd);
            if (CreateIoCompletionPort(handle, port_, 0, 0) != port_
                || !SetFileCompletionNotificationModes(handle, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS))
            {
                attached_.erase(it);
                return false;
            }
        }
        operation.buffer = {operation.size, static_cast<char*>(operation.data)};
        const auto slot = operations_.emplace(&operation.overlapped, &operation).first;
        DWORD transferred = 0;
        if (start(operation, transferred) == 0)
        {
            // Registration above sets FILE_SKIP_COMPLETION_PORT_ON_SUCCESS, even
            // if a pre-connect hook has already set it. There is no packet to drain.
            operations_.erase(slot);
            operation.result = result_for(operation, transferred, 0, operation.receive_flags);
            return false;
        }
        const int error = WSAGetLastError();
        if (error == WSA_IO_PENDING)
        {
            return true;
        }
        operations_.erase(slot);
        if (error != WSAEOPNOTSUPP && error != WSAENOPROTOOPT && error != WSAEWOULDBLOCK)
        {
            operation.result = result_for(operation, transferred, error, operation.receive_flags);
        }
        else if (operation.accepted != invalid_socket)
        {
            ::closesocket(operation.accepted);
        }
        return false;
    }

    void cancel(socket_io& operation) noexcept override
    {
        ::CancelIoEx(reinterpret_cast<HANDLE>(operation.fd), &operation.overlapped);
    }

    void remove(native_socket_type fd) noexcept override
    {
        const auto it = current_.find(fd);
        if (it == current_.end())
        {
            return;
        }
        const auto id = it->second;
        auto& state = live_.at(id);
        state.interests = 0;
        state.token = 0;
        if (state.removing)
        {
            return;
        }
        state.removing = true;
        registration_info info{fd, reinterpret_cast<void*>(id), 0, remove_registration, 0, 0};
        const auto result = process_(port_, 1, &info, 0, 0, nullptr, nullptr);
        if (result || info.registrationResult)
        {
            // Already-closed sockets auto-deregister and do not send REMOVE.
            current_.erase(it);
            live_.erase(id);
        }
    }

    void forget(native_socket_type fd) noexcept override
    {
        attached_.erase(fd);
        // closesocket auto-deregisters without promising a REMOVE packet. Drop
        // local ownership before handle reuse; monotonic keys reject late packets.
        const auto it = current_.find(fd);
        if (it != current_.end())
        {
            live_.erase(it->second);
            current_.erase(it);
        }
    }

    std::size_t wait(std::span<poll_event> events, poll_timeout timeout) override
    {
        if (events.empty())
        {
            return 0;
        }
        // GetQueuedCompletionStatusEx initializes the entries it returns.
        std::array<OVERLAPPED_ENTRY, 256> entries;
        ULONG received = 0;
        if (!GetQueuedCompletionStatusEx(
                port_,
                entries.data(),
                static_cast<ULONG>(std::min(entries.size(), events.size())),
                &received,
                timeout.milliseconds < 0 ? INFINITE : static_cast<DWORD>(timeout.milliseconds),
                FALSE
            ))
        {
            const auto error = GetLastError();
            if (error == WAIT_TIMEOUT)
            {
                return 0;
            }
            check(error, "GetQueuedCompletionStatusEx");
        }
        std::size_t count = 0;
        DWORD failure = 0;
        for (ULONG i = 0; i < received; ++i)
        {
            const auto& entry = entries[i];
            if (!entry.lpCompletionKey)
            {
                if (const auto pending = operations_.find(entry.lpOverlapped); pending != operations_.end())
                {
                    auto& operation = *pending->second;
                    operations_.erase(pending);
                    operation.complete(overlapped_result(operation, entry.dwNumberOfBytesTransferred));
                }
                continue; // Socket I/O or PostQueuedCompletionStatus wakeup.
            }
            const auto it = live_.find(entry.lpCompletionKey);
            if (it == live_.end())
            {
                continue;
            }
            const auto flags = entry.dwNumberOfBytesTransferred;
            if (flags & removed)
            {
                auto& state = it->second;
                if (state.interests && !draining_)
                {
                    // REMOVE is the last notification for this key until re-registration.
                    const auto error = enable_notifications(entry.lpCompletionKey, state);
                    if (!error)
                    {
                        state.removing = false;
                        continue;
                    }
                    if (!failure)
                    {
                        failure = error;
                    }
                }
                const auto current = current_.find(state.fd);
                if (current != current_.end() && current->second == entry.lpCompletionKey)
                {
                    current_.erase(current);
                }
                live_.erase(it);
                continue;
            }
            if (it->second.removing)
            {
                continue;
            }
            events[count++] = {
                it->second.token,
                bool(flags & (input | hangup)),
                bool(flags & output),
                bool(flags & (error_event | hangup))
            };
        }
        check(failure, "ProcessSocketNotifications rearm");
        return count;
    }

    void wake() noexcept override
    {
        PostQueuedCompletionStatus(port_, 0, 0, nullptr);
    }
};
} // namespace

std::unique_ptr<poller_backend> make_iocp_poller()
{
    return std::make_unique<iocp_poller>();
}
} // namespace pace
#else
namespace pace
{
std::unique_ptr<poller_backend> make_iocp_poller()
{
    throw std::system_error(std::make_error_code(std::errc::not_supported), "IOCP requires Windows");
}
} // namespace pace
#endif
