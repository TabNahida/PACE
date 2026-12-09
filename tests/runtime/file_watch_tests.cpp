#include <pace/runtime.hpp>
#include "support/pace_test.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>

using namespace std::chrono_literals;

namespace
{
namespace fs = std::filesystem;
using pace::test::require;

struct scratch_directory
{
    fs::path path;

    scratch_directory()
    {
        std::random_device random;
        do
        {
            path = fs::temp_directory_path() / ("pace-watch-" + std::to_string(random()));
        } while (!fs::create_directory(path));
    }

    ~scratch_directory()
    {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void write_file(const fs::path& path, std::string_view contents)
{
    std::ofstream output;
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.open(path, std::ios::binary | std::ios::trunc);
    output << contents;
    output.close();
}

pace::task<void> expect_change(pace::file_watch& watch)
{
    co_await pace::with_deadline(pace::deadline::after(3s), watch.wait());
}
} // namespace

TEST_CASE("file watch follows a filename through replacement, removal and recreation")
{
    scratch_directory temp;
    const auto file = temp.path / "config";
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::file_watch watch(io, file);
            write_file(file, "first");
            co_await expect_change(watch);
            const auto replacement = temp.path / "new-config";
            write_file(replacement, "second");
            fs::rename(replacement, file);
            co_await expect_change(watch);
            write_file(file, "changed in place");
            co_await expect_change(watch);
            fs::remove(file);
            co_await expect_change(watch);
            write_file(file, "recreated");
            co_await expect_change(watch);
        }
    );
}

TEST_CASE("file watch filters sibling writes and can wait again after timeout")
{
    scratch_directory temp;
    const auto file = temp.path / "config";
    write_file(file, "initial");
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::file_watch watch(io, file);
            write_file(temp.path / "sibling", "unrelated");
            auto result = co_await pace::as_result(pace::with_deadline(pace::deadline::after(50ms), watch.wait()));
            require(result.error() == std::errc::timed_out, "sibling event does not complete wait");
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    bool started = false;
                    auto waiter = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            started = true;
                            co_await expect_change(watch);
                        }
                    );
                    while (!started)
                    {
                        co_await io.yield();
                    }
                    bool rejected = false;
                    try
                    {
                        co_await watch.wait();
                    }
                    catch (const std::logic_error&)
                    {
                        rejected = true;
                    }
                    require(rejected, "concurrent wait rejected");
                    write_file(file, "updated");
                    co_await std::move(waiter);
                }
            );
        }
    );
}

TEST_CASE("closing and destroying a watch cancels pending and unstarted waits")
{
    scratch_directory temp;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto watch = std::make_unique<pace::file_watch>(io, temp.path / "config");
            auto delayed = watch->wait();
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    bool started = false;
                    auto waiter = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            started = true;
                            auto result = co_await pace::as_result(watch->wait());
                            require(result.error() == std::errc::operation_canceled, "pending wait cancelled");
                        }
                    );
                    while (!started)
                    {
                        co_await io.yield();
                    }
                    watch->close();
                    watch->close();
                    watch.reset();
                    co_await std::move(waiter);
                }
            );
            auto result = co_await pace::as_result(std::move(delayed));
            require(result.error() == std::errc::operation_canceled, "unstarted wait survives destruction");
        }
    );
}

