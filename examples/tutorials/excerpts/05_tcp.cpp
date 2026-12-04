// The excerpts of tutorial chapter 5 (docs/tutorial/05-tcp.md), compiled by scripts/check_snippets.py.
#include <pace/net.hpp>
#include <pace/runtime.hpp>

pace::task<void> one_shot()
{
    // [doc:tutorial-tcp-async-exchange]
    auto reply = co_await pace::tcp::async_exchange({"127.0.0.1", 9090}, pace::as_bytes("ping"), 4);
    // [doc:end]
    (void)reply;
}

pace::task<void> keep_the_socket()
{
    // [doc:tutorial-tcp-connect]
    auto socket = co_await pace::tcp::connect({"127.0.0.1", 9090});
    co_await pace::write(socket, "ping");
    auto reply = co_await pace::read_exact(socket, 4);
    co_await socket.close_gracefully();
    // [doc:end]
    (void)reply;
}
