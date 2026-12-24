#pragma once

// Gateway services: static files, reverse proxy, caches and load balancing, and the multi-protocol http::app.
#ifdef PACE_HAS_HTTP1
#include <pace/gateway/edge.hpp>
#include <pace/gateway/observer.hpp>
#include <pace/gateway/services.hpp>
#include <pace/http/app.hpp>
#endif
