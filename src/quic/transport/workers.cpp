#include "quic/transport/workers.hpp"

#include <pace/crypto/primitives.hpp>
#include <pace/quic/custom_policies.hpp>
#include "net/socket_address.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <span>
#include <stdexcept>
#include <system_error>
#if defined(__linux__)
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#if defined(SO_ATTACH_REUSEPORT_CBPF) && __has_include(<linux/filter.h>)
#include <linux/filter.h>
#define PACE_QUIC_REUSEPORT_CBPF 1
#endif
#endif

#if defined(__linux__) && defined(SYS_bpf) && defined(SO_ATTACH_REUSEPORT_EBPF)
#define PACE_QUIC_REUSEPORT_EBPF 1
#endif

namespace pace::quic::detail
{
namespace
{
constexpr std::size_t max_workers = 256;

// A long header packet whose destination connection ID the client chose: a v1 or v2 Initial or 0-RTT packet, or a
// packet of a version this server does not know, which a Version Negotiation answers.
bool client_chosen(bytes datagram)
{
    if (datagram.size() < 6 || (as_uint(datagram.front()) & 0x80U) == 0)
    {
        return false;
    }
    std::uint32_t number = 0;
    for (const auto octet : datagram.subspan(1, 4))
    {
        number = (number << 8) | as_uint(octet);
    }
    const auto type = (as_uint(datagram.front()) >> 4) & 3U;
    if (number == static_cast<std::uint32_t>(version::v1))
    {
        return type <= 1;
    }
    if (number == static_cast<std::uint32_t>(version::v2))
    {
        return type == 1 || type == 2;
    }
    return number != 0;
}

// FNV-1a of the destination connection ID of a long header packet.
std::uint64_t long_header_hash(bytes datagram)
{
    std::uint64_t hash = 0xcbf29ce484222325;
    if (datagram.size() >= 6)
    {
        const auto id = datagram.subspan(6);
        for (const auto octet : id.first(std::min<std::size_t>(as_uint(datagram[5]), id.size())))
        {
            hash = (hash ^ as_uint(octet)) * 0x100000001b3;
        }
    }
    return hash;
}

class bpf_assembler
{
public:
    enum label : unsigned char
    {
        select,
        pass,
        labels
    };

    void emit(std::uint8_t code, unsigned dst, unsigned src, std::int16_t offset, std::int32_t immediate)
    {
        bpf_instruction instruction{};
        instruction.code = code;
        instruction.dst = dst & 15U;
        instruction.src = src & 15U;
        instruction.offset = offset;
        instruction.immediate = immediate;
        program_.push_back(instruction);
    }

    // A conditional jump on `dst` and an immediate.
    void jump(std::uint8_t code, unsigned dst, std::int32_t immediate, label target)
    {
        fixups_.emplace_back(program_.size(), target);
        emit(code, dst, 0, 0, immediate);
    }

    void mark(label at)
    {
        targets_.at(at) = program_.size();
    }

    std::vector<bpf_instruction> finish()
    {
        for (const auto& [at, target] : fixups_)
        {
            // Every jump goes forward: kernels before 5.3 reject any back edge.
            program_[at].offset = static_cast<std::int16_t>(targets_.at(target) - at - 1);
        }
        return std::move(program_);
    }

private:
    std::vector<bpf_instruction> program_;
    std::vector<std::pair<std::size_t, label>> fixups_;
    std::array<std::size_t, labels> targets_{};
};

#if defined(PACE_QUIC_REUSEPORT_EBPF)
class descriptor
{
public:
    explicit descriptor(long fd) noexcept
        : fd_(static_cast<int>(fd))
    {
    }

    descriptor(const descriptor&) = delete;
    descriptor& operator=(const descriptor&) = delete;

    ~descriptor()
    {
        if (fd_ >= 0)
        {
            ::close(fd_);
        }
    }

