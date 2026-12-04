#pragma once
#include <pace/proxy/gss.hpp>
#ifdef PACE_HAS_SOCKS5_GSSAPI
#ifdef _WIN32
#define SECURITY_WIN32
#include <security.h>
#elif defined(__APPLE__)
#include <GSS/GSS.h>
#else
#include <gssapi/gssapi.h>
#endif

namespace pace::proxy
{
class gss_context
{
public:
    gss_context(role as, std::string_view service, bool datagram);
    ~gss_context();
    gss_context(const gss_context&) = delete;
    gss_context& operator=(const gss_context&) = delete;
    gss_context(gss_context&&) = delete;
    gss_context& operator=(gss_context&&) = delete;
    std::pair<bool, std::string> step(std::string token);
    std::size_t capacity(std::size_t wire, bool encrypt);
    std::string wrap(std::string plain, bool encrypt);
    std::pair<bool, std::string> unwrap(std::string token, bool datagram = false);
    std::string user;

private:
    proxy::role role_;
    bool datagram_;
    bool sequence_ = false;
    bool replay_ = false;
    std::optional<std::uint64_t> last_stream_sequence_;
    std::optional<std::uint64_t> newest_packet_;
    std::uint64_t packet_window_ = 0;
    void check_sequence(const std::optional<std::uint64_t>& sequence, bool datagram);
#ifdef _WIN32
    CredHandle credentials_{};
    CtxtHandle context_{};
    std::string principal_;
    std::uint64_t send_sequence_ = 0;
    bool initialized_ = false;
#else
    gss_ctx_id_t context_ = GSS_C_NO_CONTEXT;
    gss_name_t principal_ = GSS_C_NO_NAME;
#endif
};
} // namespace pace::proxy
#endif
