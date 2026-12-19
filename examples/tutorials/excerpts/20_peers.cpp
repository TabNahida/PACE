// The excerpts of tutorial chapter 20, compiled by scripts/check_snippets.py.
#include <pace/pace.hpp>

#include <functional>
#include <utility>

using namespace pace;

// [doc:tutorial-peers-connect]
using exchange_peers = std::function<task<p2p::description>(const p2p::description&)>;

task<p2p::udp_session> direct(udp::socket socket, p2p::ice_role role, exchange_peers exchange)
{
    auto local = co_await p2p::gather(socket);
    auto peer = co_await exchange(local);
    co_return co_await p2p::open_udp(std::move(socket), std::move(local), std::move(peer), role);
}

// [doc:end]

// [doc:tutorial-peers-channel]
task<void> send_position(webrtc::sctp_association& association)
{
    webrtc::data_channel_options delivery{.ordered = false, .max_retransmits = 0};
    auto channel = co_await association.open("position", "xy", delivery);
    co_await channel.send_text("18,42");
    co_await channel.close();
}

// [doc:end]

// [doc:tutorial-peers-pumps]
task<void> publish(
    p2p::udp_session& ice,
    std::shared_ptr<const crypto::credentials> identity,
    webrtc::data_description local,
    webrtc::data_description peer
)
{
    co_await with_task_group(
        [&](task_group& paths) -> task<void>
        {
            auto checks = paths.spawn(ice.run());
            auto dtls = co_await webrtc::open_dtls(ice, identity, local, peer);
            webrtc::sctp_association association(dtls, local, peer);
            co_await with_task_group(
                [&](task_group& data) -> task<void>
                {
                    auto pump = data.spawn(association.run());
                    co_await send_position(association);
                    association.stop();
                    co_await std::move(pump);
                }
            );
            co_await dtls.close();
            co_await ice.shutdown();
            co_await std::move(checks);
        }
    );
}

// [doc:end]