    [[nodiscard]] int get() const noexcept
    {
        return fd_;
    }

private:
    int fd_;
};

std::string failure(const char* call, int error)
{
    return std::string(call) + ": " + std::system_category().message(error);
}

std::uint64_t pointer(const void* p)
{
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(p));
}

long bpf(int command, void* attributes, std::size_t size)
{
    return ::syscall(SYS_bpf, command, attributes, size);
}

// The parts of union bpf_attr the three commands read; the kernel requires the rest to be zero.
struct map_create_attributes
{
    std::uint32_t map_type, key_size, value_size, max_entries, map_flags;
};

struct map_update_attributes
{
    std::uint32_t map_fd, padding;
    std::uint64_t key, value, flags;
};

struct program_load_attributes
{
    std::uint32_t prog_type, insn_cnt;
    std::uint64_t insns, license;
    std::uint32_t log_level, log_size;
    std::uint64_t log_buf;
    std::uint32_t kern_version, prog_flags;
    std::array<char, 16> prog_name;
    std::uint32_t prog_ifindex, expected_attach_type;
};

static_assert(sizeof(map_update_attributes) == 32 && sizeof(program_load_attributes) == 72);

// Attaches the steering program to the reuseport group of `sockets`, socket i being worker i's. Returns why it
// failed, or empty.
std::string attach_steering(std::span<const int> sockets, std::size_t cid_length)
{
    // Commands, map and program types of linux/bpf.h.
    constexpr int map_create = 0;
    constexpr int map_update_elem = 2;
    constexpr int prog_load = 5;
    constexpr std::uint32_t reuseport_sockarray = 20;
    constexpr std::uint32_t sk_reuseport = 21;
    map_create_attributes create{
        .map_type = reuseport_sockarray,
        .key_size = 4,
        .value_size = 8,
        .max_entries = static_cast<std::uint32_t>(sockets.size()),
        .map_flags = 0
    };
    const descriptor map(bpf(map_create, &create, sizeof(create)));
    if (map.get() < 0)
    {
        return failure("bpf(BPF_MAP_CREATE)", errno);
    }
    for (std::uint32_t index = 0; index < sockets.size(); ++index)
    {
        const auto socket = static_cast<std::uint64_t>(sockets[index]);
        map_update_attributes update{
            .map_fd = static_cast<std::uint32_t>(map.get()),
            .padding = 0,
            .key = pointer(&index),
            .value = pointer(&socket),
            .flags = 0
        };
        if (bpf(map_update_elem, &update, sizeof(update)) != 0)
        {
            return failure("bpf(BPF_MAP_UPDATE_ELEM)", errno);
        }
    }
    const auto program = steering_program(map.get(), cid_length, sockets.size());
    static constexpr char license[] = "MIT";
    program_load_attributes load{
        .prog_type = sk_reuseport,
        .insn_cnt = static_cast<std::uint32_t>(program.size()),
        .insns = pointer(program.data()),
        .license = pointer(license),
        .log_level = 0,
        .log_size = 0,
        .log_buf = 0,
        .kern_version = 0,
        .prog_flags = 0,
        .prog_name = {'p', 'a', 'c', 'e', '_', 'q', 'u', 'i', 'c', '_', 'c', 'i', 'd'},
        .prog_ifindex = 0,
        // BPF_SK_REUSEPORT_SELECT: what 0 means since Linux 5.14, and ignored before.
        .expected_attach_type = 39
    };
    const descriptor loaded(bpf(prog_load, &load, sizeof(load)));
    if (loaded.get() < 0)
    {
        auto reason = failure("bpf(BPF_PROG_LOAD)", errno);
        // Ask the verifier why: its last lines name the instruction it rejected and the reason.
        std::string log(65536, '\0');
        load.log_level = 1;
        load.log_size = static_cast<std::uint32_t>(log.size());
        load.log_buf = pointer(log.data());
        const descriptor retried(bpf(prog_load, &load, sizeof(load)));
        // The kernel writes a NUL-terminated log into the zeroed buffer.
        std::string_view text(log);
        text = text.substr(0, text.find('\0'));
        while (!text.empty() && text.back() == '\n')
        {
            text.remove_suffix(1);
        }
        // The complaint closes the log, before a line of statistics.
        std::string last;
        for (int lines = 0; lines < 2 && !text.empty(); ++lines)
        {
            const auto start = text.find_last_of('\n');
            const auto line = text.substr(start == std::string_view::npos ? 0 : start + 1);
            if (!last.empty())
            {
                last.insert(0, "; ");
            }
            last.insert(0, line);
            text = text.substr(0, start == std::string_view::npos ? 0 : start);
        }
        if (!last.empty())
        {
            reason += " (verifier: " + last + ")";
        }
        return reason;
    }
    const int fd = loaded.get();
    if (::setsockopt(sockets.front(), SOL_SOCKET, SO_ATTACH_REUSEPORT_EBPF, &fd, sizeof(fd)) != 0)
    {
        return failure("setsockopt(SO_ATTACH_REUSEPORT_EBPF)", errno);
    }
    // The reuseport group holds the program, and the program its map.
    return {};
}
#endif
} // namespace

