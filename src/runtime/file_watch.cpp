#include <pace/runtime/file_watch.hpp>
#include <pace/runtime/io_context.hpp>
#include "runtime/owned_wait.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/inotify.h>
#else
#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <sys/event.h>
#include <sys/resource.h>

#include <dirent.h>
#endif
#endif

namespace pace
{
namespace
{
[[noreturn]] void watch_error(const char* operation)
{
#ifdef _WIN32
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
#else
    throw std::system_error(errno, std::generic_category(), operation);
#endif
}

[[noreturn]] void directory_gone()
{
    throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory), "watched directory");
}

#ifndef _WIN32
void close_fd(int& fd) noexcept
{
    if (fd >= 0)
    {
        ::close(std::exchange(fd, -1));
    }
}
#endif

#if !defined(_WIN32) && !defined(__linux__)
class descriptor
{
public:
    descriptor() = default;

    explicit descriptor(int fd) noexcept
        : fd_(fd)
    {
    }

    descriptor(const descriptor&) = delete;
    descriptor& operator=(const descriptor&) = delete;

    descriptor(descriptor&& other) noexcept
        : fd_(std::exchange(other.fd_, -1))
    {
    }

    descriptor& operator=(descriptor&& other) noexcept
    {
        if (this != &other)
        {
            close_fd(fd_);
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    ~descriptor()
    {
        close_fd(fd_);
    }

    int get() const noexcept
    {
        return fd_;
    }

private:
    int fd_ = -1;
};

// A regular file of a watched directory with its own vnode subscription, for content writes.
struct watched_file
{
    std::string name;
    dev_t device{};
    ino_t inode{};
    descriptor fd;
};

// Bounds the descriptors one directory watch holds for content writes: one per regular file, in name order.
constexpr std::size_t max_watched_files = 64;
// Descriptors below the soft RLIMIT_NOFILE that a directory watch leaves to the rest of the process.
constexpr rlim_t reserved_descriptors = 64;

// The lowest descriptor number a directory watch does not keep for a file, below the soft RLIMIT_NOFILE.
int descriptor_ceiling() noexcept
{
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) < 0 || limit.rlim_cur == RLIM_INFINITY
        || limit.rlim_cur > static_cast<rlim_t>(std::numeric_limits<int>::max()))
    {
        return std::numeric_limits<int>::max();
    }
    return static_cast<int>(limit.rlim_cur - std::min(reserved_descriptors, limit.rlim_cur / 2));
}

bool contains(const std::vector<int>& values, int value) noexcept
{
    return std::find(values.begin(), values.end(), value) != values.end();
}
#endif

// One name in a directory (file_watch), or every entry of a directory (directory_watch, empty name).
struct watch_state
{
    io_context& io;
    std::filesystem::path name;
    bool closed = false;
    bool waiting = false;

    watch_state(io_context& context, std::filesystem::path filename)
        : io(context)
        , name(std::move(filename))
    {
    }

    watch_state(const watch_state&) = delete;
    watch_state& operator=(const watch_state&) = delete;
    watch_state(watch_state&&) = delete;
    watch_state& operator=(watch_state&&) = delete;

    bool whole_directory() const noexcept
    {
        return name.empty();
    }

#ifdef _WIN32
    HANDLE directory = INVALID_HANDLE_VALUE;
    OVERLAPPED request{};
    alignas(DWORD) std::array<std::byte, 16384> buffer{};
    bool pending = false;
    bool armed = false;

    // How a pending or new request fails once its directory is deleted or marked for deletion.
    static bool removal_error(DWORD error) noexcept
    {
        return error == ERROR_ACCESS_DENIED || error == ERROR_DELETE_PENDING || error == ERROR_FILE_NOT_FOUND
               || error == ERROR_PATH_NOT_FOUND;
    }

