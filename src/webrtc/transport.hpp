#pragma once
#include <pace/crypto/key_exchange.hpp>
#include <pace/webrtc.hpp>
#include "tls/wire.hpp"
#include "webrtc/dtls.hpp"

#include <deque>
#include <map>

namespace pace::webrtc::detail
{
using tls::wire::buffer;
using tls::wire::bytes;

// Native DTLS 1.2 profile for a single, already nominated ICE pair. One full
// handshake, mandatory EMS, mutual ECDSA P-256 and ECDHE, no renegotiation.
class dtls_engine
{
public:
    dtls_engine(
        std::shared_ptr<const crypto::credentials> identity,
        const data_description& local,
        const data_description& peer
    );
    void ingest(bytes datagram);
    void retransmit();
    buffer write(bytes data);
    buffer shutdown();
    buffer fail(tls::wire::alert_description description);
    std::optional<buffer> read();
    std::vector<buffer> drain();
    std::vector<buffer> drain_datagrams();

    bool ready() const noexcept
    {
        return expected_ == complete;
    }

    bool closed() const noexcept
    {
        return closed_;
    }

    bool active() const noexcept
    {
        return client_;
    }

    const crypto::certificate_chain& certificates() const noexcept
    {
        return certificates_;
    }

    unsigned flight() const noexcept
    {
        return send_seq_;
    }

private:
    enum message : unsigned
    {
        client_hello = 1,
        server_hello = 2,
        hello_verify = 3,
        certificate = 11,
        server_key = 12,
        certificate_request = 13,
        server_done = 14,
        certificate_verify = 15,
        client_key = 16,
        finished = 20,
        complete = 256
    };

    struct record
    {
        unsigned type, epoch;
        buffer data;
    };

    struct traffic
    {
        crypto::aead cipher;
        std::array<std::byte, 4> salt;
    };

    void send_hello(bytes cookie);
    void server_flight(bytes hello);
    void client_flight();
    void consume(unsigned type, bytes body);
    void send_certificate();
    void derive(bytes share);
    void send_finished();
    buffer proof(bool client) const;
    void emit(unsigned type, bytes body);
    void fragments(bytes payload, unsigned epoch);
    void queue(unsigned type, unsigned epoch, bytes payload);
    buffer encode(unsigned type, unsigned epoch, bytes payload);
    void decrypt(bytes packet);
    void dispatch(unsigned type, unsigned epoch, bytes payload);

    bool client_, ccs_ = false, closed_ = false;
    unsigned expected_, send_seq_ = 0, recv_seq_ = 0, fragments_ = 0;
    std::shared_ptr<const crypto::credentials> identity_;
    data_description peer_;
    crypto::certificate_chain certificates_;
    buffer client_random_, server_random_, transcript_, peer_finished_, server_share_;
    std::optional<crypto::key_exchange> exchange_;
    crypto::secret_buffer master_;
    std::map<unsigned, handshake_message> pending_;
    std::vector<record> flight_;
    std::vector<buffer> outbound_, deferred_;
    std::deque<buffer> application_;

    std::optional<traffic> tx_, rx_;
    std::array<std::uint64_t, 2> sequence_{};
    std::uint64_t highest_ = 0, window_ = 0;
};
} // namespace pace::webrtc::detail
