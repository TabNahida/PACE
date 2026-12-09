#pragma once

#include <pace/http3/protocol.hpp>
#include "http/drain.hpp"

#ifdef PACE_HAS_HTTP3
namespace pace::http3
{
// serve_connection that also stops gracefully on `drain`: GOAWAY, then the open streams finish. `drain`, when set,
// belongs to the connection's context and outlives the task.
task<void> serve_drainable_connection(
    transport_connection transport,
    http::handler handle,
    server_options options,
    http::drain_signal* drain
);

// serve_drainable_connection on a borrowed connection.
task<void> serve_drainable_borrowed(
    transport_connection& transport,
    http::handler handle,
    server_options options,
    http::drain_signal* drain
);

// serve that stops gracefully on `drain` (http::app). Connections accepted after the request get GOAWAY at once; the
// accept loop ends when no connection is left, and the call returns once they have all ended. The listener stays
// open for the caller to close. `drain` belongs to the listener's context and outlives the task.
task<void> serve_drained(
    transport_listener& listener,
    http::handler handle,
    server_options options,
    http::drain_signal& drain
);
} // namespace pace::http3
#endif