    void arm()
    {
        const HANDLE event = request.hEvent;
        request = {};
        request.hEvent = event;
        if (!ResetEvent(event))
        {
            watch_error("reset file watch event");
        }
        DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE
                       | FILE_NOTIFY_CHANGE_ATTRIBUTES;
        if (whole_directory())
        {
            filter |= FILE_NOTIFY_CHANGE_DIR_NAME;
        }
        if (!ReadDirectoryChangesW(
                directory,
                buffer.data(),
                static_cast<DWORD>(buffer.size()),
                FALSE,
                filter,
                nullptr,
                &request,
                nullptr
            ))
        {
            const DWORD error = GetLastError();
            if (armed && removal_error(error))
            {
                directory_gone();
            }
            throw std::system_error(static_cast<int>(error), std::system_category(), "ReadDirectoryChangesW");
        }
        pending = true;
        armed = true;
    }

    void open(const std::filesystem::path& path)
    {
        directory = CreateFileW(
            path.c_str(),
            FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr
        );
        if (directory == INVALID_HANDLE_VALUE)
        {
            watch_error("open watched directory");
        }
        BY_HANDLE_FILE_INFORMATION information{};
        if (!GetFileInformationByHandle(directory, &information))
        {
            watch_error("inspect watched directory");
        }
        if (!(information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        {
            throw std::system_error(std::make_error_code(std::errc::not_a_directory), "watched directory");
        }
        request.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!request.hEvent)
        {
            watch_error("create file watch event");
        }
        arm();
    }

    void close_native() noexcept
    {
        if (pending)
        {
            CancelIoEx(directory, &request);
            DWORD bytes{};
            // The kernel owns both request and buffer until completion, including after cancellation.
            GetOverlappedResult(directory, &request, &bytes, TRUE);
            pending = false;
        }
        if (directory != INVALID_HANDLE_VALUE)
        {
            CloseHandle(std::exchange(directory, INVALID_HANDLE_VALUE));
        }
        if (request.hEvent)
        {
            SetEvent(request.hEvent);
        }
    }

    bool consume()
    {
        DWORD size{};
        const BOOL success = GetOverlappedResult(directory, &request, &size, FALSE);
        pending = false;
        if (!success)
        {
            const DWORD error = GetLastError();
            if (removal_error(error))
            {
                directory_gone();
            }
            if (error != ERROR_NOTIFY_ENUM_DIR)
            {
                throw std::system_error(static_cast<int>(error), std::system_category(), "complete file watch");
            }
        }
        // Lost records require a rescan. A directory watch reports every record.
        bool changed = !success || size == 0 || whole_directory();
        for (DWORD offset = 0; !changed && offset < size;)
        {
            const auto* entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data() + offset);
            changed = CompareStringOrdinal(
                          entry->FileName,
                          static_cast<int>(entry->FileNameLength / sizeof(wchar_t)),
                          name.c_str(),
                          static_cast<int>(name.native().size()),
                          TRUE
                      )
                      == CSTR_EQUAL;
            if (!entry->NextEntryOffset)
            {
                break;
            }
            offset += entry->NextEntryOffset;
        }
        // A directory deleted with POSIX semantics stays open but no longer has a name.
        FILE_STANDARD_INFO standard{};
        if (GetFileInformationByHandleEx(directory, FileStandardInfo, &standard, static_cast<DWORD>(sizeof(standard)))
            && standard.DeletePending)
        {
            directory_gone();
        }
        arm();
        return changed;
    }
#else
    int queue = -1;
#if defined(__linux__)
    std::filesystem::path location; // Absolute, to recognise the directory after a queue overflow.
    dev_t device{};
    ino_t inode{};

    void open(const std::filesystem::path& path)
    {
        queue = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (queue < 0)
        {
            watch_error("inotify_init1");
        }
        constexpr auto mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | IN_MODIFY
                              | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
        if (inotify_add_watch(queue, path.c_str(), mask) < 0)
        {
            watch_error("inotify_add_watch");
        }
        location = std::filesystem::absolute(path);
        struct stat information{};
        if (::stat(location.c_str(), &information) < 0)
        {
            watch_error("stat watched directory");
        }
        device = information.st_dev;
        inode = information.st_ino;
    }

