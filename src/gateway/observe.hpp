#pragma once

#include <pace/gateway/observer.hpp>
#include <pace/http/router.hpp>

namespace pace::http::detail
{
handler observe_handler(std::shared_ptr<gateway::observer> sink, std::size_t site, handler inner);
} // namespace pace::http::detail
