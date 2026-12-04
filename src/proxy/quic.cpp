#include <pace/proxy/chain.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/quic/custom_policies.hpp>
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
    channel<std::vector<std::byte>>& output
)
{
    while (auto packet = co_await output.receive())
    {
        if (packet->size() <= association.max_payload_size())
        {
            co_await association.send_to(*packet, target);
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
            transport.inject(packet.data, peer);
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
    auto connect = [&] { return transport.connect(peer, name); };
    co_await connect();
    co_return co_await work(transport);
}

task<void> relay_until_stopped(task<void> relay)
{
    const auto token = co_await this_task::cancellation();
    try
    {
        co_await std::move(relay);
    }
    catch (const http::stream_failure&)
    {
        // Cancelling a pending capsule write can reset the HTTP stream and wake the reader first.
        token.throw_if_cancelled();
        throw;
    }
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
    (void)group.spawn(relay_until_stopped(std::move(send)));
    (void)group.spawn(relay_until_stopped(std::move(receive)));
    return use_proxy_transport(group, transport, peer, name, work);
}
} // namespace

template <class Result, class Work>
static task<Result> with_proxy_transport(
    io_context& io,
    const tls::config& trust,
    const quic::transport_options& transport_options,
    proxy::address target,
    const proxy::chain& route,
    Work work
)
{
    const auto expires = deadline::after(route.handshake.request_timeout);
    auto association = co_await route.associate(target);
    const auto receive_limit = proxy::udp_association_access::max_receive_payload_size(association);
    constexpr std::size_t minimum = 1200;
    if (receive_limit < minimum
        || (association.max_payload_size() < minimum
            && (!association.uses_quic_datagrams()
                || !(co_await with_deadline(
                    expires,
                    proxy::udp_association_access::wait_payload_size(association, minimum)
                )))))
    {
        throw std::system_error(
            std::make_error_code(std::errc::message_size),
            "proxy tunnel cannot carry 1200-byte QUIC packets"
        );
    }

    // The UDP relay carries only this QUIC connection. Preserve the origin name for TLS and remote DNS.
    auto output = std::make_shared<channel<std::vector<std::byte>>>(io, 64);
    quic::io::injected port{
        association.local_endpoint(),
        [output](std::span<const std::byte> data, const udp::endpoint&, const udp::packet_info&) -> task<std::size_t>
        {
            // This is the UDP path of the QUIC connection, so datagram semantics apply: when 64 packets are already
            // waiting for the tunnel, drop this one as a congested link would. QUIC detects the loss and retransmits
            // (and its congestion controller backs off), so the sender never waits on the outer stream.
            (void)output->try_send(std::vector<std::byte>(data.begin(), data.end()));
            co_return data.size();
        }
    };
    const auto* host = port.local.family == address_family::ipv6 ? "::1" : "127.0.0.1";
    const udp::endpoint logical_peer{host, target.port};
    quic::basic_connection<proxy_packet_policies> transport(io, trust, std::move(port), transport_options);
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
    const quic::transport_options& transport_options,
    proxy::address target,
    const proxy::chain& route,
    std::string authority,
    http::request request,
    limits bounds
)
{
    co_return co_await with_proxy_transport<http::response>(
        io,
        trust,
        transport_options,
        std::move(target),
        route,
        [&](auto& transport) -> task<http::response>
        { co_return co_await exchange_proxied(transport, authority, std::move(request), bounds); }
    );
}

task<void> drive_pool_proxied(
    http::pool_connection& pool,
    const tls::config& trust,
    const quic::transport_options& transport_options,
    proxy::address target,
    const proxy::chain& route,
    limits bounds
)
{
    co_await with_proxy_transport<void>(
        pool.io,
        trust,
        transport_options,
        std::move(target),
        route,
        [&](auto& transport) { return drive_transport_pool(pool, transport, bounds); }
    );
}

} // namespace pace::http3
#endif