namespace
{
// Generous: a loaded CI machine can deliver a notification late, but never loses it.
constexpr auto change_deadline = 10s;

pace::task<void> expect_change(pace::directory_watch& watch)
{
    co_await pace::with_deadline(pace::deadline::after(change_deadline), watch.wait());
}

// Consumes the notifications still queued from earlier changes (one change can wake more than once), so that the
// next wake comes from the next change. Returns once the watch stays quiet for a short while.
pace::task<void> settle(pace::directory_watch& watch)
{
    for (int round = 0; round < 100; ++round)
    {
        auto result = co_await pace::as_result(pace::with_deadline(pace::deadline::after(100ms), watch.wait()));
        if (!result)
        {
            require(result.error() == std::errc::timed_out, "a settling wait only times out");
            co_return;
        }
    }
    require(false, "the directory watch keeps waking without changes");
}

// Waits until the watch reports that its directory is gone, accepting the wakes of the changes before it.
template <class Watch>
pace::task<void> expect_directory_gone(Watch& watch)
{
    for (int round = 0; round < 1000; ++round)
    {
        auto result =
            co_await pace::as_result(pace::with_deadline(pace::deadline::after(change_deadline), watch.wait()));
        if (!result)
        {
            require(result.error() == std::errc::no_such_file_or_directory, "removal ends the watch");
            auto after = co_await pace::as_result(watch.wait());
            require(after.error() == std::errc::operation_canceled, "the ended watch is closed");
            co_return;
        }
    }
    require(false, "the directory watch never reported the removal");
}

std::string entry_name(int index)
{
    auto digits = std::to_string(index);
    return "entry-" + std::string(3 - digits.size(), '0') + digits + ".toml";
}
} // namespace

TEST_CASE("directory watch reports creation, writes, renames and removal of its entries")
{
    scratch_directory temp;
    const auto directory = temp.path / "conf.d";
    const auto outside = temp.path / "outside";
    fs::create_directory(directory);
    fs::create_directory(outside);
    write_file(directory / "10-base.toml", "base");
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::directory_watch watch(io, directory);
            write_file(outside / "40-moved-in.toml", "written elsewhere");
            auto unrelated = co_await pace::as_result(pace::with_deadline(pace::deadline::after(200ms), watch.wait()));
            require(unrelated.error() == std::errc::timed_out, "a write outside the directory is not reported");

            write_file(directory / "10-base.toml", "base, changed in place");
            co_await expect_change(watch);
            co_await settle(watch);

            write_file(directory / "20-drop-in.toml", "created after the watch was armed");
            co_await expect_change(watch);
            co_await settle(watch);

            write_file(directory / "20-drop-in.toml", "the new drop-in changed in place");
            co_await expect_change(watch);
            co_await settle(watch);

            fs::rename(directory / "20-drop-in.toml", directory / "30-renamed.toml");
            co_await expect_change(watch);
            co_await settle(watch);

            write_file(directory / "30-renamed.toml", "the renamed drop-in changed in place");
            co_await expect_change(watch);
            co_await settle(watch);

            fs::rename(outside / "40-moved-in.toml", directory / "40-moved-in.toml");
            co_await expect_change(watch);
            co_await settle(watch);

            fs::rename(directory / "10-base.toml", outside / "10-base.toml");
            co_await expect_change(watch);
            co_await settle(watch);

            fs::remove(directory / "30-renamed.toml");
            co_await expect_change(watch);
            co_await settle(watch);

            fs::create_directory(directory / "50-subdirectory");
            co_await expect_change(watch);
            co_await settle(watch);

            // Replacement by rename, the usual way to update a configuration file atomically.
            write_file(outside / "replacement", "replacement");
            fs::rename(outside / "replacement", directory / "40-moved-in.toml");
            co_await expect_change(watch);
        }
    );
}

TEST_CASE("directory watch coalesces a burst of changes and keeps reporting after it")
{
    scratch_directory temp;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::directory_watch watch(io, temp.path);
            for (int index = 0; index < 40; ++index)
            {
                write_file(temp.path / entry_name(index), "burst");
            }
            co_await expect_change(watch);
            co_await settle(watch);
            write_file(temp.path / entry_name(3), "after the burst");
            co_await expect_change(watch);
        }
    );
}

TEST_CASE("directory watch follows writes in a directory with many entries")
{
    scratch_directory temp;
    constexpr int count = 200; // More files than the vnode backends subscribe to individually.
    for (int index = 0; index < count; ++index)
    {
        write_file(temp.path / entry_name(index), "initial");
    }
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::directory_watch watch(io, temp.path);

            write_file(temp.path / entry_name(0), "first in name order, changed in place");
            co_await expect_change(watch);
            co_await settle(watch);

            write_file(temp.path / "zzz-last.toml", "created");
            co_await expect_change(watch);
            co_await settle(watch);

            fs::rename(temp.path / entry_name(150), temp.path / (entry_name(150) + ".disabled"));
            co_await expect_change(watch);
            co_await settle(watch);

            // Removing entries moves later names into the files whose content writes every backend observes.
            for (int index = 0; index < 150; ++index)
            {
                fs::remove(temp.path / entry_name(index));
            }
            co_await expect_change(watch);
            co_await settle(watch);
            write_file(temp.path / entry_name(180), "changed in place");
            co_await expect_change(watch);
        }
    );
}

