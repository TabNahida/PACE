#pragma once
#include <pace/proxy/protocol.hpp>

namespace pace::proxy
{
std::string environment_url(const address& destination, bool secure);
} // namespace pace::proxy
