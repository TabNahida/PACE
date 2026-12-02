#pragma once

#include <pace/http1/protocol.hpp>

namespace pace::http
{
task<void> serve_prefixed_http1(tcp::stream stream, handler handle, server_options options, std::string pre_read);
#ifdef PACE_HAS_NATIVE_TLS
task<void> serve_native_http1(
    tls::native_stream<tcp::stream> stream,
    handler handle,
    server_options options,
    deadline expires
);
#endif
} // namespace pace::http
