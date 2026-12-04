#pragma once

#include <pace/gateway/edge.hpp>
#include "http/drain.hpp"

namespace pace::gateway
{
// serve_gateway that stops gracefully on `drain` (http::app): the listener closes, so new connections are refused,
// and the accepted connections finish as drain_signal describes. Returns once they have all ended. `drain` belongs
// to the listener's context and outlives the task.
task<void> serve_gateway_drained(
    tcp::listener& listener,
    http::handler handle,
    gateway_options options,
    http::drain_signal& drain
);
} // namespace pace::gateway