std::vector<bpf_instruction> steering_program(int map, std::size_t cid_length, std::size_t workers)
{
    // Opcodes (linux/bpf.h, linux/bpf_common.h).
    constexpr std::uint8_t move_constant = 0xb7; // BPF_ALU64 | BPF_MOV | BPF_K
    constexpr std::uint8_t move_register = 0xbf; // BPF_ALU64 | BPF_MOV | BPF_X
    constexpr std::uint8_t add_constant = 0x07;  // BPF_ALU64 | BPF_ADD | BPF_K
    constexpr std::uint8_t and_constant = 0x57;  // BPF_ALU64 | BPF_AND | BPF_K
    constexpr std::uint8_t load_octet = 0x71;    // BPF_LDX | BPF_MEM | BPF_B
    constexpr std::uint8_t store_word = 0x63;    // BPF_STX | BPF_MEM | BPF_W
    constexpr std::uint8_t load_wide = 0x18;     // BPF_LD | BPF_IMM | BPF_DW, two instructions
    constexpr std::uint8_t jump_equal = 0x15;    // BPF_JMP | BPF_JEQ | BPF_K
    constexpr std::uint8_t jump_unequal = 0x55;  // BPF_JMP | BPF_JNE | BPF_K
    constexpr std::uint8_t jump_at_least = 0x35; // BPF_JMP | BPF_JGE | BPF_K, unsigned
    constexpr std::uint8_t call = 0x85;          // BPF_JMP | BPF_CALL
    constexpr std::uint8_t exit = 0x95;          // BPF_JMP | BPF_EXIT

    enum : unsigned
    {
        r0,
        r1,
        r2,
        r3,
        r4,
        r5,
        r6,
        r7,
        r8,
        r9,
        frame
    };

    constexpr unsigned pseudo_map_fd = 1;            // BPF_PSEUDO_MAP_FD
    constexpr std::int32_t skb_load_bytes = 26;      // BPF_FUNC_skb_load_bytes
    constexpr std::int32_t sk_select_reuseport = 82; // BPF_FUNC_sk_select_reuseport
    constexpr std::int32_t sk_pass = 1;
    // Offsets count from the UDP header, where the context's packet data starts.
    constexpr std::int32_t udp_header = 8;
    const auto length = static_cast<std::int32_t>(cid_length);

    bpf_assembler code;
    // r7 = the octet at `offset` (r8 when empty); jumps to pass when the datagram is shorter. Scratch at frame - 8.
    const auto read = [&](std::optional<std::int32_t> offset)
    {
        code.emit(move_register, r1, r6, 0, 0);
        if (offset)
        {
            code.emit(move_constant, r2, 0, 0, *offset);
        }
        else
        {
            code.emit(move_register, r2, r8, 0, 0);
        }
        code.emit(move_register, r3, frame, 0, 0);
        code.emit(add_constant, r3, 0, 0, -8);
        code.emit(move_constant, r4, 0, 0, 1);
        code.emit(call, 0, 0, 0, skb_load_bytes);
        code.jump(jump_unequal, r0, 0, bpf_assembler::pass);
        code.emit(load_octet, r7, frame, -8, 0);
    };
    code.emit(move_register, r6, r1, 0, 0); // The context survives the calls.
    read(udp_header);
    // A short header: the connection ID follows the first octet and has the listener's length.
    code.emit(move_constant, r8, 0, 0, udp_header + length);
    code.emit(and_constant, r7, 0, 0, 0x80);
    code.jump(jump_equal, r7, 0, bpf_assembler::select);
    // A long header: its sixth octet is the connection ID's length; other lengths are not the listener's.
    read(udp_header + 5);
    code.jump(jump_unequal, r7, length, bpf_assembler::pass);
    code.emit(move_constant, r8, 0, 0, udp_header + 5 + length);
    code.mark(bpf_assembler::select);
    read(std::nullopt);
    code.jump(jump_at_least, r7, static_cast<std::int32_t>(workers), bpf_assembler::pass);
    code.emit(store_word, frame, r7, -4, 0);
    code.emit(move_register, r1, r6, 0, 0);
    code.emit(load_wide, r2, pseudo_map_fd, 0, map);
    code.emit(0, 0, 0, 0, 0);
    code.emit(move_register, r3, frame, 0, 0);
    code.emit(add_constant, r3, 0, 0, -4);
    code.emit(move_constant, r4, 0, 0, 0);
    code.emit(call, 0, 0, 0, sk_select_reuseport);
    // Without a selected socket (an empty slot after a socket closed), the kernel's hash picks one.
    code.mark(bpf_assembler::pass);
    code.emit(move_constant, r0, 0, 0, sk_pass);
    code.emit(exit, 0, 0, 0, 0);
    return code.finish();
}

