#pragma once

// WebSocket clients and servers. The HTTP/2 and HTTP/3 headers guard themselves on their own build options.
#ifdef PACE_HAS_WEBSOCKET
#include <pace/websocket/http2.hpp>
#include <pace/websocket/http3.hpp>
#include <pace/websocket/stream.hpp>
#include <pace/websocket/tunneled.hpp>
#endif
