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
    explicit gss_context(side role, const std::string& service);
    ~gss_context();
    gss_context(const gss_context&) = delete;
    gss_context& operator=(const gss_context&) = delete;
    gss_context(gss_context&&) = delete;
    gss_context& operator=(gss_context&&) = delete;
    std::pair<bool, std::string> step(std::string token);
    std::size_t capacity(std::size_t wire, bool encrypt);
    std::string wrap(std::string plain, bool encrypt);
    std::pair<bool, std::string> unwrap(std::string token);
    std::string user;

private:
    side role_;
#ifdef _WIN32
    CredHandle credentials_{};
    CtxtHandle context_{};
    std::string principal_;
    bool initialized_ = false;
#else
    gss_ctx_id_t context_ = GSS_C_NO_CONTEXT;
    gss_name_t principal_ = GSS_C_NO_NAME;
#endif
};
} // namespace pace::proxy
#endif