    // An overflow can drop IN_DELETE_SELF, IN_MOVE_SELF and IN_IGNORED: look the directory up again instead.
    void check_directory() const
    {
        struct stat information{};
        if (::stat(location.c_str(), &information) < 0 || information.st_dev != device || information.st_ino != inode)
        {
            directory_gone();
        }
    }

    // Drains the queue (bounded, so a writer cannot starve the context), so that a removal queued behind a burst of
    // entry events ends this wait.
    bool consume()
    {
        alignas(inotify_event) std::array<char, 4096> buffer{};
        bool changed = false;
        bool overflow = false;
        for (int batch = 0; batch < 64; ++batch)
        {
            const auto bytes = ::read(queue, buffer.data(), buffer.size());
            if (bytes < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (errno == EAGAIN)
                {
                    break;
                }
                watch_error("read inotify events");
            }
            const auto size = static_cast<std::size_t>(bytes);
            for (std::size_t offset = 0; offset < size;)
            {
                const auto* event = reinterpret_cast<const inotify_event*>(buffer.data() + offset);
                if (event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT))
                {
                    directory_gone();
                }
                overflow |= (event->mask & IN_Q_OVERFLOW) != 0;
                changed |= whole_directory() || (event->len && name.native() == event->name);
                offset += sizeof(inotify_event) + event->len;
            }
        }
        if (overflow)
        {
            check_directory();
        }
        return changed || overflow;
    }
#else
    int directory = -1;
    int file = -1;                   // File watch only.
    std::vector<watched_file> files; // Directory watch only, in name order.
#if defined(O_EVTONLY)
    static constexpr int watch_flags = O_EVTONLY | O_CLOEXEC;
#else
    static constexpr int watch_flags = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
