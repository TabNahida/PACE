#pragma once

#include <pace/http/types.hpp>

namespace pace::http
{
/// A request body delivered as owned, nonempty chunks. An empty chunk marks EOF.
struct body_reader
{
    std::function<task<std::string>()> read;
    /// Populated when read() reaches EOF.
    const header_map& trailers;
};

/// Send the response head and optional length, then await each write before reusing its bytes.
/// The server completes the message when the handler returns.
class body_writer
{
    using start_function = std::function<task<void>(response, std::optional<std::size_t>)>;
    using write_function = std::function<task<void>(std::string_view)>;
    start_function start_;
    write_function write_;

public:
    body_writer(start_function begin, write_function send)
        : start_(std::move(begin))
        , write_(std::move(send))
    {
    }

    task<void> start(response head, std::optional<std::size_t> length = {}) const
    {
        return start_(std::move(head), length);
    }

    task<void> write(std::string_view bytes) const
    {
        return write_(bytes);
    }
};

/// The request holds the head. The body endpoints are valid until this invocation returns.
using streaming_handler = std::function<task<void>(request, body_reader&, body_writer&)>;
} // namespace pace::http
