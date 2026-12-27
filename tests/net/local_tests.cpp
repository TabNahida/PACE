#include <pace/net/local.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <cstdlib>
#include <fstream>
#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace
{
using namespace std::chrono_literals;
using namespace pace;
using pace::test::require;
static_assert(byte_stream<local::stream>);

#if defined(_WIN32)
TEST_CASE("local stream support is explicit on Windows")
{
    CHECK_FALSE(local::supported());
    CHECK_FALSE(local::peer_credentials_supported());
    io_context io;
    CHECK_THROWS_AS(local::listen(io, "test"), std::system_error);
    CHECK_THROWS_AS(run([]() -> task<void> { (void)co_await local::connect("test"); }), std::system_error);
}
#else
struct socket_directory
{
    char path[32] = "/tmp/pace-local-XXXXXX";

    socket_directory()
    {
        require(::mkdtemp(path) != nullptr, "create private socket directory");
    }

    ~socket_directory()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    std::string name() const
    {
        return std::string(path) + "/service";
    }
};

TEST_CASE("local listeners own only the socket they created")
{
    socket_directory dir;
    auto path = dir.name();
    io_context io;
    CHECK(local::supported());
    CHECK_THROWS_AS(local::listen(io, "relative"), std::invalid_argument);
    CHECK_THROWS_AS(local::listen(io, path + std::string(160, 'x')), std::invalid_argument);
    CHECK_THROWS_AS(local::listen(io, path + std::string("\0x", 2)), std::invalid_argument);
    CHECK_THROWS_AS(local::listen(io, path, 0), std::invalid_argument);
    std::ofstream(path) << "data";
    CHECK_THROWS_AS(local::listen(io, path), std::system_error);
    CHECK(std::filesystem::file_size(path) == 4);
    std::filesystem::remove(path);
    auto first = local::listen(io, path);
    CHECK_THROWS_AS(local::listen(io, path), std::system_error);
    auto owner = std::move(first);
    first.close();
    CHECK(std::filesystem::is_socket(path));
    std::filesystem::rename(path, path + ".old");
    auto replacement = local::listen(io, path);
    owner.close();
    CHECK(std::filesystem::is_socket(path));
    auto another = local::listen(io, path + ".other");
    another = std::move(replacement);
    CHECK_FALSE(std::filesystem::exists(path + ".other"));
    another.close();
    another.close();
    CHECK_FALSE(std::filesystem::exists(path));
}

TEST_CASE("local byte streams expose peer identity and isolate concurrent clients")
{
    socket_directory dir;
    auto path = dir.name();
    run(
        [&]() -> task<void>
        {
            auto listener = local::listen(path);
            auto a = co_await local::connect(path);
            auto b = co_await local::connect(path);
            auto first = co_await listener.accept();
            auto second = co_await listener.accept();
            listener.close();
            for (auto* peer : {&a, &first, &b, &second})
            {
                if (local::peer_credentials_supported())
                {
                    auto identity = peer->peer_credentials();
                    require(identity.uid == ::geteuid() && identity.gid == ::getegid(), "peer credentials");
                }
                else
                {
                    bool unsupported = false;
                    try
                    {
                        (void)peer->peer_credentials();
                    }
                    catch (const std::system_error& error)
                    {
                        unsupported = error.code() == std::errc::operation_not_supported;
                    }
                    require(unsupported, "unsupported credentials");
                }
            }
            co_await a.write_all(as_bytes("a"));
            co_await b.write_all(as_bytes("b"));
            co_await a.shutdown_write();
            std::array<std::byte, 1> byte{};
            co_await second.read_exact(byte);
            require(as_string_view(byte) == "b", "second client");
            co_await first.read_exact(byte);
            require(as_string_view(byte) == "a", "first client");
            require((co_await first.read_some(byte)) == 0, "half close");
            co_await write(first, "r");
            co_await a.read_exact(byte);
            require(as_string_view(byte) == "r", "reply after half close");
            a.close();
            bool failed = false;
            try
            {
                (void)a.peer_credentials();
            }
            catch (const std::system_error& error)
            {
                failed = error.code() == std::errc::bad_file_descriptor;
            }
            require(failed, "closed streams have no identity");
        }
    );
}

TEST_CASE("local accept deadlines and cancellation permit reuse and close wakes the waiter")
{
    socket_directory dir;
    auto path = dir.name();
    run(
        [&](io_context& io) -> task<void>
        {
            auto listener = local::listen(path);
            bool expired = false;
            try
            {
                (void)co_await with_deadline(deadline::after(10ms), listener.accept());
            }
            catch (const std::system_error& error)
            {
                expired = error.code() == std::errc::timed_out;
            }
            require(expired, "accept deadline");
            for (bool close : {false, true})
            {
                cancellation_source cancel;
                co_await with_task_group(
                    [&](task_group& group) -> task<void>
                    {
                        (void)group.spawn(
                            [&]() -> task<void>
                            {
                                co_await io.sleep_for(5ms);
                                if (close)
                                {
                                    listener.close();
                                }
                                else
                                {
                                    cancel.request_cancellation();
                                }
                            }
                        );
                        bool cancelled = false;
                        try
                        {
                            (void)co_await with_cancellation(cancel.token(), listener.accept());
                        }
                        catch (const std::system_error& error)
                        {
                            cancelled = error.code() == std::errc::operation_canceled;
                        }
                        require(cancelled, "pending accept cancelled");
                    }
                );
                if (!close)
                {
                    auto client = co_await local::connect(path);
                    auto peer = co_await listener.accept();
                    require(client.is_open() && peer.is_open(), "accept after cancellation");
                }
            }
        }
    );
}

TEST_CASE("local writer observes disconnect during a blocked write")
{
    socket_directory dir;
    run(
        [&](io_context& io) -> task<void>
        {
            auto listener = local::listen(dir.name());
            auto client = co_await local::connect(dir.name());
            auto peer = co_await listener.accept();
            std::vector<std::byte> data(4 * 1024 * 1024);
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(
                        [&]() -> task<void>
                        {
                            co_await io.sleep_for(5ms);
                            peer.close();
                        }
                    );
                    bool disconnected = false;
                    try
                    {
                        co_await client.write_all(data);
                    }
                    catch (const std::system_error& e)
                    {
                        disconnected = e.code() == std::errc::broken_pipe || e.code() == std::errc::connection_reset
                                       || e.code() == std::errc::not_connected;
                    }
                    require(disconnected, "disconnect during local write");
                }
            );
        }
    );
}
#endif
} // namespace