#endif
    static constexpr unsigned file_events =
        NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE;

    void subscribe(int fd, unsigned flags)
    {
        struct kevent event{};
        EV_SET(&event, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, flags, 0, nullptr);
        if (kevent(queue, &event, 1, nullptr, 0, nullptr) < 0)
        {
            watch_error("subscribe vnode");
        }
    }

    // retired: descriptors whose vnode reported deletion, renaming or revocation. A file on such a descriptor is not
    // kept even when the name shows the same inode again, which filesystems that derive inode numbers from the
    // directory entry (msdosfs, exFAT) report for a replacement.
    bool refresh_file(const std::vector<int>& retired = {})
    {
        int next = openat(directory, name.c_str(), watch_flags);
        if (next < 0)
        {
            if (errno != ENOENT)
            {
                watch_error("open watched file");
            }
            const bool disappeared = file >= 0;
            close_fd(file);
            return disappeared;
        }
        try
        {
            struct stat current{};
            struct stat previous{};
            if (fstat(next, &current) < 0 || (file >= 0 && fstat(file, &previous) < 0))
            {
                watch_error("stat watched file");
            }
            if (file >= 0 && !contains(retired, file) && current.st_dev == previous.st_dev
                && current.st_ino == previous.st_ino)
            {
                close_fd(next);
                return false;
            }
            subscribe(next, file_events);
        }
        catch (...)
        {
            close_fd(next);
            throw;
        }
        close_fd(file);
        file = next;
        return true;
    }

    // The names of the entries that can be regular files, in name order.
    std::vector<std::string> list_candidates()
    {
        std::vector<std::string> names;
        const int listing = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (listing < 0)
        {
            if (errno == ENOENT)
            {
                return names; // Removed: the directory's own NOTE_DELETE ends the watch.
            }
            watch_error("list watched directory");
        }
        DIR* stream = fdopendir(listing);
        if (!stream)
        {
            const int error = errno;
            ::close(listing);
            throw std::system_error(error, std::generic_category(), "list watched directory");
        }

        struct closer
        {
            DIR* stream;

            explicit closer(DIR* value) noexcept
                : stream(value)
            {
            }

            closer(const closer&) = delete;
            closer& operator=(const closer&) = delete;
            closer(closer&&) = delete;
            closer& operator=(closer&&) = delete;

            ~closer()
            {
                closedir(stream);
            }
        } close_stream{stream};

        for (;;)
        {
            errno = 0;
            const dirent* entry = readdir(stream);
            if (!entry)
            {
                if (errno != 0)
                {
                    watch_error("list watched directory");
                }
                break;
            }
            const std::string_view entry_name(entry->d_name);
            if (entry_name == "." || entry_name == ".." || (entry->d_type != DT_REG && entry->d_type != DT_UNKNOWN))
            {
                continue;
            }
            names.emplace_back(entry_name);
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    // Keeps one vnode subscription per regular file for the first max_watched_files names, reusing the descriptor
    // of a file that is still the same inode under the same name unless that descriptor is retired (refresh_file).
    // The descriptors that are not reused are closed before new ones are opened, and no descriptor at or above
    // descriptor_ceiling() is kept, so the watch never takes the process's last descriptors.
    void refresh_files(const std::vector<int>& retired = {})
    {
        std::vector<watched_file> next;
        for (auto& candidate : list_candidates())
        {
            if (next.size() == max_watched_files)
            {
                break;
            }
            struct stat information{};
            if (fstatat(directory, candidate.c_str(), &information, AT_SYMLINK_NOFOLLOW) < 0
                || !S_ISREG(information.st_mode))
            {
                continue; // Removed since the listing, or not a regular file.
            }
            const auto known = std::lower_bound(
                files.begin(),
                files.end(),
                candidate,
                [](const watched_file& entry, const std::string& wanted) { return entry.name < wanted; }
            );
            descriptor reused;
            if (known != files.end() && known->name == candidate && known->device == information.st_dev
                && known->inode == information.st_ino && known->fd.get() >= 0 && !contains(retired, known->fd.get()))
            {
                reused = std::move(known->fd);
            }
            next.push_back({std::move(candidate), information.st_dev, information.st_ino, std::move(reused)});
        }
        files.clear(); // Closing the descriptors that are not reused drops their subscriptions.

        const int ceiling = descriptor_ceiling();
        bool exhausted = false;
        for (auto& entry : next)
        {
            if (entry.fd.get() >= 0 || exhausted)
            {
                continue;
            }
            descriptor opened(openat(directory, entry.name.c_str(), watch_flags | O_NOFOLLOW));
            if (opened.get() < 0)
            {
                // Out of descriptors, or removed, replaced by a link or not readable since the listing.
                exhausted = errno == EMFILE || errno == ENFILE;
                continue;
            }
            if (opened.get() >= ceiling)
            {
                exhausted = true; // Leave the remaining descriptors to the process.
                continue;
            }
            struct stat current{};
            if (fstat(opened.get(), &current) < 0 || !S_ISREG(current.st_mode))
            {
                continue;
            }
            subscribe(opened.get(), file_events);
            entry.device = current.st_dev;
            entry.inode = current.st_ino;
            entry.fd = std::move(opened);
        }
        std::erase_if(next, [](const watched_file& entry) { return entry.fd.get() < 0; });
        files = std::move(next);
    }

    void open(const std::filesystem::path& path)
    {
        queue = kqueue();
        if (queue < 0 || fcntl(queue, F_SETFD, FD_CLOEXEC) < 0)
        {
            watch_error("create file watch kqueue");
        }
        directory = ::open(path.c_str(), watch_flags | O_DIRECTORY);
        if (directory < 0)
        {
            watch_error("open watched directory");
        }
        subscribe(directory, NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE);
        if (whole_directory())
        {
            refresh_files();
        }
        else
        {
            refresh_file();
        }
    }

    bool consume()
    {
        std::array<struct kevent, 16> events{};
        timespec now{};
        bool refresh = false;
        bool changed = false;
        std::vector<int> retired;
        for (int batch = 0; batch < 64; ++batch)
        {
            const int count = kevent(queue, nullptr, 0, events.data(), static_cast<int>(events.size()), &now);
            if (count < 0)
            {
                if (errno == EINTR)
                {
                    break;
                }
                watch_error("read vnode events");
            }
            for (int i = 0; i < count; ++i)
            {
                const auto& event = events[static_cast<std::size_t>(i)];
                if (event.flags & EV_ERROR)
                {
                    throw std::system_error(static_cast<int>(event.data), std::generic_category(), "vnode event");
                }
                if (std::cmp_equal(event.ident, directory))
                {
                    if (event.fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))
                    {
                        directory_gone();
                    }
                    refresh = true;
                    changed |= whole_directory();
                }
                else
                {
                    changed = true;
                    if (event.fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))
                    {
                        refresh = true;
                        retired.push_back(static_cast<int>(event.ident));
                    }
                }
            }
            if (std::cmp_less(count, events.size()))
            {
                break;
            }
        }
        if (!refresh)
        {
            return changed;
        }
        if (whole_directory())
        {
            refresh_files(retired);
            return changed;
        }
        return refresh_file(retired) || changed;
    }
