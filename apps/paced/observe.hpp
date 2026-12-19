#pragma once

#include <pace/http/app.hpp>
#ifdef PACE_HAS_CRYPTO
#include <pace/crypto/primitives.hpp>
#endif

#include <filesystem>
#include <memory>
#include <optional>

namespace paced
{
inline std::string_view crypto_backend() noexcept
{
#ifdef PACE_HAS_CRYPTO
    return pace::crypto::provider_name();
#else
    return "none";
#endif
}

struct settings
{
    std::optional<pace::tcp::endpoint> listen;
    std::filesystem::path access_log;
    std::size_t capacity = 4096;
    bool client_ip = false;
};

// Configure the immutable label set before the application starts. check never starts threads or opens files.
class monitor
{
public:
    monitor();
    ~monitor();
    void configure(pace::http::app& server, settings options);
    void site(const std::string& name);
    void proxy(std::string prefix, std::size_t upstreams);
    void start();

private:
    struct state;
    std::unique_ptr<state> state_;
};
} // namespace paced