#if defined(__linux__)
int attach_index_steering(int socket, std::size_t cid_length) noexcept
{
#if defined(PACE_QUIC_REUSEPORT_CBPF)
    if (cid_length == 0 || cid_length > 20)
    {
        return EINVAL;
    }
    // Classic UDP reuseport filters see the payload starting at byte zero.
    // Return the worker octet, or an invalid index for normal address hashing.
    // Check lengths before every access: an out-of-bounds load would select socket zero.
    const auto length = static_cast<unsigned>(cid_length);
    std::array<sock_filter, 13> filter{{
        BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, length + 1, 0, 10),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 0),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x80, 2, 0),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, length),
        BPF_STMT(BPF_RET | BPF_A, 0),
        BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, length + 6, 0, 4),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 5),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, length, 0, 2),
        BPF_STMT(BPF_LD | BPF_B | BPF_ABS, length + 5),
        BPF_STMT(BPF_RET | BPF_A, 0),
        BPF_STMT(BPF_RET | BPF_K, 0xffffffffU),
    }};
    const sock_fprog program{static_cast<unsigned short>(filter.size()), filter.data()};
    return ::setsockopt(socket, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &program, sizeof(program)) == 0 ? 0 : errno;
#else
    (void)socket;
    (void)cid_length;
    return ENOPROTOOPT;
#endif
}
#endif

udp::socket open_group_socket(
    io_context& io,
    const udp::endpoint& local,
    const udp::bind_options& options,
    group_socket mode
)
{
    const auto family = net::parse_socket_address(local.address, local.port, local.family, local.scope_id).family();
    udp::socket socket(io, family);
    if (mode == group_socket::unbound)
    {
        return socket;
    }
#if defined(SO_REUSEPORT_LB) || defined(SO_REUSEPORT)
#if defined(SO_REUSEPORT_LB)
    // FreeBSD balances among the sockets of a port only with SO_REUSEPORT_LB.
    constexpr int option = SO_REUSEPORT_LB;
#else
    constexpr int option = SO_REUSEPORT;
#endif
    const int enable = 1;
    if (::setsockopt(socket.native_handle(), SOL_SOCKET, option, &enable, sizeof(enable)) != 0)
    {
        throw std::system_error(errno, std::system_category(), "setsockopt(SO_REUSEPORT)");
    }
#else
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "SO_REUSEPORT");
#endif
    socket.bind(local, options);
    return socket;
}

worker_group::worker_group(std::size_t workers, const listener_group_options& options, bool quic_lb_issuer)
    : single_socket(options.single_socket)
    , quic_lb(quic_lb_issuer)
    , kernel_requested(options.kernel_routing)
{
    if (workers == 0 || workers > max_workers)
    {
        throw std::invalid_argument("a QUIC listener group serves 1 to 256 workers");
    }
#if !defined(SO_REUSEPORT) && !defined(SO_REUSEPORT_LB)
    single_socket = true;
#endif
    // Linux spreads the datagrams of a port across its SO_REUSEPORT sockets by their addresses, and FreeBSD with
    // SO_REUSEPORT_LB. Elsewhere one socket may receive them all.
#if defined(__linux__) || defined(SO_REUSEPORT_LB)
    spread = single_socket;
#else
    spread = true;
#endif
    if (options.balance_initial && workers > 1 && !spread && kernel_requested)
    {
        initial = std::make_shared<initial_table>();
        initial->load.resize(workers);
    }
    members.reserve(workers);
    for (std::size_t index = 0; index < workers; ++index)
    {
        members.push_back(std::make_unique<member>());
    }
    crypto::random_bytes(reset_key);
}

worker_group::~worker_group()
{
    crypto::erase(reset_key);
}

