// The excerpts of tutorial chapter 15 (docs/tutorial/15-socks5.md), compiled by scripts/check_snippets.py.
#include <pace/proxy.hpp>
#include <pace/runtime.hpp>

pace::task<void> associate()
{
    // [doc:tutorial-socks5-udp]
    pace::udp::socket socket(pace::this_context(), {"127.0.0.1", 0});
    auto local = socket.local_endpoint();
    auto control = co_await pace::proxy::open(
        {"127.0.0.1", 1080},
        pace::proxy::command::udp_associate,
        {local.address, local.port}
    );
    auto association = co_await pace::proxy::udp_association::attach(std::move(control), std::move(socket));
    // [doc:end]
}
