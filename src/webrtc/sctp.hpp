#pragma once
#include <pace/webrtc.hpp>
#include "crypto/bytes.hpp"

#include <array>
#include <deque>
#include <map>
#include <set>

namespace pace::webrtc::detail
{
using crypto::detail::buffer;
using crypto::detail::bytes;
using clock = std::chrono::steady_clock;

struct channel_state
{
    std::uint16_t id = 0, next_send = 0;
    std::string label, protocol;
    data_channel_options options{};
    bool opened = false, closing = false, incoming_reset = false, outgoing_reset = false;
    bool retired = false, pending_accept = false;
    std::optional<std::uint32_t> last_assigned;
    std::size_t queued_bytes = 0;
    std::deque<channel_message> inbox;
};

using stream = std::shared_ptr<channel_state>;

// One instance per authenticated DTLS connection. All clocks are supplied by
// the caller so loss and reordering can also be exercised without real timers.
class sctp_engine
{
public:
    using time = clock::time_point;
    sctp_engine(bool active, const data_description& local, const data_description& peer);
    void ingest(bytes value, time now);
    time advance(time now);
    std::deque<buffer> output;
    bool established = false, stopped = false;
    std::deque<stream> incoming;
    sctp_stats stats;
    const std::size_t send_limit;

    stream open(std::string label, std::string protocol, data_channel_options options = {});
    bool send(channel_state& channel, bytes payload, bool text, time now = {});
    stream accept();
    void expire(time now);
    void stop() noexcept;
    std::optional<channel_message> receive(channel_state& channel);
    void reset(channel_state& channel);

private:
    static constexpr std::size_t mtu = 1120, capacity = std::size_t{512} * 1024, flight_limit = 24, queue_limit = 1024;
    static constexpr std::uint16_t streams = 128;

    // A retransmission decision applies to the whole fragmented message.
    // DCEP and fully reliable DATA do not allocate this state.
    struct policy
    {
        std::uint16_t id = 0, ssn = 0;
        bool ordered = false;
        std::optional<std::uint32_t> retries;
        time deadline;
        std::uint32_t first = 0, last = 0;
        bool abandoned = false;
    };

    struct transmission
    {
        std::uint32_t tsn;
        std::size_t size;
        buffer packet;
        time sent{};
        std::chrono::milliseconds probe_interval{};
        unsigned retries = 0, unanswered = 0, missing = 0;
        bool gap = false;
        std::shared_ptr<policy> delivery{};

        bool abandoned() const noexcept
        {
            return delivery && delivery->abandoned;
        }
    };

    struct part
    {
        std::uint32_t ppid = 0;
        std::optional<std::uint32_t> first, last;
        std::map<std::uint32_t, buffer> pieces;
        std::size_t size = 0;
    };

    struct unordered_piece
    {
        std::uint16_t id;
        unsigned flags;
        std::uint32_t ppid;
        buffer payload;
    };

    struct timer
    {
        buffer packet;
        time due = time::max();
        unsigned retries = 0;
    };

    struct reset_request
    {
        std::uint32_t number, last;
        std::vector<std::uint16_t> ids;
    };

    buffer packet(unsigned type, unsigned flags, bytes payload) const;
    buffer initiate(bool reply) const;
    void init(bytes body, bool reply, time now);
    void chunk(unsigned type, unsigned flags, bytes body, time now);
    void start(timer& control, buffer value, time now);
    void retry(timer& control, time now);
    bool can_queue(std::size_t size) const;
    void enqueue(channel_state& channel, std::uint32_t ppid, bytes payload, time now = {});
    void abandon(policy& delivery);
    void forward(time now);
    void skip(bytes body);
    void unordered_data(std::uint32_t tsn, std::uint16_t id, unsigned flags, std::uint32_t ppid, bytes payload);
    void acknowledge(bytes body, time now);
    void sack();
    void update_window();
    void transmit(time now);
    void retransmit(transmission& data, time now);
    void data(unsigned flags, bytes body);
    void assemble(std::uint16_t id, std::optional<std::uint16_t> through = {});
    void deliver(std::uint16_t id, std::uint32_t ppid, buffer message, bool unordered = false);
    void reconfigure(bytes payload);
    void resets(time now);
    void respond(std::uint32_t number, unsigned result);
    std::size_t window() const;

    const bool active_;
    const std::uint16_t local_port_, remote_port_;
    const std::size_t receive_limit_;
    std::uint16_t negotiated_ = 0;
    std::uint32_t local_tag_, peer_tag_ = 0, first_, next_, cumulative_, received_ = 0;
    std::array<std::byte, 32> cookie_{};
    bool echoing_ = false, cookie_issued_ = false, reconfig_ = false;
    timer handshake_, reset_timer_, forward_timer_;
    std::uint32_t forwarded_ = 0;
    time next_expiry_ = time::max();
    time probe_due_ = time::max();
    std::map<std::uint16_t, stream> channels_;
    std::array<std::uint16_t, streams> expected_{};
    std::deque<transmission> tx_;
    std::size_t sent_ = 0, peer_window_ = 0, cwnd_ = 4 * mtu, threshold_ = capacity, credit_ = 0;
    std::chrono::milliseconds rto_{1000}, srtt_{}, variation_{};
    std::set<std::uint32_t> gaps_;
    std::map<std::pair<std::uint16_t, std::uint16_t>, part> partial_;
    std::map<std::uint32_t, unordered_piece> unordered_;
    std::size_t fragments_ = 0, messages_ = 0;
    std::uint32_t reset_next_, reset_peer_ = 0;
    std::optional<reset_request> sent_reset_, pending_reset_;
};

std::uint32_t sctp_crc(bytes packet);
} // namespace pace::webrtc::detail
