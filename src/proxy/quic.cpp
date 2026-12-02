#include <pace/proxy/chain.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/quic/engine_impl.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>
#include "http3/pool.hpp"
#include "http3/proxy_client.hpp"
#include "proxy/connect_udp.hpp"

namespace pace::http3
{
namespace
{
struct proxy_packet_policies : quic::default_policies
{
    using packet_io = quic::io::injected;
};

task<void> forward_quic_packets(
    proxy::udp_association& association,
    const proxy::address& target,
    channel<std::string>& output
)
{
    while (auto packet = co_await output.receive())
    {
        if (packet->size() <= association.max_payload_size())
        {
            co_await association.send_to(as_bytes(*packet), target);
        }
    }
}

task<void> receive_quic_packets(
    proxy::udp_association& association,
    quic::basic_connection<proxy_packet_policies>& transport,
    const udp::endpoint& peer
)
{
    for (;;)
    {
        auto packet = co_await association.receive_from();
        if (packet.target.port == peer.port)
        {
            transport.inject(as_bytes(packet.data), peer);
        }
    }
}

template <class Transport, class Work>
auto use_proxy_transport(
    task_group& group,
    Transport& transport,
    const udp::endpoint& peer,
    const std::string& name,
    Work& work
) -> std::invoke_result_t<Work&, Transport&>
{
    struct stop_relay
    {
        task_group& group;

        explicit stop_relay(task_group& value)
            : group(value)
        {
        }

        stop_relay(const stop_relay&) = delete;
        stop_relay& operator=(const stop_relay&) = delete;

        ~stop_relay()
        {
            group.cancel();
        }
    };

    const stop_relay stop{group};
    co_await transport.connect(peer, name);
    co_return co_await work(transport);
}

template <class Transport, class Work>
auto run_proxy_relay(
    task_group& group,
    Transport& transport,
    const udp::endpoint& peer,
    const std::string& name,
    Work& work,
    task<void> send,
    task<void> receive
)
{
    (void)group.spawn(std::move(send));
    (void)group.spawn(std::move(receive));
    return use_proxy_transport(group, transport, peer, name, work);
}
} // namespace

template <class Result, class Work>
static task<Result> with_proxy_transport(
    io_context& io,
    const tls::config& trust,
    proxy::address target,
    const proxy::chain& route,
    Work work
)
{
    auto association = co_await route.associate(target);
    const auto receive_limit = proxy::udp_association_access::max_receive_payload_size(association);
    if (receive_limit >= 1200 && association.max_payload_size() < 1200 && association.uses_quic_datagrams())
    {
        // The outer QUIC handshake starts with a 1200-byte path MTU. Allow its first MTU probe to complete.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (association.max_payload_size() < 1200 && std::chrono::steady_clock::now() < until)
        {
            co_await io.sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (receive_limit < 1200 || association.max_payload_size() < 1200)
    {
        throw std::system_error(
            std::make_error_code(std::errc::message_size),
            "proxy tunnel cannot carry 1200-byte QUIC packets"
        );
    }

    // The UDP relay carries only this QUIC connection. Preserve the origin name for TLS and remote DNS.
    auto output = std::make_shared<channel<std::string>>(io, 64);
    quic::io::injected port{
        association.local_endpoint(),
        [output](std::span<const std::byte> data, const udp::endpoint&, const udp::packet_info&) -> task<std::size_t>
        {
            // A full queue simulates UDP loss. The QUIC sender never waits on the outer stream.
            output->try_send(std::string(reinterpret_cast<const char*>(data.data()), data.size()));
            co_return data.size();
        }
    };
    quic::basic_connection<proxy_packet_policies> transport(io, trust, std::move(port));
    udp::endpoint logical_peer{"127.0.0.1", target.port};
    co_return co_await with_task_group(
        [&](task_group& group)
        {
            return run_proxy_relay(
                group,
                transport,
                logical_peer,
                target.host,
                work,
                forward_quic_packets(association, target, *output),
                receive_quic_packets(association, transport, logical_peer)
            );
        }
    );
}

task<http::response> fetch_proxied(
    io_context& io,
    const tls::config& trust,
    proxy::address target,
    std::string authority,
    http::request request,
    limits bounds
)
{
    co_return co_await with_proxy_transport<http::response>(
        io,
        trust,
        std::move(target),
        *bounds.proxy,
        [&](auto& transport) -> task<http::response>
        { co_return co_await exchange_proxied(transport, authority, std::move(request), bounds); }
    );
}

task<void> drive_pool_proxied(
    http::pool_connection& pool,
    const tls::config& trust,
    proxy::address target,
    const proxy::chain& route,
    limits bounds
)
{
    co_await with_proxy_transport<void>(
        pool.io,
        trust,
        std::move(target),
        route,
        [&](auto& transport) { return drive_transport_pool(pool, transport, bounds); }
    );
}

} // namespace pace::http3
#endif
