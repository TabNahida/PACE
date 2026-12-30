#pragma once
#include "quic/core/state.hpp"
#include "runtime/reactor_signal.hpp"

#include <memory>

// The I/O driver of the QUIC protocol core: sockets, receive loops and batched writers on an io_context, timers, and
// the coroutine wake-ups behind basic_connection, basic_listener and basic_stream.
namespace pace::quic::detail
{
struct initial_assignment;

// A connection run by an engine: the protocol core and what its handles wait on.
struct connection_io : connection_state
{
    explicit connection_io(std::shared_ptr<endpoint> owner);
    connection_io(const connection_io&) = delete;
    connection_io& operator=(const connection_io&) = delete;
    ~connection_io() override;

    // Transport progress, and streams the peer opened.
    pace::detail::reactor_signal events, incoming_stream;
    io_context::timer_handle timer;
    // Only for first flights distributed across kernel-steered server sockets.
    std::unique_ptr<initial_assignment> assignment;
};

// Every connection of an engine is a connection_io.
inline connection_io& io_of(connection_state& c)
{
    return static_cast<connection_io&>(c);
}

// core_host comes first: the endpoint keeps a reference to it from its construction on.
struct engine
    : core_host
    , endpoint
{
    io_context& io;
    policy_factory policies;
    // Accept progress, and writers that finished packets.
    pace::detail::reactor_signal events, sent;
    io_context::timer_handle terminal_timer;
    stamp terminal_deadline = never;
    bool accepting{}, started{};
    // The listener group this engine serves one worker of, and the worker's index. A relay worker has no socket of its
    // own: the group's first worker receives its datagrams and sends its packets.
    std::shared_ptr<worker_group> group;
    std::size_t worker{};
    bool relay{};
    // The first worker of a single-socket group whose listener closed while relay workers were open: its socket
    // serves them until the last one closes; its own connections and accept() have ended.
    bool lingering{};

    engine(io_context&, udp::endpoint, std::shared_ptr<configuration>, policy_factory);
    engine(io_context&, udp::endpoint, std::shared_ptr<configuration>, policy_factory, group_member);
    engine(const engine&) = delete;
    engine& operator=(const engine&) = delete;
    ~engine() override;

    // The socket behind a port the engine opened.
    static const socket_binding& binding(const local_port& port)
    {
        return *static_cast<const socket_binding*>(port.io.get());
    }

    static socket_binding& binding(local_port& port)
    {
        return *static_cast<socket_binding*>(port.io.get());
    }

    // Binds a socket with the policies and gives the core its port.
    port_ref open_port(udp::endpoint local, unsigned interface_index = 0);
    static port_ref bind(
        io_context&,
        policy_factory&,
        udp::endpoint local,
        unsigned interface_index,
        const group_member* member = nullptr
    );
    void start();
    void listen_on(const port_ref&);
    void inject(std::span<const std::byte>, udp::endpoint, const udp::packet_info&);
    // A datagram another worker of the group received for a connection of this one.
    void receive_forwarded(bytes payload, const udp::endpoint& peer, const udp::packet_info& info);
    void close() override;
    // listener_base::close(): close(), or linger for the relay workers.
    void close_listener();
    // Assembles a connection's output and, where it pays, writes it at once.
    void flush(connection_state&);

    stamp now() const override;
    std::chrono::system_clock::time_point wall_clock() const override;
    bool running() const override;
    bool on_host() const override;
    std::shared_ptr<connection_state> make_connection(std::shared_ptr<endpoint>) override;
    bool defer(connection_state&) override;
    void arm(connection_state&, stamp deadline) override;
    void disarm(connection_state&) override;
    void notify(connection_state&, bool incoming_stream) override;
    void accept_ready() override;
    void arm_endpoint(stamp deadline) override;
    void rearm_endpoint(stamp deadline) override;
    bool encode(const local_port&, buffer&) override;
    void transmit(local_port&) override;
    void release(const port_ref&) override;
    std::optional<std::size_t> interface_mtu(
        const local_port&,
        const udp::endpoint& peer,
        const udp::packet_info*
    ) override;
    void unmatched_reset(bytes token, const udp::endpoint& peer) override;
};

inline engine& engine_of(connection_state& c)
{
    return static_cast<engine&>(*c.owner);
}
} // namespace pace::quic::detail
