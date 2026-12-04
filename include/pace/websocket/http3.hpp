#pragma once

#if defined(PACE_HAS_WEBSOCKET) && defined(PACE_HAS_HTTP3)
#include <pace/http3/protocol.hpp>
#include <pace/websocket/tunneled.hpp>

#include <string>
#include <vector>

namespace pace::websocket
{
/// Client: the HTTP/3 form of connect(http2::connection&, …).
task<void> connect(
    http3::connection& connection,
    std::string target,
    tunneled_handler handle,
    std::vector<std::string> protocols = {},
    limits bounds = {}
);
} // namespace pace::websocket
#endif