group_socket worker_group::socket_for(std::size_t index) const noexcept
{
    if (members.size() == 1)
    {
        return group_socket::none;
    }
    if (single_socket)
    {
        return index == 0 ? group_socket::none : group_socket::unbound;
    }
    return group_socket::reuse_port;
}

void worker_group::attach(std::size_t index, const std::shared_ptr<engine>& owner)
{
    if (index == 0)
    {
        cid_length = owner->cid_length;
        local = owner->port->local;
    }
    else if (owner->cid_length != cid_length)
    {
        throw std::invalid_argument("the workers of a QUIC listener group need connection IDs of one length");
    }
    auto& target = *members[index];
    target.io = &owner->io;
    target.owner = owner;
    if (socket_for(index) == group_socket::unbound)
    {
        const std::scoped_lock lock(linger_mutex);
        ++open_relays;
    }
    target.state.store(member::phase::open, std::memory_order_release);
}

bool worker_group::linger(const std::shared_ptr<engine>& first)
{
    const std::scoped_lock lock(linger_mutex);
    if (!single_socket || open_relays == 0)
    {
        return false;
    }
    keeper = first;
    first_lingers.store(true, std::memory_order_release);
    return true;
}

bool worker_group::accepts(std::size_t index) const noexcept
{
    return members[index]->state.load(std::memory_order_acquire) == member::phase::open
           && (index != 0 || !first_lingers.load(std::memory_order_acquire));
}

void worker_group::set_diagnostic(std::string text)
{
    const std::scoped_lock lock(diagnostic_mutex);
    diagnostic = std::move(text);
}

void worker_group::start()
{
    if (members.size() == 1)
    {
        set_diagnostic("one worker: nothing to route");
        return;
    }
    if (single_socket)
    {
        set_diagnostic("one socket: the first worker receives and sends for every worker");
        return;
    }
    if (!kernel_requested)
    {
        set_diagnostic("kernel routing disabled: datagrams are forwarded in the process");
        return;
    }
#if defined(PACE_QUIC_REUSEPORT_EBPF) || defined(PACE_QUIC_REUSEPORT_CBPF)
    std::vector<int> sockets;
    for (const auto& entry : members)
    {
        const auto owner = entry->owner.lock();
        const auto* native = owner ? engine::binding(*owner->port).native_udp : nullptr;
        if (!native)
        {
            set_diagnostic("a worker has no native UDP socket: datagrams are forwarded in the process");
            return;
        }
        sockets.push_back(native->native_handle());
    }
#if defined(PACE_QUIC_REUSEPORT_EBPF)
    auto error = attach_steering(sockets, cid_length);
#else
    std::string error = "bpf() unavailable";
#endif
#if defined(PACE_QUIC_REUSEPORT_CBPF)
    // An opt-in balanced group binds its UDP sockets in worker order. Unlike a
    // socket map these indices can change after close; route() checks the CID.
    if (!error.empty() && initial)
    {
        if (const auto code = attach_index_steering(sockets.front(), cid_length); code == 0)
        {
            error.clear();
        }
        else
        {
            error += "; SO_ATTACH_REUSEPORT_CBPF: " + std::system_category().message(code);
        }
    }
#endif
    if (!error.empty())
    {
        set_diagnostic("BPF socket selection unavailable, datagrams are forwarded in the process: " + error);
        return;
    }
    routing.store(worker_routing::kernel, std::memory_order_release);
#else
    set_diagnostic("no eBPF socket selection on this platform: datagrams are forwarded in the process");
#endif
}

void worker_group::close(std::size_t index) noexcept
{
    auto& target = *members[index];
    const auto previous = target.state.exchange(member::phase::closed, std::memory_order_acq_rel);
    std::vector<outbound> unsent;
    {
        const std::scoped_lock lock(target.mutex);
        target.inbox.clear();
        pending_relays.fetch_sub(target.outbox.size(), std::memory_order_relaxed);
        unsent.swap(target.outbox);
        target.outcomes.clear();
        target.probes.clear();
    }
    // The relay workers' packets the first worker's socket will not send now.
    for (auto& packet : unsent)
    {
        dropped.fetch_add(1, std::memory_order_relaxed);
        settle(std::move(packet), output_result::failed);
    }
    if (previous != member::phase::open || socket_for(index) != group_socket::unbound)
    {
        return;
    }
    std::shared_ptr<engine> first;
    {
        const std::scoped_lock lock(linger_mutex);
        if (--open_relays == 0)
        {
            first = std::move(keeper);
        }
    }
    if (first)
    {
        // The last relay worker is gone: the first worker's socket closes on its own context.
        try
        {
            first->io.post([first] { first->close(); });
        }
        catch (...)
        {
            first->close(); // Its context has stopped.
        }
    }
}

