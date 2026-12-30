#pragma once

#include <pace/tls/handshake.hpp>

#ifdef PACE_HAS_TLS
namespace pace::tls
{
// Forward outbound handshake records and alerts in wire order. Input may end anywhere in a record.
// A requested KeyUpdate is sent before the next outbound application record.
struct session_output
{
    std::vector<std::byte> outbound{};
    std::vector<std::byte> application{};
    std::vector<std::byte> early_data{};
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
    std::vector<std::byte> outbound{};
    /// Ciphertext the session buffered but did not process, in wire order; empty at a record boundary.
    std::vector<std::byte> unread{};
};

/// TLS over a caller-driven byte transport (sans-I/O). Every returned buffer of records must be sent in order: dropping
/// one desynchronizes the connection. Views returned by accessors stay valid until the session is next modified,
/// moved or destroyed. A moved-from session may only be destroyed or assigned to; its const accessors then report
/// "not connected" and empty values.
class session
{
public:
    [[nodiscard]] static session client(config configuration, std::string peer_name);
    [[nodiscard]] static session server(config configuration);
    ~session();
    session(session&&) noexcept;
    session& operator=(session&&) noexcept;

    /// The client's first flight. Send it.
    [[nodiscard]] std::vector<std::byte> start();
    /// Alert failures in receive() and receive_record() throw alert_error. Drain take_pending_alert() once.
    [[nodiscard]] session_output receive(std::span<const std::byte> ciphertext);
    /// Processes at most one complete record and reports in `consumed` how much input it used. Input that does not
    /// complete a record is buffered and reported consumed. Unconsumed input starts at the next record boundary.
    [[nodiscard]] session_output receive_record(std::span<const std::byte> ciphertext);
    // After a TLS alert error, drain once and send in wire order.
    [[nodiscard]] std::vector<std::byte> take_pending_alert() noexcept;
    [[nodiscard]] std::vector<std::byte> write(std::span<const std::byte> plaintext);
    [[nodiscard]] std::vector<std::byte> write_early(std::span<const std::byte> plaintext);
    // Server response to accepted 0-RTT, protected with its application keys before client Finished.
    [[nodiscard]] std::vector<std::byte> write_early_response(std::span<const std::byte> plaintext);
    [[nodiscard]] bool ech_accepted() const noexcept;
    [[nodiscard]] bool hello_retried() const noexcept;
    [[nodiscard]] bool resumed() const noexcept;
    /// Empty until the handshake completes and on a moved-from session.
    [[nodiscard]] std::optional<negotiated_parameters> negotiated() const noexcept;
    [[nodiscard]] std::uint32_t early_write_capacity() const noexcept;
    [[nodiscard]] bool early_data_accepted() const noexcept;
    [[nodiscard]] std::vector<std::byte> key_update(bool request_peer_update);
    [[nodiscard]] std::vector<std::byte> close_notify();
    /// Leaves the record layer after a completed handshake without close_notify. The session is unusable
    /// afterwards: every operation that would use it throws std::logic_error.
    [[nodiscard]] detached_session detach();
    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] bool peer_closed() const noexcept;
    /// The negotiated ALPN protocol, or an empty view.
    [[nodiscard]] std::string_view selected_protocol() const noexcept;
    [[nodiscard]] std::string_view server_name() const noexcept;
    [[nodiscard]] bool peer_verified() const noexcept;
    [[nodiscard]] const crypto::certificate_chain& peer_certificates() const noexcept;
    /// Server only: whether request_client_certificate() can be called now. Requires a completed TLS 1.3 handshake
    /// with config::post_handshake_auth, a client that offered post-handshake authentication, a protocol other than
    /// h2 (RFC 8740), no pending request and no close_notify in either direction.
    [[nodiscard]] bool post_handshake_auth_available() const noexcept;
    /// Server only: the records of a post-handshake CertificateRequest (RFC 8446 section 4.6.2). Send them, then
    /// keep passing the client's records to receive() until client_certificate_pending() is false. Application data
    /// may arrive before the answer. peer_certificates() and peer_verified() then describe the answer: the verified
    /// chain, or nothing when the client declined. A certificate that fails the configured verification policy
    /// fails the session with bad_certificate; with client_authentication::require, so does an answer without a
    /// certificate, with certificate_required. Throws std::invalid_argument for client_authentication::none and
    /// std::logic_error unless post_handshake_auth_available().
    [[nodiscard]] std::vector<std::byte> request_client_certificate(
        client_authentication policy = client_authentication::request
    );
    /// Whether a post-handshake certificate request still awaits the client's Finished.
    [[nodiscard]] bool client_certificate_pending() const noexcept;

private:
    friend class stream;
    [[nodiscard]] bool early_data_offered() const noexcept;
    // Leave the record layer one direction at a time (tls::stream::leave_read() and leave_write()). TLS 1.3 only:
    // TLS 1.2 throws std::system_error(operation_not_supported). leave_read() returns the buffered ciphertext; later
    // receives throw std::logic_error. After leave_write() the session produces no record: writes throw
    // std::logic_error, close_notify() returns nothing, a requested KeyUpdate is not answered and a post-handshake
    // CertificateRequest, which could not be answered, fails the session without an alert.
    [[nodiscard]] std::vector<std::byte> leave_read();
    void leave_write();

    struct record_input
    {
        std::span<std::byte> wire;
        std::span<const std::byte> application{};
    };

    session_output receive_input(
        std::span<const std::byte> ciphertext,
        bool single_record,
        std::vector<std::byte>&& storage = {},
        record_input* direct = nullptr
    );
    [[nodiscard]] std::size_t stream_write_limit(bool tcp) const noexcept;
    template <class Buffer>
    void write_into(
        std::span<const std::byte>& head,
        std::span<const std::string_view>& tail,
        std::size_t length,
        Buffer& result
    );
    struct implementation;
    explicit session(std::unique_ptr<implementation> state);
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
#endif
