#pragma once

#include <pace/net/socket_options.hpp>
#include <pace/runtime/platform.hpp>

#include <cstddef>
#include <functional>
#include <optional>

namespace pace
{
class io_context;

namespace tls
{
struct config;
} // namespace tls

namespace tcp
{
/// Applied after selecting the destination family and before the first native connect.
struct connect_options
{
    socket_options socket{};
    /// Called synchronously with the borrowed final handle. Throw to abort the attempt. Copies of the options share
    /// copies of the callable.
    std::function<void(native_socket_type)> pre_connect{};
};
} // namespace tcp

/// Options of a direct TCP, UDP or TLS client call. The call's time budget is not here: coroutine forms inherit the
/// operation boundary they run in (with_deadline, with_options) and blocking forms take blocking_options.
struct client_options
{
    /// Async calls never switch contexts: when set, it must be the running context (std::logic_error otherwise).
    /// Blocking calls own a fresh context and reject it (std::invalid_argument).
    io_context* context = nullptr;
    /// Exchange limit: defaults to 1 MiB for TCP/TLS and 65536 bytes for UDP.
    std::optional<std::size_t> max_reply_size{};
    /// Borrowed until TLS connect/exchange finishes. Null selects verified system trust.
    const tls::config* tls = nullptr;
    /// Native connect settings for TCP and TLS.
    tcp::connect_options transport{};
};
} // namespace pace
