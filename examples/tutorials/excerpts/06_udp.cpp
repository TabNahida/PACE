// The excerpts of tutorial chapter 6 (docs/tutorial/06-udp.md), compiled by scripts/check_snippets.py.
#include <pace/net.hpp>
#include <pace/runtime.hpp>

void send_only()
{
    // [doc:tutorial-udp-send]
    auto sent = pace::udp::send({"127.0.0.1", 9091}, pace::as_bytes("notification"));
    // [doc:end]
    (void)sent;
}

pace::task<void> async_request()
{
    // [doc:tutorial-udp-async-exchange]
    auto packet = co_await pace::udp::async_exchange({"127.0.0.1", 9091}, pace::as_bytes("hello"));
    // [doc:end]
    (void)packet;
}
