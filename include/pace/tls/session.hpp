#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS
namespace pace::tls
{
// Forward outbound handshake records and alerts in wire order. Input may end anywhere in a record.
// A requested KeyUpdate is sent before the next outbound application record.
struct session_output
{
    std::vector<std::byte> outbound;
    std::vector<std::byte> application;
    std::vector<std::byte> early_data;
    /// Input bytes processed or buffered as an incomplete record. Input after a close_notify is not consumed.
    std::size_t consumed = 0;
    /// Whether a complete application-data record was processed. Its plaintext, possibly empty, is in
    /// `application`.
    bool application_record = false;
};

/// What a detached session leaves to its caller.
struct detached_session
{
    /// Records the session would still send, such as a requested KeyUpdate response. A KeyUpdate response is only
    /// owed before another application record; a caller switching to raw bytes normally drops it.
    std::vector<std::byte> outbound;
    /// Ciphertext the session buffered but did not process, in wire order; empty at a record boundary.
    std::vector<std::byte> unread;
};

class session
{
public:
    static session client(config configuration, std::string peer_name);
    static session server(config configuration);
    ~session();
    session(session&&) noexcept;
    session& operator=(session&&) noexcept;

    std::vector<std::byte> start();
    session_output receive(std::span<const std::byte> ciphertext);
    /// Processes at most one complete record and reports in `consumed` how much input it used. Input that does not
    /// complete a record is buffered and reported consumed. Unconsumed input starts at the next record boundary.
    session_output receive_record(std::span<const std::byte> ciphertext);
    // After a TLS alert error, drain once and send in wire order.
    std::vector<std::byte> take_pending_alert() noexcept;
    std::vector<std::byte> write(std::span<const std::byte> plaintext);
    std::vector<std::byte> write_early(std::span<const std::byte> plaintext);
    // Server response to accepted 0-RTT, protected with its application keys before client Finished.
    std::vector<std::byte> write_early_response(std::span<const std::byte> plaintext);
    bool ech_accepted() const noexcept;
    bool hello_retried() const noexcept;
    bool resumed() const noexcept;
    std::uint32_t early_write_capacity() const noexcept;
    bool early_data_accepted() const noexcept;
    std::vector<std::byte> key_update(bool request_peer_update);
    std::vector<std::byte> close_notify();
    /// Leaves the record layer after a completed handshake without close_notify. The session is unusable
    /// afterwards: every operation that would use it throws std::logic_error.
    detached_session detach();
    bool connected() const noexcept;
    bool peer_closed() const noexcept;
    std::string_view alpn() const noexcept;
    std::string_view server_name() const noexcept;
    bool peer_verified() const noexcept;
    const crypto::certificate_chain& peer_certificates() const noexcept;

private:
    friend class stream;
    bool early_data_offered() const noexcept;
    session_output receive_input(std::span<const std::byte> ciphertext, bool single_record);
    struct implementation;
    explicit session(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
