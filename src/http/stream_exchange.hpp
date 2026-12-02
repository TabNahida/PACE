#pragma once

#include <pace/http/router.hpp>
#include <pace/runtime/channel.hpp>

namespace pace::http
{
// One owner coroutine drives the protocol. The handler signals it after consuming input or publishing output.
// H2 copies output into DATA frames. H3 keeps the chunk stable through the transport ACK.
struct stream_exchange
{
    streaming_handler handle;
    std::function<void()> wake;
    channel<bool> readable, writable;
    cancellation_source cancellation;
    header_map trailers;
    std::string input, output;
    std::optional<response> head;
    std::optional<channel<response>> response_head;
    std::size_t received = 0, credit = 0, offset = 0;
    std::optional<std::size_t> remaining;
    std::optional<std::size_t> declared;
    std::optional<std::size_t> limit;
    bool eof = false, started = false, finished = false, suppress = false, resume = false, deferred = false,
         closed = false;

    stream_exchange(
        io_context& io,
        streaming_handler route,
        std::function<void()> notify,
        std::optional<std::size_t> maximum
    )
        : handle(std::move(route))
        , wake(std::move(notify))
        , readable(io, 1)
        , writable(io, 1)
        , limit(maximum)
    {
    }

    bool accepts(std::size_t size) const noexcept
    {
        return !limit || size <= *limit - received;
    }

    void append(const uint8_t* data, std::size_t size)
    {
        if (!accepts(size))
        {
            throw std::length_error("HTTP streamed request body limit");
        }
        if (limit)
        {
            received += size;
        }
        if (finished && !response_head)
        {
            credit += size;
            wake();
            return;
        }
        input.append(reinterpret_cast<const char*>(data), size);
        readable.try_send(true);
    }

    void end_input()
    {
        eof = true;
        readable.close();
    }

    void close()
    {
        closed = true;
        cancellation.request_cancellation();
        readable.close();
        writable.close();
        if (response_head)
        {
            response_head->close();
        }
    }

    void check_open() const
    {
        if (closed)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
    }

    task<std::string> read()
    {
        while (input.empty() && !eof && !closed)
        {
            (void)co_await readable.receive();
        }
        if (!response_head || !eof)
        {
            check_open();
        }
        credit += input.size();
        wake();
        co_return std::exchange(input, {});
    }

    task<void> write(std::string_view bytes)
    {
        check_open();
        if (!started || (remaining && bytes.size() > *remaining) || !output.empty())
        {
            throw std::logic_error("invalid streamed response write");
        }
        if (remaining)
        {
            *remaining -= bytes.size();
        }
        while (!suppress && !bytes.empty())
        {
            const auto n = std::min<std::size_t>(16384, bytes.size());
            output.assign(bytes.substr(0, n));
            bytes.remove_prefix(n);
            offset = 0;
            resume = true;
            wake();
            (void)co_await writable.receive();
            check_open();
        }
    }

    task<void> invoke(request incoming)
    {
        const bool head_request = incoming.method == "HEAD";
        body_reader reader{[this] { return read(); }, trailers};
        body_writer writer{
            [&](response metadata, std::optional<std::size_t> size) -> task<void>
            {
                check_open();
                if (started || !metadata.body.empty() || !metadata.trailers.empty() || (limit && size > limit))
                {
                    throw std::invalid_argument("invalid streamed response head or length");
                }
                suppress = head_request || metadata.status == 204 || metadata.status == 205 || metadata.status == 304;
                declared = size;
                remaining = size ? size : limit;
                head.emplace(std::move(metadata));
                started = true;
                wake();
                co_return;
            },
            [this](std::string_view bytes) { return write(bytes); }
        };
        co_await handle(std::move(incoming), reader, writer);
        if (!started || (!suppress && declared && remaining.value_or(0)))
        {
            throw std::logic_error("incomplete streamed response");
        }
        finish();
    }

    void finish()
    {
        finished = resume = true;
        credit += input.size();
        input.clear();
        wake();
    }

    void discard_response()
    {
        head.reset();
        started = false;
        finish();
    }

    void release_output()
    {
        output.clear();
        offset = 0;
        writable.try_send(true);
    }
};
} // namespace pace::http
