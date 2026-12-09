#pragma once

#include <pace/runtime/task.hpp>

#include <filesystem>
#include <memory>

namespace pace
{
class io_context;

/// Watches one filename in an existing directory, including creation, writes, removal and replacement.
/// Events can coalesce. Arm the watch before reading the file, then re-read it after each notification.
/// The parent directory must remain in place. The file itself may be absent at construction.
class file_watch
{
public:
    file_watch(io_context& io, const std::filesystem::path& file);
    ~file_watch();
    file_watch(const file_watch&) = delete;
    file_watch& operator=(const file_watch&) = delete;

    /// One wait at a time on the owning context. Cancelling a wait leaves the subscription active.
    task<void> wait();
    /// Idempotent. Wakes a pending wait with operation_canceled. Close/destroy on the owner or while idle.
    void close() noexcept;

private:
    struct implementation;
    std::shared_ptr<implementation> impl_;
};

/// Watches the entries of an existing directory, not recursively: creation, removal and renames of entries (into,
/// out of and within the directory) and writes to regular files in it. Events can coalesce and a wake can be
/// spurious. Arm the watch before listing the directory, then list it again after each notification.
/// Removing the directory, or renaming it on Linux, macOS and FreeBSD, makes a later wait throw std::system_error
/// with errc::no_such_file_or_directory (waits before it can report the changes that preceded it) and closes the watch.
class directory_watch
{
public:
    directory_watch(io_context& io, const std::filesystem::path& directory);
    ~directory_watch();
    directory_watch(const directory_watch&) = delete;
    directory_watch& operator=(const directory_watch&) = delete;

    /// One wait at a time on the owning context. Cancelling a wait leaves the subscription active.
    task<void> wait();
    /// Idempotent. Wakes a pending wait with operation_canceled. Close/destroy on the owner or while idle.
    void close() noexcept;

private:
    struct implementation;
    std::shared_ptr<implementation> impl_;
};
} // namespace pace
