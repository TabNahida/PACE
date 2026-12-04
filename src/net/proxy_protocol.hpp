#pragma once

#include <pace/net/proxy_protocol.hpp>

#include <array>

namespace pace::detail
{
// The trusted sources and limits of a PROXY-protocol listener.
struct proxy_policy
{
    struct network
    {
        address_family family;
        std::array<unsigned char, 16> bytes;
        unsigned prefix;
    };

    std::vector<network> trusted;
    std::chrono::milliseconds timeout;
    std::size_t maximum;

    explicit proxy_policy(const tcp::proxy_protocol_options& options);
    bool trusts(const tcp::endpoint& peer) const;

    static bool pending(const tcp::stream& stream) noexcept
    {
        return static_cast<bool>(stream.pending_proxy_policy_);
    }

    static deadline accept_deadline(const tcp::stream& stream, std::chrono::milliseconds timeout) noexcept
    {
        const auto expires = deadline::after(timeout);
        return pending(stream) ? earlier(expires, deadline(stream.proxy_deadline_)) : expires;
    }
};
} // namespace pace::detail

namespace pace::net
{
using detail::proxy_policy;

task<std::shared_ptr<const proxy_protocol::header>> read_proxy_header(tcp::stream& stream, const proxy_policy& policy);
} // namespace pace::net
