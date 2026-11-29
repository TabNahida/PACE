#pragma once

#include <pace/tls/handshake.hpp>

#include <ngtcp2/ngtcp2.h>

namespace pace::quic
{
class native_handshake
{
public:
    native_handshake(
        ngtcp2_conn*,
        const tls::config& cfg,
        bool server,
        const std::string& name,
        const ngtcp2_cid& scid
    );
    void start();
    void receive(ngtcp2_encryption_level, crypto::bytes);
    tls::handshake13 engine;
    bool early_keys = false;

private:
    ngtcp2_conn* conn_;
    bool server_, handshake_keys_ = false, app_write_ = false, complete_ = false, parameters_ = false;
    std::array<crypto::buffer, 3> pending_;
    crypto::buffer remembered_;
    void sync();
    void submit(const tls::handshake_message&);
    void install(tls::encryption_level, crypto::direction);
};
} // namespace pace::quic
