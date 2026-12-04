#pragma once

#include <pace/runtime/channel.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "support/pace_test.hpp"

namespace pace::test
{
template <byte_stream Stream>
task<void> tls_duplex_echo(Stream& client, Stream& server)
{
    using namespace std::chrono_literals;
    const std::string payload(128 * 1024, 'x');
    auto exchange = [&]() -> task<void>
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                (void)group.spawn(
                    [&]() -> task<void>
                    {
                        channel<std::string> chunks(server.context(), 1);
                        co_await with_task_group(
                            [&](task_group& pumps) -> task<void>
                            {
                                (void)pumps.spawn(
                                    [&]() -> task<void>
                                    {
                                        for (std::array<char, 4096> buffer{};;)
                                        {
                                            const auto size = co_await server.read_some(as_writable_bytes(buffer));
                                            if (!size)
                                            {
                                                chunks.close();
                                                co_return;
                                            }
                                            co_await chunks.send(std::string(buffer.data(), size));
                                        }
                                    }
                                );
                                while (auto data = co_await chunks.receive())
                                {
                                    co_await write(server, *data);
                                }
                                co_await server.shutdown_write();
                                co_await pumps.join();
                            }
                        );
                    }
                );
                auto reader = group.spawn(
                    [&]() -> task<void>
                    {
                        require(
                            pace::as_string_view(co_await read_exact(client, payload.size())) == payload,
                            "wrong duplex TLS echo"
                        );
                        std::array<std::byte, 1> eof{};
                        require(co_await client.read_some(eof) == 0, "missing TLS close_notify");
                    }
                );
                // The peer cannot answer before the write. Ensure the read starts first.
                co_await client.context().yield();
                bool rejected = false;
                try
                {
                    (void)co_await client.read_some({});
                }
                catch (const std::logic_error&)
                {
                    rejected = true;
                }
                require(rejected, "TLS accepted two concurrent reads");
                co_await write(client, payload);
                co_await client.shutdown_write();
                co_await std::move(reader);
                co_await group.join();
            }
        );
    };
    co_await with_deadline(deadline::after(5s), exchange());
}
} // namespace pace::test
