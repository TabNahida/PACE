#pragma once

#include <pace/http2/protocol.hpp>

namespace pace::http2
{
task<void> serve_prefixed_http2(tcp::stream stream, http::handler handle, limits bounds, std::string pre_read);
} // namespace pace::http2
