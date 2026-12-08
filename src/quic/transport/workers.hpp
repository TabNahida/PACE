#pragma once
#include <pace/quic/listener_group.hpp>
#include "quic/transport/engine.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// One UDP port served by the workers of a runtime. Each worker issues connection IDs that end with its index, so the
// worker that owns a connection can be read from the destination connection ID of every datagram but a client's first
// Initial and 0-RTT packets. Where the kernel cannot steer a datagram to the owning worker's socket (an eBPF program
// does on Linux), the worker that receives it hands it over.
namespace pace::quic::detail
{
// One eBPF instruction, laid out as struct bpf_insn (linux/bpf.h).
struct bpf_instruction
{
    std::uint8_t code;
    std::uint8_t dst : 4;
    std::uint8_t src : 4;
    std::int16_t offset;
    std::int32_t immediate;
};

static_assert(sizeof(bpf_instruction) == 8);

// The kernel's socket selection for the SO_REUSEPORT sockets of a group of `workers` workers whose connection IDs
// have `cid_length` octets: a BPF_PROG_TYPE_SK_REUSEPORT program, assembled here so that no BPF toolchain or libbpf
// is needed. It reads the worker from the last octet of the destination connection ID, as worker_group::owner_of()
// does, and selects that key of the BPF_MAP_TYPE_REUSEPORT_SOCKARRAY `map`, whose slot i holds worker i's socket. A
// datagram it cannot place, such as a client's first Initial, keeps the kernel's hash of its addresses. Linux loads
// it; it is built everywhere so that tests can run it.
std::vector<bpf_instruction> steering_program(int map, std::size_t cid_length, std::size_t workers);

struct worker_group : std::enable_shared_from_this<worker_group>
{
    // A datagram one worker received for another.
    struct inbound
    {
        buffer payload;
        udp::endpoint peer;
        udp::packet_info info;
    };

    // A possible stateless reset the receiving worker could not match: the other workers check its token.
    struct reset_probe
    {
        std::array<std::byte, 16> token{};
        udp::endpoint peer;
    };

    // A packet a relay worker hands to the first worker's socket.
    struct outbound
    {
        buffer payload;
        udp::endpoint peer;
        bool ect0{};
        std::optional<udp::packet_info> source;
    };

    struct member
    {
        enum class phase : unsigned char
        {
            starting,
            open,
            closed
        };

        io_context* io{};
        // Written once, before `state` turns open, and read by other workers only after.
        std::weak_ptr<engine> owner;
        std::atomic<phase> state{phase::starting};
        std::mutex mutex;
        std::vector<inbound> inbox;
        std::vector<outbound> outbox;
        std::vector<reset_probe> probes;
        bool scheduled{};
    };

    // Each of these queues holds at most this many datagrams; beyond it a datagram is lost, as on a full socket.
    static constexpr std::size_t queue_limit = 4096;
    // Every unmatched short header packet may be a stateless reset, but checking costs each other worker a wake-up:
    // at most this many are checked per second, across the group.
    static constexpr unsigned probe_limit = 1024;

    std::vector<std::unique_ptr<member>> members;
    bool single_socket{}, quic_lb{}, kernel_requested{};
    // Without a kernel that spreads datagrams across the sockets of a port by their addresses, a new connection's
    // first packets are spread by a hash of their destination connection ID.
    bool spread{};
    // The length of every connection ID the workers issue, the worker's index being its last octet.
    std::size_t cid_length{};
    udp::endpoint local;
    std::atomic<worker_routing> routing{worker_routing::forwarding};
    std::mutex diagnostic_mutex;
    std::string diagnostic;
    std::atomic<std::uint64_t> forwarded{0};
    std::atomic<std::int64_t> probe_second{0};
    std::atomic<unsigned> probes{0};
    // Shared so that a token or a stateless reset one worker issued is valid at every other.
    tls::ticket_keys retry_keys{endpoint::retry_token_lifetime}, new_token_keys{endpoint::new_token_lifetime};
    std::array<std::byte, 32> reset_key{};

    worker_group(std::size_t workers, const listener_group_options& options, bool quic_lb_issuer);
    worker_group(const worker_group&) = delete;
    worker_group& operator=(const worker_group&) = delete;
    ~worker_group();

    [[nodiscard]] group_socket socket_for(std::size_t index) const noexcept;
    // The engine of worker `index` exists; it starts receiving next.
    void attach(std::size_t index, const std::shared_ptr<engine>& owner);
    // Every worker is bound: load the kernel's routing program.
    void start();
    // The worker's socket closed: its datagrams are answered by the worker that receives them.
    void close(std::size_t index) noexcept;

    // The worker named by the destination connection ID of `datagram`, if it names one.
    [[nodiscard]] std::optional<std::size_t> owner_of(bytes datagram) const noexcept;
    // Hands a datagram worker `self` received to the worker it belongs to; false if `self` handles it.
    bool route(std::size_t self, bytes datagram, const udp::endpoint& peer, const udp::packet_info& info);
    // A relay worker's packet, sent from the first worker's socket.
    void relay(outbound packet);
    // Asks the other workers whether `token` resets one of their connections with `peer`.
    void probe_reset(std::size_t self, bytes token, const udp::endpoint& peer);

private:
    void schedule(std::size_t index, member& target);
    void drain(std::size_t index);
    void set_diagnostic(std::string text);
};
} // namespace pace::quic::detail
