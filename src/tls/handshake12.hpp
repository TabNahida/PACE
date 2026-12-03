#pragma once

#include <pace/tls/handshake.hpp>
#include "tls/record.hpp"

namespace pace::tls
{
class resumable_authentication;

class handshake12
{
public:
    handshake12(config configuration, bool client, std::string peer_name);
    ~handshake12();
    crypto::buffer start();
    void use_client_hello(crypto::bytes message, resumable_authentication&& verified);
    void consume(crypto::bytes message, crypto::buffer& outbound);
    void change_cipher_spec();
    bool resumed() const noexcept;
    bool connected() const noexcept;
    std::uint16_t peer_record_limit() const noexcept;
    bool protected_input() const noexcept;
    bool can_write_before_close(std::size_t records) const noexcept;
    plaintext_record decode(crypto::bytes record);
    crypto::buffer encode(content_type type, crypto::bytes payload);
    std::string_view alpn() const noexcept;
    std::string_view server_name() const noexcept;
    bool peer_verified() const noexcept;
    const crypto::certificate_chain& peer_certificates() const noexcept;

private:
    struct implementation;
    std::unique_ptr<implementation> impl_;
};
} // namespace pace::tls