std::optional<std::size_t> worker_group::owner_of(bytes datagram) const noexcept
{
    if (datagram.empty() || !cid_length)
    {
        return std::nullopt;
    }
    // The last octet of the destination connection ID: after the first octet of a short header, after the version and
    // the length octet of a long one (RFC 8999), whose length must be the listener's.
    auto at = cid_length;
    if ((as_uint(datagram.front()) & 0x80U) != 0)
    {
        if (datagram.size() < 6 || as_uint(datagram[5]) != cid_length)
        {
            return std::nullopt;
        }
        at = 5 + cid_length;
    }
    if (datagram.size() <= at || as_uint(datagram[at]) >= members.size())
    {
        return std::nullopt;
    }
    return as_uint(datagram[at]);
}

initial_assignment::~initial_assignment()
{
    if (!table)
    {
        return;
    }
    const std::scoped_lock lock(table->mutex);
    const auto route = table->routes.find(slot->first);
    if (--route->second.references == 0)
    {
        --table->load[route->second.worker];
        table->routes.erase(route);
    }
}

std::unique_ptr<initial_assignment> worker_group::assign(std::size_t self, bytes datagram)
{
    wire::header header;
    try
    {
        header = wire::inspect(datagram, cid_length);
    }
    catch (const wire::error&)
    {
        return {};
    }
    const auto id = header.destination;
    if (id.size() < 8 || (header.type != kind::initial && header.type != kind::early))
    {
        return {};
    }
    auto result = std::make_unique<initial_assignment>();
    const std::scoped_lock lock(initial->mutex);
    auto position = initial->routes.find(id);
    if (position == initial->routes.end())
    {
        if (header.type != kind::initial || datagram.size() < base_mtu || !accepts(self))
        {
            return {};
        }
        // Keep the receiving socket on ties. Count the first datagram even
        // before the other worker wakes so a burst cannot all pick that worker.
        auto worker = self;
        for (std::size_t i = 0; i < members.size(); ++i)
        {
            if (initial->load[i] < initial->load[worker] && accepts(i))
            {
                worker = i;
            }
        }
        position = initial->routes.emplace(buffer(id.begin(), id.end()), initial_table::entry{worker}).first;
        ++initial->load[worker];
    }
    ++position->second.references;
    result->table = initial;
    // Map nodes are stable until the last holder releases this ID. Read
    // only the immutable key and worker outside the lock.
    result->slot = &*position;
    return result;
}

namespace
{
void deliver_first_flight(
    engine& owner,
    bytes datagram,
    const udp::endpoint& peer,
    const udp::packet_info& info,
    std::unique_ptr<initial_assignment> assignment
)
{
    owner.receive_forwarded(datagram, peer, info);
    const auto it = owner.routes.find(assignment->slot->first);
    if (it != owner.routes.end())
    {
        if (auto connection = it->second.lock())
        {
            io_of(*connection).assignment = std::move(assignment);
        }
    }
}
} // namespace

