#pragma once
// Deterministic datagram networks for QUIC transport tests.
#include <pace/quic/custom_policies.hpp>
#include "quic/core/state.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace pace::test
{
// Each send supplies its simulated transit time. A missing delay drops the datagram.
// Equal arrival times preserve send order. No wall-clock sleeps or sockets are involved.
class simulator
{
public:
    using time = std::chrono::microseconds;

    void send(time now, std::vector<std::byte> packet, std::optional<time> delay)
    {
        if (delay)
        {
            packets_.emplace(now + *delay, std::move(packet));
        }
    }

    std::optional<std::vector<std::byte>> receive(time now)
    {
        if (packets_.empty() || packets_.begin()->first > now)
        {
            return {};
        }
        auto node = packets_.extract(packets_.begin());
        return std::move(node.mapped());
    }

private:
    std::multimap<time, std::vector<std::byte>> packets_;
};

// QUIC protocol cores connected directly: no sockets, no io_context and no real time. A quic_network owns a virtual
// clock and the datagrams in flight between its quic_nodes, each an endpoint of the protocol core whose host queues
// the core's deferred work, timers and transmit queues on the network. run_until() moves the clock from one event to
// the next, so seconds of protocol time take milliseconds, and a run repeats exactly for a seed.
namespace quic_sim
{
namespace core = pace::quic::detail;
using core::stamp;
using std::chrono::microseconds;
using namespace std::chrono_literals;

struct datagram
{
    udp::endpoint from, to;
    std::vector<std::byte> bytes;
    // The ECN codepoint the receiver reads: 0 not-ECT, 2 ECT(0), 3 CE.
    unsigned ecn{};
    stamp sent{};
};

// What happens to datagrams from one address to another.
struct link
{
    microseconds delay = 10ms;
    // Each datagram is delayed by up to this much more, so that datagrams overtake each other.
    microseconds jitter{};
    double loss{}, duplicate{};
    // Larger datagrams are dropped, as on a path whose MTU is below what the endpoints assume.
    std::size_t mtu = 65527;
    // Clears ECN marks, or marks every ECT(0) datagram CE.
    bool bleach_ecn{}, congestion{};
    // Drops the datagrams for which it returns true, after the losses above.
    std::function<bool(const datagram&)> drop;
    // Optional FIFO serialization on a directional link, before propagation delay.
    std::uint64_t bytes_per_second{};
    stamp available{};
};

class quic_network;

// How a node's UDP writer treats the datagrams of one port. By default it hands each to the network as soon as the
// core queues it, and the write completes at once.
struct writer
{
    // A packet transform on this port, invoked synchronously before final queue admission.
    std::function<bool(core::buffer&)> transform;
    // The socket would block: the writer takes the first datagram, finds it cannot write and waits, as after EAGAIN
    // (the core hears of it through output_deferred). The other datagrams wait in the port's queue.
    bool blocked{};
    // Each write completes this long after the writer submitted it, one at a time, as with a completion-based socket
    // API; a successful datagram leaves at the submission.
    microseconds completion{};
    // The result of each submitted write; a datagram whose write fails never leaves.
    std::function<core::output_result(const core::outgoing_packet&)> result;
};

// One endpoint of the protocol core and its simulated host.
class quic_node final
    : public core::core_host
    , public core::endpoint
{
public:
    struct options
    {
        // Whether the node's ports can send ECN marks and probe the path MTU.
        bool ecn = true, probe_mtu = true;
        // The congestion controller, path policy and scheduler of each path.
        core::path_binding (*make_path)() =
            pace::quic::detail::engine_access::factory<pace::quic::default_policies>().path;
    };

    quic_node(
        quic_network& network,
        udp::endpoint address,
        core::role mode,
        const tls::config& settings,
        const pace::quic::transport_options& transport,
        options configuration
    );

    // Starts a client connection to `server` that verifies `name`; the handshake runs as the network does.
    std::shared_ptr<core::connection_state> connect(const udp::endpoint& server, std::string name)
    {
        auto c = make_connection(shared_from_this());
        c->peer = server;
        c->start(std::move(name));
        return c;
    }

    // A server connection whose handshake completed, or null.
    std::shared_ptr<core::connection_state> accept()
    {
        while (!pending.empty())
        {
            auto c = std::move(pending.front());
            pending.pop_front();
            if (c->open)
            {
                return c;
            }
        }
        return {};
    }

    // Another local port, as a client opens for a migration or an additional path.
    core::port_ref open_port(const udp::endpoint& address);

    core::port_ref port_at(const udp::endpoint& address) const
    {
        for (const auto& p : ports_)
        {
            if (p->local.address == address.address && p->local.port == address.port)
            {
                return p;
            }
        }
        return {};
    }

    // Progress reports the core gave the application.
    std::size_t notifications{};
    std::size_t transmit_calls{};

    // The writer of `port`'s queue.
    writer& writer_of(const core::port_ref& port)
    {
        return writers_[port.get()];
    }

    // Lets a blocked writer write again.
    void unblock(const core::port_ref& port);

    stamp now() const override;

    std::chrono::system_clock::time_point wall_clock() const override
    {
        return std::chrono::system_clock::time_point{} + std::chrono::hours(24 * 365 * 56);
    }

    bool running() const override
    {
        return true;
    }

    bool on_host() const override
    {
        return true;
    }

    std::shared_ptr<core::connection_state> make_connection(std::shared_ptr<core::endpoint> owner) override
    {
        return std::make_shared<core::connection_state>(std::move(owner));
    }

    bool defer(core::connection_state&) override;
    void arm(core::connection_state&, stamp deadline) override;

    void disarm(core::connection_state& c) override
    {
        timers_.erase(&c);
    }

    void notify(core::connection_state&, bool) override
    {
        ++notifications;
    }

    void accept_ready() override
    {
    }

    void arm_endpoint(stamp deadline) override
    {
        endpoint_deadline_ = std::min(endpoint_deadline_, deadline);
    }

    void rearm_endpoint(stamp deadline) override
    {
        endpoint_deadline_ = deadline;
    }

    bool encode(const core::local_port& socket, core::buffer& data) override
    {
        const auto& transform = writers_[&socket].transform;
        return !transform || transform(data);
    }

    void transmit(core::local_port&) override;

    void release(const core::port_ref&) override
    {
    }

    std::optional<std::size_t> interface_mtu(
        const core::local_port&,
        const udp::endpoint&,
        const udp::packet_info*
    ) override
    {
        return std::nullopt;
    }

    void unmatched_reset(core::bytes, const udp::endpoint&) override
    {
    }

private:
    friend class quic_network;
    quic_network& network_;
    options options_;
    std::vector<core::port_ref> ports_;
    std::map<const core::connection_state*, std::pair<stamp, std::weak_ptr<core::connection_state>>> timers_;
    stamp endpoint_deadline_ = core::never;
    std::map<const core::local_port*, writer> writers_;
    // A blocked writer's datagram, taken from the queue and waiting for the socket.
    std::map<const core::local_port*, core::outgoing_packet> held_;

    static std::vector<std::byte> random_cid(void*)
    {
        std::vector<std::byte> id(12);
        crypto::random_bytes(id);
        return id;
    }

    static bool marks(void*)
    {
        return true;
    }

    static bool no_marks(void*)
    {
        return false;
    }

    static core::port_ref make_port(const udp::endpoint& address, const options& configuration)
    {
        auto port = std::make_shared<core::local_port>();
        port->local = address;
        port->can_probe_mtu = configuration.probe_mtu;
        port->issue_cid = &random_cid;
        port->marks_ecn = configuration.ecn ? &marks : &no_marks;
        return port;
    }

    // Hands the port's queued datagrams to the network, as a socket writer would.
    void drain(core::local_port&);
    // Submits one datagram the writer holds; false when the writer waits for its completion.
    bool submit(core::local_port&, core::outgoing_packet);
    void complete(core::local_port&, core::outgoing_packet&, core::output_result);
};

class quic_network
{
public:
    explicit quic_network(std::uint64_t seed = 1)
        : random_(seed)
    {
    }

    quic_network(const quic_network&) = delete;
    quic_network& operator=(const quic_network&) = delete;

    // Closes every node, as a listener's endpoint closes when it stops. A server node holds its unfinished handshakes,
    // and each holds the node: without this, a test that ends during a handshake leaks both.
    ~quic_network()
    {
        for (const auto& node : nodes_)
        {
            node->close();
        }
    }

    stamp now() const
    {
        return now_;
    }

    // The datagrams from `from` to `to`; the defaults apply to every other pair.
    link& between(const udp::endpoint& from, const udp::endpoint& to)
    {
        return links_[{from.address, to.address}];
    }

    link defaults;
    // With `record`, every datagram the network accepted, in send order, before losses.
    bool record = false;
    std::vector<datagram> sent;
    std::size_t delivered{}, dropped{};

    std::shared_ptr<quic_node> add(
        udp::endpoint address,
        core::role mode,
        const tls::config& settings,
        const pace::quic::transport_options& transport = {},
        quic_node::options configuration = {}
    )
    {
        auto node = std::make_shared<quic_node>(*this, address, mode, settings, transport, configuration);
        nodes_.push_back(node);
        return node;
    }

    // Runs until `done` holds or `limit` of virtual time passes; returns whether `done` holds.
    template <class Predicate>
    bool run_until(Predicate done, microseconds limit = 60s)
    {
        settle();
        const auto end = now_ + limit;
        while (!done())
        {
            if (!advance(end))
            {
                return done();
            }
        }
        return true;
    }

    // Runs for `duration` of virtual time.
    void run_for(microseconds duration)
    {
        run_until([] { return false; }, duration);
    }

    // Runs the work the current input left: deferred flushes and the datagrams they queued.
    void settle()
    {
        while (!deferred_.empty() || !transmitting_.empty())
        {
            if (!deferred_.empty())
            {
                auto weak = std::move(deferred_.front());
                deferred_.pop_front();
                if (auto c = weak.lock())
                {
                    c->run_scheduled();
                }
                continue;
            }
            auto [node, port] = std::move(transmitting_.front());
            transmitting_.pop_front();
            node->drain(*port);
        }
    }

    bool chance(double p)
    {
        return p > 0 && std::bernoulli_distribution(p)(random_);
    }

    std::mt19937_64& random()
    {
        return random_;
    }

private:
    friend class quic_node;
    // Starts at the steady clock: Retry and NEW_TOKEN keys (tls::ticket_keys) read the real steady clock to rotate and
    // to forget used tokens, so virtual time must start close to it.
    stamp now_ = core::clock::now();
    std::mt19937_64 random_;
    std::uint64_t order_{};
    std::map<std::pair<std::string, std::string>, link> links_;
    std::multimap<std::pair<stamp, std::uint64_t>, datagram> in_flight_;
    std::vector<std::shared_ptr<quic_node>> nodes_;
    std::deque<std::weak_ptr<core::connection_state>> deferred_;
    std::deque<std::pair<quic_node*, core::port_ref>> transmitting_;
    // Write completions the simulated writers wait for, in time order.
    std::multimap<std::pair<stamp, std::uint64_t>, std::function<void()>> completions_;

    void later(stamp when, std::function<void()> event)
    {
        completions_.emplace(std::pair{when, order_++}, std::move(event));
    }

    void send(const core::local_port& from, const udp::endpoint& to, core::bytes payload, bool ect0)
    {
        datagram d{from.local, to, {payload.begin(), payload.end()}, ect0 ? 2U : 0U, now_};
        if (record)
        {
            sent.push_back(d);
        }
        auto found = links_.find({d.from.address, d.to.address});
        auto& path = found == links_.end() ? defaults : found->second;
        if (d.bytes.size() > path.mtu || chance(path.loss) || (path.drop && path.drop(d)))
        {
            ++dropped;
            return;
        }
        if (path.bleach_ecn)
        {
            d.ecn = 0;
        }
        else if (path.congestion && d.ecn == 2)
        {
            d.ecn = 3;
        }
        const auto copies = chance(path.duplicate) ? 2 : 1;
        for (int i = 0; i < copies; ++i)
        {
            auto delay = path.delay;
            if (path.bytes_per_second)
            {
                path.available =
                    std::max(now_, path.available)
                    + microseconds((d.bytes.size() * 1'000'000 + path.bytes_per_second - 1) / path.bytes_per_second);
                delay += std::chrono::duration_cast<microseconds>(path.available - now_);
            }
            if (path.jitter.count() > 0)
            {
                delay += microseconds(std::uniform_int_distribution<std::int64_t>(0, path.jitter.count())(random_));
            }
            in_flight_.emplace(std::pair{now_ + delay, order_++}, d);
        }
    }

    // Moves the clock to the next event before `end` and runs it; false when there is none.
    bool advance(stamp end)
    {
        // Work a predicate of run_until() left, such as a stream write, runs first.
        if (!deferred_.empty() || !transmitting_.empty())
        {
            settle();
            return true;
        }
        enum class source
        {
            none,
            datagram,
            completion,
            timer,
            endpoint
        };
        auto next = end;
        auto kind = source::none;
        quic_node* owner = nullptr;
        const core::connection_state* timer = nullptr;
        if (!in_flight_.empty() && in_flight_.begin()->first.first <= next)
        {
            next = in_flight_.begin()->first.first;
            kind = source::datagram;
        }
        if (!completions_.empty()
            && (completions_.begin()->first.first < next
                || (kind == source::none && completions_.begin()->first.first <= next)))
        {
            next = completions_.begin()->first.first;
            kind = source::completion;
        }
        for (const auto& node : nodes_)
        {
            for (const auto& [key, entry] : node->timers_)
            {
                if (entry.first < next || (kind == source::none && entry.first <= next))
                {
                    next = entry.first;
                    kind = source::timer;
                    owner = node.get();
                    timer = key;
                }
            }
            if (node->endpoint_deadline_ < next || (kind == source::none && node->endpoint_deadline_ <= next))
            {
                next = node->endpoint_deadline_;
                kind = source::endpoint;
                owner = node.get();
            }
        }
        if (kind == source::none)
        {
            now_ = std::max(now_, end);
            return false;
        }
        now_ = std::max(now_, next);
        if (kind == source::datagram)
        {
            auto node = in_flight_.extract(in_flight_.begin());
            deliver(node.mapped());
        }
        else if (kind == source::completion)
        {
            auto node = completions_.extract(completions_.begin());
            node.mapped()();
        }
        else if (kind == source::timer)
        {
            auto entry = owner->timers_.extract(timer);
            if (auto c = entry.mapped().second.lock(); c && c->open)
            {
                c->on_timer();
            }
        }
        else
        {
            owner->endpoint_deadline_ = core::never;
            owner->on_timer();
        }
        settle();
        return true;
    }

    void deliver(const datagram& d)
    {
        for (const auto& node : nodes_)
        {
            if (auto port = node->port_at(d.to))
            {
                ++delivered;
                if (node->config->log_destination)
                {
                    node->receive<true>(port, d.from, d.bytes, d.ecn);
                }
                else
                {
                    node->receive<false>(port, d.from, d.bytes, d.ecn);
                }
                return;
            }
        }
        ++dropped;
    }
};

inline quic_node::quic_node(
    quic_network& network,
    udp::endpoint address,
    core::role mode,
    const tls::config& settings,
    const pace::quic::transport_options& transport,
    options configuration
)
    : core::endpoint(
          *this,
          make_port(address, configuration),
          std::make_shared<core::configuration>(settings, mode, transport),
          configuration.make_path
      )
    , network_(network)
    , options_(configuration)
{
    ports_.push_back(port);
}

inline core::port_ref quic_node::open_port(const udp::endpoint& address)
{
    auto p = make_port(address, options_);
    ports_.push_back(p);
    return p;
}

inline stamp quic_node::now() const
{
    return network_.now_;
}

inline bool quic_node::defer(core::connection_state& c)
{
    network_.deferred_.push_back(c.weak_from_this());
    return true;
}

inline void quic_node::arm(core::connection_state& c, stamp deadline)
{
    timers_[&c] = {deadline, c.weak_from_this()};
}

inline void quic_node::transmit(core::local_port& socket)
{
    ++transmit_calls;
    if (!std::exchange(socket.writing, true))
    {
        network_.transmitting_.emplace_back(this, socket.shared_from_this());
    }
}

inline void quic_node::unblock(const core::port_ref& port)
{
    writers_[port.get()].blocked = false;
    network_.transmitting_.emplace_back(this, port);
    port->writing = true;
}

inline void quic_node::complete(core::local_port& socket, core::outgoing_packet& packet, core::output_result result)
{
    core::endpoint::finish(packet, result);
    socket.recycle(packet.data);
    ++socket.finished;
}

inline bool quic_node::submit(core::local_port& socket, core::outgoing_packet packet)
{
    const auto& w = writers_[&socket];
    // The check before each write attempt, as udp::send_access::check runs it.
    const bool submitted = live(packet, socket, true);
    auto result = !submitted ? core::output_result::invalidated
                  : w.result ? w.result(packet)
                             : core::output_result::sent;
    if (result == core::output_result::sent)
    {
        network_.send(socket, packet.route->peer, packet.payload(), packet.ect0);
    }
    if (submitted && w.completion.count() > 0)
    {
        auto held = std::make_shared<core::outgoing_packet>(std::move(packet));
        network_.later(
            network_.now() + w.completion,
            [this, port = socket.shared_from_this(), held, result]
            {
                complete(*port, *held, result);
                drain(*port);
            }
        );
        return false;
    }
    complete(socket, packet, result);
    return true;
}

inline void quic_node::drain(core::local_port& socket)
{
    while (open)
    {
        const auto& w = writers_[&socket];
        core::outgoing_packet packet;
        if (auto held = held_.find(&socket); held != held_.end())
        {
            if (w.blocked)
            {
                return; // Still waiting for the socket.
            }
            packet = std::move(held->second);
            held_.erase(held);
        }
        else
        {
            if (socket.packets.empty())
            {
                break;
            }
            if (socket.packets.front().number_offset)
            {
                socket.protect_front();
            }
            packet = std::move(socket.packets.front());
            socket.jumbo_slots -= packet.extra_slots;
            socket.packets.pop_front();
            socket.available();
            if (w.blocked)
            {
                // The write would block: the core accounted for the submission, and hears that it waits.
                if (!live(packet, socket, true))
                {
                    complete(socket, packet, core::output_result::invalidated);
                    continue;
                }
                if (auto c = packet.quic ? packet.route->connection.lock() : nullptr)
                {
                    c->output_deferred(*packet.quic, packet.path_id);
                }
                held_.emplace(&socket, std::move(packet));
                return;
            }
        }
        if (!submit(socket, std::move(packet)))
        {
            return; // The write completes later and drains on.
        }
    }
    socket.writing = false;
}

// Application commands on the core's streams, as basic_stream issues them.
inline std::shared_ptr<core::stream_state> open_stream(
    const std::shared_ptr<core::connection_state>& c,
    pace::quic::stream_type type = pace::quic::stream_type::bidirectional
)
{
    auto data = c->new_stream(type);
    if (!data)
    {
        return {};
    }
    auto handle = std::make_shared<core::stream_state>();
    handle->owner = c;
    handle->data = std::move(data);
    return handle;
}

inline std::shared_ptr<core::stream_state> accept_stream(const std::shared_ptr<core::connection_state>& c)
{
    if (c->incoming.empty())
    {
        return {};
    }
    auto handle = std::make_shared<core::stream_state>();
    handle->owner = c;
    handle->data = c->incoming.front();
    c->incoming.pop_front();
    return handle;
}

// Queues what flow control admits of `data` from `offset` on, with FIN after the last byte; returns the new offset.
inline std::size_t write_some(core::stream_state& s, core::bytes data, std::size_t offset, bool fin = true)
{
    return offset + core::write_stream(s, data.subspan(offset), {}, fin);
}

// Appends what the stream has received to `out`; true once FIN arrived.
inline bool read_all(core::stream_state& s, std::vector<std::byte>& out)
{
    std::array<std::byte, 16384> chunk{};
    while (auto n = core::read_stream(s, chunk))
    {
        if (!*n)
        {
            return true;
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(*n));
    }
    return false;
}
} // namespace quic_sim
} // namespace pace::test
