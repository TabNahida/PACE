#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS
namespace pace::tls
{
// Forward outbound handshake records and alerts in wire order. Input may end anywhere in a record.
// A requested KeyUpdate is sent before the next outbound application record.
struct session_output
{
    crypto::buffer outbound;
    crypto::buffer application;
    crypto::buffer early_data;
};

class session
{
public:
    static session client(config configuration, std::string peer_name);
    static session server(config configuration);
    ~session();
    session(session&&) noexcept;
    session& operator=(session&&) noexcept;

    crypto::buffer start();
    session_output receive(crypto::bytes ciphertext);
    // After a TLS alert error, drain once and send in wire order.
    crypto::buffer take_pending_alert() noexcept;
    crypto::buffer write(crypto::bytes plaintext);
    crypto::buffer write_early(crypto::bytes plaintext);
    // Server response to accepted 0-RTT, protected with its application keys before client Finished.
    crypto::buffer write_early_response(crypto::bytes plaintext);
    bool ech_accepted() const noexcept;
    bool hello_retried() const noexcept;
    bool resumed() const noexcept;
    std::uint32_t early_write_capacity() const noexcept;
    bool early_data_accepted() const noexcept;
    crypto::buffer key_update(bool request_peer_update);
    crypto::buffer close_notify();
    bool connected() const noexcept;
    bool peer_closed() const noexcept;
    std::string_view alpn() const noexcept;
    std::string_view server_name() const noexcept;
    bool peer_verified() const noexcept;
    const crypto::certificate_chain& peer_certificates() const noexcept;

private:
    friend class stream;
    bool early_data_offered() const noexcept;
    struct implementation;
    explicit session(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
