#include <pace/proxy/chain.hpp>
#ifdef PACE_HAS_HTTP3
#include <pace/runtime/channel.hpp>
#include <pace/runtime/task_group.hpp>
#include "http3/pool.hpp"
#include "http3/proxy_client.hpp"
#include "quic/driver.hpp"
#ifdef PACE_QUIC_NATIVE
#include <pace/quic/engine_impl.hpp>
#endif

namespace pace::http3
{
#ifdef PACE_QUIC_NATIVE
namespace
{
struct proxy_packet_policies : quic::default_policies
{
    using packet_io = quic::io::injected;
};
} // namespace
#endif

template <class Result, class Work>
static task<Result> with_proxy_transport(
    io_context& io,
    const quic::context& trust,
    proxy::address target,
    const proxy::chain& route,
    Work work
)
{
    auto association = co_await route.associate(target);
    if (association.max_payload_size() < 1200 && association.uses_quic_datagrams())
    {
        // The outer QUIC handshake starts with a 1200-byte path MTU. Allow its first MTU probe to complete.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (association.max_payload_size() < 1200 && std::chrono::steady_clock::now() < until)
        {
            co_await io.sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (association.max_payload_size() < 1200)
    {
        throw std::system_error(
            std::make_error_code(std::errc::message_size),
            "proxy tunnel cannot carry 1200-byte QUIC packets"
        );
    }

    struct stop_receiving
    {
        task_group& group;

        explicit stop_receiving(task_group& tasks)
            : group(tasks)
        {
        }

        stop_receiving(const stop_receiving&) = delete;
        stop_receiving& operator=(const stop_receiving&) = delete;

        ~stop_receiving()
        {
            group.cancel();
        }
    };

    // The UDP relay carries only this QUIC connection. Preserve the origin name for TLS and remote DNS.
#ifdef PACE_QUIC_NATIVE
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
        [&](task_group& group) -> task<Result>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    while (auto packet = co_await output->receive())
                    {
                        if (packet->size() <= association.max_payload_size())
                        {
                            co_await association.send_to(as_bytes(*packet), target);
                        }
                    }
                }
            );
            (void)group.spawn(
                [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto packet = co_await association.receive_from();
                        if (packet.target.port == target.port)
                        {
                            transport.inject(as_bytes(packet.data), logical_peer);
                        }
                    }
                }
            );
            co_await transport.connect(logical_peer, target.host);
            stop_receiving stop{group};
            co_return co_await work(transport);
        }
    );
#else
    // These backends own their UDP sockets. A context-local loopback socket connects one to the association.
    udp::socket bridge(io, {"127.0.0.1", 0});
    std::optional<udp::endpoint> client;
    co_return co_await with_task_group(
        [&](task_group& group) -> task<Result>
        {
            (void)group.spawn(
                [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto packet = co_await bridge.receive();
                        if (!client)
                        {
                            client = packet.sender;
                        }
                        if (packet.sender.address == client->address && packet.sender.port == client->port)
                        {
                            if (packet.data.size() <= association.max_payload_size())
                            {
                                co_await association.send_to(as_bytes(packet.data), target);
                            }
                        }
                    }
                }
            );
            (void)group.spawn(
                [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto packet = co_await association.receive_from();
                        if (client && packet.target.port == target.port)
                        {
                            co_await bridge.send(std::move(packet.data), *client);
                        }
                    }
                }
            );
            quic::connection transport(io, trust);
            quic::quic_driver::limit_udp_payload(transport, association.max_payload_size());
            co_await transport.connect(bridge.local_endpoint(), target.host);
            stop_receiving stop{group};
            co_return co_await work(transport);
        }
    );
#endif
}

task<http::response> fetch_proxied(
    io_context& io,
    const quic::context& trust,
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
    const quic::context& trust,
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
