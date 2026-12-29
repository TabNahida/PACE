#pragma once
#include <pace/http/types.hpp>

#include <exception>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace pace::http::detail
{
// Handlers may move the entire request, including its target. Do not copy either field on the default path.
class handler_error_context
{
    struct identity
    {
        std::string method;
        std::string target;
    };

    std::optional<identity> saved_;

public:
    void remember(const handler_error_callback& callback, const request& message)
    {
        if (callback)
        {
            saved_.emplace(message.method, message.target);
        }
    }

    // Called from the handler's catch block only. Never replace the cause with an exception from the hook.
    bool report(const handler_error_callback& callback, response& reply, bool started) const noexcept
    {
        if (saved_)
        {
            try
            {
                auto replacement = callback({std::current_exception(), saved_->method, saved_->target, started});
                if (replacement && !started)
                {
                    reply = std::move(*replacement);
                    return true;
                }
            }
            catch (...)
            {
                return false;
            }
        }
        return false;
    }
};

inline bool disconnected(std::error_code reason) noexcept
{
    return reason == std::errc::operation_canceled || reason == std::errc::connection_aborted
           || reason == std::errc::connection_reset || reason == std::errc::broken_pipe;
}
} // namespace pace::http::detail
