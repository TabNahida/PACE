#pragma once
#include <pace/tls/stream.hpp>
#ifdef PACE_HAS_NATIVE_TLS
#include <pace/tls/handshake.hpp>
#endif

#include <initializer_list>
#include <optional>

namespace pace::tls
{
#ifdef PACE_HAS_TLS
// Internal single-owner adapter. It holds TLS's normal operation guard while a
// multiplexed protocol drives nonblocking progress and waits outside OpenSSL.
// It does not permit simultaneous public TLS operations.
class tls_driver
{
public:
#ifdef PACE_HAS_NATIVE_TLS
    static std::optional<config> client_settings(const context& source);
    static void configure_client(context& target, const config& settings);
    static void require_client_certificate_for_testing(context& target);
#endif
    static const tcp::stream* tcp_transport(const tls::stream& stream) noexcept;
    static void set_client_alpn(tls::stream& stream, std::initializer_list<std::string_view> protocols);

    explicit tls_driver(tls::stream& stream);
    ~tls_driver();
    tls_driver(const tls_driver&) = delete;
    tls_driver& operator=(const tls_driver&) = delete;
    std::optional<std::size_t> read(std::span<char> bytes);
    std::size_t write(std::string_view bytes);
    bool progress();
    bool drained() const noexcept;
    native_socket_type native_handle() const noexcept;
    bool write_wait() const noexcept;
    bool either_wait() const noexcept;

    bool read_allowed() const noexcept
    {
        return !write_retry_;
    }

    bool write_allowed() const noexcept;

private:
    tls::stream& stream_;
    tcp::stream* socket_ = nullptr; // The constructor requires a TCP-backed stream.
    const char* write_data_ = nullptr;
    std::size_t write_size_ = 0;
    bool write_retry_ = false, write_wants_write_ = false, read_wants_write_ = false;
};
#endif
} // namespace pace::tls