TEST_CASE("removing the watched directory ends a directory watch")
{
    scratch_directory temp;
    const auto directory = temp.path / "conf.d";
    fs::create_directory(directory);
    write_file(directory / "10-base.toml", "base");
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::directory_watch watch(io, directory);
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    bool started = false;
                    auto waiter = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            started = true;
                            co_await expect_directory_gone(watch);
                        }
                    );
                    while (!started)
                    {
                        co_await io.yield();
                    }
                    fs::remove_all(directory);
                    co_await std::move(waiter);
                }
            );
        }
    );
}

TEST_CASE("removing the parent directory ends a file watch")
{
    scratch_directory temp;
    const auto directory = temp.path / "conf.d";
    fs::create_directory(directory);
    write_file(directory / "config", "watched");
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::file_watch watch(io, directory / "config");
            fs::remove_all(directory);
            co_await expect_directory_gone(watch);
        }
    );
}

#ifndef _WIN32
TEST_CASE("renaming the watched directory ends a directory watch on POSIX systems")
{
    scratch_directory temp;
    const auto directory = temp.path / "conf.d";
    fs::create_directory(directory);
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            pace::directory_watch watch(io, directory);
            fs::rename(directory, temp.path / "conf.d.old");
            co_await expect_directory_gone(watch);
        }
    );
}
#endif

TEST_CASE("directory watch waits can time out, be rejected while one is pending, and be cancelled")
{
    scratch_directory temp;
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            auto watch = std::make_unique<pace::directory_watch>(io, temp.path);
            auto timed_out = co_await pace::as_result(pace::with_deadline(pace::deadline::after(50ms), watch->wait()));
            require(timed_out.error() == std::errc::timed_out, "a quiet directory does not complete the wait");
            write_file(temp.path / "after-timeout", "created");
            co_await expect_change(*watch);
            co_await settle(*watch);

            auto delayed = watch->wait();
            co_await pace::with_task_group(
                [&](pace::task_group& group) -> pace::task<void>
                {
                    bool started = false;
                    auto waiter = group.spawn(
                        [&]() -> pace::task<void>
                        {
                            started = true;
                            auto result = co_await pace::as_result(watch->wait());
                            require(result.error() == std::errc::operation_canceled, "pending wait cancelled");
                        }
                    );
                    while (!started)
                    {
                        co_await io.yield();
                    }
                    bool rejected = false;
                    try
                    {
                        co_await watch->wait();
                    }
                    catch (const std::logic_error&)
                    {
                        rejected = true;
                    }
                    require(rejected, "concurrent wait rejected");
                    watch->close();
                    watch->close();
                    watch.reset();
                    co_await std::move(waiter);
                }
            );
            auto result = co_await pace::as_result(std::move(delayed));
            require(result.error() == std::errc::operation_canceled, "unstarted wait survives destruction");
        }
    );
}

TEST_CASE("directory watch rejects paths that are not directories")
{
    scratch_directory temp;
    write_file(temp.path / "regular", "not a directory");
    pace::run(
        [&](pace::io_context& io) -> pace::task<void>
        {
            const auto failure = [&](const fs::path& path)
            {
                try
                {
                    pace::directory_watch watch(io, path);
                }
                catch (const std::system_error& error)
                {
                    return error.code();
                }
                return std::error_code{};
            };
            require(failure(temp.path / "missing") == std::errc::no_such_file_or_directory, "missing directory");
            require(failure(temp.path / "regular") == std::errc::not_a_directory, "regular file");
            bool rejected = false;
            try
            {
                pace::directory_watch watch(io, fs::path());
            }
            catch (const std::invalid_argument&)
            {
                rejected = true;
            }
            require(rejected, "empty path rejected");
            co_return;
        }
    );
}
