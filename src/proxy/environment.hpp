#pragma once
#include <pace/proxy/protocol.hpp>

namespace pace::proxy
{
// The proxy URL the environment selects for `destination` (see chain::from_environment), or empty.
std::string environment_url(const address& destination, std::string_view scheme);
} // namespace pace::proxy
