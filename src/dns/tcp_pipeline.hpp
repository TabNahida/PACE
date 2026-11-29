#pragma once
#include <pace/net/tcp.hpp>
#include "dns/wire.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <string>

namespace pace::dns
{
/// One full-duplex stream per server on this resolver's context.
class tcp_pipeline
{
    struct session;
    std::map<std::string, std::shared_ptr<session>> sessions_;

public:
    tcp_pipeline() = default;
    tcp_pipeline(const tcp_pipeline&) = delete;
    tcp_pipeline& operator=(const tcp_pipeline&) = delete;
    ~tcp_pipeline();
    task<wire::message> exchange(
        const tcp::endpoint& server,
        const wire::question& question,
        bool strict,
        std::chrono::milliseconds idle_timeout
    );
};
} // namespace pace::dns
