#pragma once
#include <pace/net/tcp.hpp>
#include "dns/wire.hpp"

#include <functional>

namespace pace::dns
{
/// The encrypted module installs one context-affine driver per resolver. The immutable configuration
/// also identifies the upstream's trust policy in the cache key.
struct transport
{
    using driver = unique_function<task<wire::message>(const tcp::endpoint&, const wire::question&, bool)>;
    std::uint16_t default_port;
    std::function<driver()> create;
};
} // namespace pace::dns