#endif
    void close_native() noexcept
    {
        if (queue >= 0)
        {
            io.release_socket(queue);
            close_fd(queue);
        }
#if !defined(__linux__)
        files.clear();
        close_fd(file);
        close_fd(directory);
#endif
    }
#endif

    void close() noexcept
    {
        if (!std::exchange(closed, true))
        {
            close_native();
        }
    }

    ~watch_state()
    {
        close();
#ifdef _WIN32
        if (request.hEvent)
        {
            CloseHandle(request.hEvent);
        }
#endif
    }

    static task<void> wait(std::shared_ptr<watch_state> owner)
    {
        auto& watch = *owner;
        if (io_context::current() != &watch.io)
        {
            throw std::logic_error(
                watch.whole_directory() ? "directory watch must run on its owning io_context"
                                        : "file watch must run on its owning io_context"
            );
        }
        if (watch.waiting)
        {
            throw std::logic_error(
                watch.whole_directory() ? "another directory watch wait is pending"
                                        : "another file watch wait is pending"
            );
        }

        struct guard
        {
            bool& flag;

            explicit guard(bool& value)
                : flag(value)
            {
            }

            guard(const guard&) = delete;
            guard& operator=(const guard&) = delete;
            guard(guard&&) = delete;
            guard& operator=(guard&&) = delete;

            ~guard()
            {
                flag = false;
            }
        } reset{watch.waiting};

        watch.waiting = true;
        while (!watch.closed)
        {
#ifdef _WIN32
            co_await watch.io.wait_handle(watch.request.hEvent);
#else
            co_await owned_wait(watch.io.wait_readable(watch.queue));
#endif
            if (!watch.closed)
            {
                try
                {
                    if (watch.consume())
                    {
                        co_return;
                    }
                }
                catch (...)
                {
                    watch.close();
                    throw;
                }
            }
        }
        throw std::system_error(std::make_error_code(std::errc::operation_canceled));
    }
};

bool contains_null(const std::filesystem::path& path) noexcept
{
    return path.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos;
}
} // namespace

struct file_watch::implementation : watch_state
{
    using watch_state::watch_state;
};

struct directory_watch::implementation : watch_state
{
    using watch_state::watch_state;
};

file_watch::file_watch(io_context& io, const std::filesystem::path& file)
    : impl_(std::make_shared<implementation>(io, file.filename()))
{
    if (impl_->name.empty() || impl_->name == "." || impl_->name == ".." || contains_null(file))
    {
        throw std::invalid_argument("file watch requires a filename");
    }
    impl_->open(file.has_parent_path() ? file.parent_path() : std::filesystem::path("."));
}

file_watch::~file_watch()
{
    close();
}

void file_watch::close() noexcept
{
    impl_->close();
}

task<void> file_watch::wait()
{
    return watch_state::wait(impl_);
}

directory_watch::directory_watch(io_context& io, const std::filesystem::path& directory)
    : impl_(std::make_shared<implementation>(io, std::filesystem::path()))
{
    if (directory.empty() || contains_null(directory))
    {
        throw std::invalid_argument("directory watch requires a directory");
    }
    impl_->open(directory);
}

directory_watch::~directory_watch()
{
    close();
}

void directory_watch::close() noexcept
{
    impl_->close();
}

task<void> directory_watch::wait()
{
    return watch_state::wait(impl_);
}
} // namespace pace
