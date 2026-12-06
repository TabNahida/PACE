#pragma once

#include <pace/runtime/ascii.hpp>

namespace pace::http
{
inline bool hop_field(std::string_view name) noexcept
{
    using ascii::iequals;
    return iequals(name, "connection") || iequals(name, "keep-alive") || iequals(name, "proxy-connection")
           || iequals(name, "proxy-authenticate") || iequals(name, "proxy-authorization") || iequals(name, "te")
           || iequals(name, "trailer") || iequals(name, "transfer-encoding") || iequals(name, "upgrade")
           || iequals(name, "content-length") || name.starts_with(':');
}
} // namespace pace::http
