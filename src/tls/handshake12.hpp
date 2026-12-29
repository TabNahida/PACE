#pragma once

#include <pace/tls/handshake.hpp>
#include "tls/record.hpp"

namespace pace::tls
{
class resumable_authentication;

namespace detail
{
class handshake12
{
public:
    handshake12(config configuration, bool client, std::string peer_name);
    ~handshake12();
    std::vector<std::byte> start();
    void use_client_hello(std::span<const std::byte> message, resumable_authentication&& verified);
    void consume(std::span<const std::byte> message, std::vector<std::byte>& outbound);
    void change_cipher_spec();
    bool resumed() const noexcept;
    std::optional<negotiated_parameters> negotiated() const noexcept;
    bool connected() const noexcept;
    std::uint16_t peer_record_limit() const noexcept;
    // The largest handshake message, with its header, to buffer from the peer when it starts with `type`.
    std::size_t peer_message_limit(unsigned type) const noexcept;
    bool protected_input() const noexcept;
    bool can_write_before_close(std::size_t records) const noexcept;
    plaintext_record decode(std::span<const std::byte> record);
    std::vector<std::byte> encode(content_type type, std::span<const std::byte> payload);
    std::string_view alpn() const noexcept;
    std::string_view server_name() const noexcept;
    bool peer_verified() const noexcept;
    const crypto::certificate_chain& peer_certificates() const noexcept;

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace detail

using detail::handshake12;
} // namespace pace::tls