bool worker_group::route(std::size_t self, bytes datagram, const udp::endpoint& peer, const udp::packet_info& info)
{
    // By default, on systems with address-based distribution, a client's first packets
    // stay where they arrive until the server's IDs take over. A client may choose
    // an ID that names another worker. Where one socket receives everything, spread
    // the first packets by the hash of that ID instead.
    const bool first_packet = client_chosen(datagram);
    // After a reuseport member closes, Linux may move the last socket into
    // its slot. Honour the worker in a Retry CID even if the socket changed.
    const bool balance = first_packet && initial && routing.load(std::memory_order_acquire) == worker_routing::kernel;
    std::optional<std::size_t> target;
    if (!first_packet || spread || balance)
    {
        target = owner_of(datagram);
    }
    if (balance && !target)
    {
        if (auto assignment = assign(self, datagram))
        {
            const auto worker = assignment->slot->second.worker;
            if (worker != self && accepts(worker))
            {
                return forward(worker, datagram, peer, info, std::move(assignment));
            }
            if (worker == self)
            {
                if (auto owner = members[self]->owner.lock())
                {
                    deliver_first_flight(*owner, datagram, peer, info, std::move(assignment));
                    return true;
                }
            }
        }
    }
    if (!target && first_packet && spread)
    {
        target = static_cast<std::size_t>(long_header_hash(datagram) % members.size());
    }
    if (target && *target != self && accepts(*target))
    {
        return forward(*target, datagram, peer, info);
    }
    // A worker that closed has forgotten its connections: the receiving worker answers, with a stateless reset.
    if (accepts(self) || (as_uint(datagram.front()) & 0x80U) == 0)
    {
        return false;
    }
    // The single socket's first worker lingers for the relay workers and takes no new connection.
    const auto hash = long_header_hash(datagram);
    for (std::size_t step = 0; step < members.size(); ++step)
    {
        const auto candidate = static_cast<std::size_t>((hash + step) % members.size());
        if (candidate != self && accepts(candidate))
        {
            return forward(candidate, datagram, peer, info);
        }
    }
    dropped.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool worker_group::forward(
    std::size_t index,
    bytes datagram,
    const udp::endpoint& peer,
    const udp::packet_info& info,
    std::unique_ptr<initial_assignment> assignment
)
{
    auto& target = *members[index];
    {
        const std::scoped_lock lock(target.mutex);
        if (target.inbox.size() >= queue_limit)
        {
            dropped.fetch_add(1, std::memory_order_relaxed); // As on a full socket buffer.
            return true;
        }
        target.inbox.push_back({buffer(datagram.begin(), datagram.end()), peer, info, std::move(assignment)});
        forwarded.fetch_add(1, std::memory_order_relaxed);
        if (std::exchange(target.scheduled, true))
        {
            return true;
        }
    }
    schedule(index, target);
    return true;
}

bool worker_group::relay(outbound packet)
{
    auto& first = *members.front();
    if (first.state.load(std::memory_order_acquire) != member::phase::open)
    {
        dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    members[packet.worker]->relayed.fetch_add(1, std::memory_order_acq_rel);
    {
        const std::scoped_lock lock(first.mutex);
        first.outbox.push_back(std::move(packet));
        pending_relays.fetch_add(1, std::memory_order_relaxed);
        if (std::exchange(first.scheduled, true))
        {
            return true;
        }
    }
    schedule(0, first);
    return true;
}

std::vector<worker_group::outbound> worker_group::take_relayed(std::size_t most)
{
    auto& first = *members.front();
    std::vector<outbound> batch;
    const std::scoped_lock lock(first.mutex);
    if (first.outbox.size() <= most)
    {
        batch.swap(first.outbox);
    }
    else
    {
        const auto end = first.outbox.begin() + static_cast<std::ptrdiff_t>(most);
        batch.assign(std::make_move_iterator(first.outbox.begin()), std::make_move_iterator(end));
        first.outbox.erase(first.outbox.begin(), end);
    }
    pending_relays.fetch_sub(batch.size(), std::memory_order_relaxed);
    return batch;
}

void worker_group::settle(outbound packet, output_result result)
{
    auto& from = *members[packet.worker];
    {
        const std::scoped_lock lock(from.mutex);
        if (from.state.load(std::memory_order_acquire) != member::phase::open)
        {
            return;
        }
        from.outcomes.push_back({std::move(packet.connection), packet.path_id, packet.quic, result});
        if (std::exchange(from.scheduled, true))
        {
            return;
        }
    }
    schedule(packet.worker, from);
}

void worker_group::probe_reset(std::size_t self, bytes token, const udp::endpoint& peer)
{
    if (members.size() == 1 || token.size() != 16)
    {
        return;
    }
    const auto second =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (auto seen = probe_second.load(std::memory_order_relaxed);
        seen != second && probe_second.compare_exchange_strong(seen, second, std::memory_order_relaxed))
    {
        probes.store(0, std::memory_order_relaxed);
    }
    if (probes.fetch_add(1, std::memory_order_relaxed) >= probe_limit)
    {
        return;
    }
    reset_probe probe{.token = {}, .peer = peer};
    std::ranges::copy(token, probe.token.begin());
    for (std::size_t index = 0; index < members.size(); ++index)
    {
        auto& target = *members[index];
        if (index == self || target.state.load(std::memory_order_acquire) != member::phase::open)
        {
            continue;
        }
        {
            const std::scoped_lock lock(target.mutex);
            if (target.probes.size() >= queue_limit)
            {
                continue;
            }
            target.probes.push_back(probe);
            if (std::exchange(target.scheduled, true))
            {
                continue;
            }
        }
        schedule(index, target);
    }
}

void worker_group::schedule(std::size_t index, member& target)
{
    try
    {
        target.io->post([group = shared_from_this(), index] { group->drain(index); });
    }
    catch (...)
    {
        // The worker's context has stopped: nothing will receive or send there again.
        const std::scoped_lock lock(target.mutex);
        target.inbox.clear();
        if (!target.outbox.empty())
        {
            pending_relays.fetch_sub(target.outbox.size(), std::memory_order_relaxed);
            target.outbox.clear();
        }
        target.outcomes.clear();
        target.probes.clear();
        target.scheduled = false;
    }
}

void worker_group::drain(std::size_t index)
{
    auto& target = *members[index];
    std::vector<inbound> input;
    std::vector<outcome> settled;
    std::vector<reset_probe> resets;
    {
        const std::scoped_lock lock(target.mutex);
        input.swap(target.inbox);
        settled.swap(target.outcomes);
        resets.swap(target.probes);
        target.scheduled = false;
    }
    const auto owner = target.owner.lock();
    if (!settled.empty())
    {
        for (auto& packet : settled)
        {
            auto c = packet.connection.lock();
            if (!c || !packet.quic)
            {
                continue;
            }
            try
            {
                c->output_finished(*packet.quic, packet.path_id, packet.result);
            }
            catch (...)
            {
                try
                {
                    c->fail(std::current_exception());
                }
                catch (...)
                {
                    c->stop();
                }
            }
        }
        target.relayed.fetch_sub(settled.size(), std::memory_order_acq_rel);
        if (owner)
        {
            owner->sent.notify();
        }
    }
    if (!owner)
    {
        return;
    }
    for (auto& datagram : input)
    {
        if (!owner->open)
        {
            return;
        }
        if (datagram.assignment)
        {
            deliver_first_flight(
                *owner,
                datagram.payload,
                datagram.peer,
                datagram.info,
                std::move(datagram.assignment)
            );
        }
        else
        {
            owner->receive_forwarded(datagram.payload, datagram.peer, datagram.info);
        }
    }
    for (const auto& probe : resets)
    {
        if (!owner->open)
        {
            return;
        }
        (void)owner->handle_reset(probe.token, probe.peer);
    }
    if (index == 0 && owner->open && pending_relays.load(std::memory_order_relaxed) != 0)
    {
        owner->transmit(*owner->port);
    }
}
} // namespace pace::quic::detail

namespace pace::quic
{
listener_group_base::listener_group_base(std::size_t workers, const listener_group_options& options, bool quic_lb)
    : state_(std::make_shared<detail::worker_group>(workers, options, quic_lb))
{
}

listener_group_base::~listener_group_base() = default;

std::size_t listener_group_base::size() const noexcept
{
    return state_->members.size();
}

udp::endpoint listener_group_base::local_endpoint() const
{
    return state_->local;
}

worker_routing listener_group_base::routing() const noexcept
{
    return state_->routing.load(std::memory_order_acquire);
}

std::string listener_group_base::routing_diagnostic() const
{
    const std::scoped_lock lock(state_->diagnostic_mutex);
    return state_->diagnostic;
}

std::uint64_t listener_group_base::forwarded_datagrams() const noexcept
{
    return state_->forwarded.load(std::memory_order_relaxed);
}

std::uint64_t listener_group_base::dropped_datagrams() const noexcept
{
    return state_->dropped.load(std::memory_order_relaxed);
}

detail::group_socket listener_group_base::socket_mode(std::size_t index) const noexcept
{
    return state_->socket_for(index);
}

detail::group_member listener_group_base::member(std::size_t index) const
{
    return {state_, index};
}

udp::endpoint listener_group_base::reserve(io_context& io, udp::endpoint local) const
{
    if (state_->socket_for(0) != detail::group_socket::reuse_port)
    {
        return local;
    }
    // A socket of the same user that already holds the port with SO_REUSEPORT would join the group, receive part of
    // its datagrams and could replace its eBPF program. A bind without SO_REUSEPORT fails while any socket holds it.
    udp::socket probe(io, std::move(local));
    auto bound = probe.local_endpoint();
    probe.close();
    return bound;
}

void listener_group_base::start()
{
    state_->start();
}
} // namespace pace::quic
