#pragma once

// Every module enabled in this build. Prefer a module's own header, such as <pace/net.hpp>.
#include <pace/http.hpp>
#include <pace/net.hpp>
#include <pace/runtime.hpp>
#ifdef PACE_HAS_CRYPTO
#include <pace/crypto.hpp>
#endif
#ifdef PACE_HAS_TLS
#include <pace/tls.hpp>
#endif
#ifdef PACE_HAS_DNS
#include <pace/dns.hpp>
#endif
#ifdef PACE_HAS_QUIC
#include <pace/quic.hpp>
#endif
#ifdef PACE_HAS_HTTP1
#include <pace/gateway.hpp>
#include <pace/http1.hpp>
#endif
#ifdef PACE_HAS_HTTP2
#include <pace/http2.hpp>
#endif
#ifdef PACE_HAS_HTTP3
#include <pace/http3.hpp>
#endif
#ifdef PACE_HAS_HTTP_CLIENT
#include <pace/http_client.hpp>
#endif
#ifdef PACE_HAS_WEBSOCKET
#include <pace/websocket.hpp>
#endif
#ifdef PACE_HAS_P2P
#include <pace/p2p.hpp>
#endif
#ifdef PACE_HAS_WEBRTC
#include <pace/webrtc.hpp>
#endif
#ifdef PACE_HAS_WEBTRANSPORT
#include <pace/webtransport.hpp>
#endif
#ifdef PACE_HAS_PROXY
#include <pace/proxy.hpp>
#endif
