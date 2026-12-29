#pragma once

#include <pace/http/router.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/sync.hpp>
#include "http/body_writer.hpp"
#include "http/datagram.hpp"

#include <vector>

namespace pace::http
{
// An error scoped to a single peer stream. Other requests can keep using the connection.
class stream_failure : public protocol_error
{
public:
    using protocol_error::protocol_error;
};

inline tunnel require_open_tunnel(std::optional<tunnel>&& stream)
{
    if (!stream)
    {
        throw protocol_error("CONNECT completed without a tunnel");
    }
    return std::move(stream).value();
}

// One owner coroutine drives the protocol. The handler signals it after consuming input or publishing output.
// Backends release an output chunk once the transport no longer needs to borrow its storage.
struct stream_exchange
{
    static const buffered_response_start* buffered_sender(const body_writer& writer)
    {
        return writer.start_.target<buffered_response_start>();
    }

    // The inbox through which the connection delivers this request's HTTP Datagrams (HTTP/3), or null.
    static detail::datagram_inbox* datagram_inbox(const body_writer& writer) noexcept
    {
        return writer.datagrams_.get();
    }

    detail::streaming_function handle;
    std::function<void()> wake;
    // A stream has one reader and one writer on the owning context. Keep the
    // wakeups inline, with EOF, shutdown and failure carried by the flow itself.
    async_event readable, writable;
    cancellation_source cancellation;
    header_map trailers;
    header_map outgoing_trailers;
    std::string input, output_storage;
    std::string_view output;
    static constexpr std::size_t max_informational = 8;
    std::optional<response> head;
    std::vector<response> informational;
    std::size_t sent_informational = 0;
    std::optional<std::size_t> buffered_limit;
    std::exception_ptr failure;
    std::optional<channel<response>> response_head;
    std::shared_ptr<detail::datagram_inbox> datagrams;
    std::size_t received = 0, credit = 0, offset = 0;
    std::optional<std::size_t> remaining;
    std::optional<std::size_t> declared;
    std::optional<std::size_t> limit;
    bool eof = false, started = false, finished = false, suppress = false, resume = false, deferred = false,
         closed = false;
    bool multiplexed = false, tunneled = false;
    bool write_finished = false, datagram_protocol = false;
    bool borrow_output = false;
    std::size_t preferred_input = 0;

    stream_exchange(
        io_context& io,
        detail::streaming_function route,
        std::function<void()> notify,
        std::optional<std::size_t> maximum,
        pace::deadline expires = {}
    )
        : handle(std::move(route))
        , wake(std::move(notify))
        , readable(io)
        , writable(io)
        , cancellation(expires)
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
            throw protocol_error(std::errc::message_size, "HTTP streamed body limit");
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
        readable.set();
    }

    void end_input()
    {
        eof = true;
        if (datagrams && datagrams->active)
        {
            datagrams->end_input();
        }
        readable.set();
    }

    void close()
    {
        closed = true;
        if (datagrams)
        {
            datagrams->finish();
        }
        // Let tunnel I/O report a peer failure through its channels and stored exception. A tunnel that both ends
        // finished in order (a datagram tunnel's owner closes it when it is destroyed) has nothing left to cancel:
        // cancelling would report its handler as cancelled, and the stream would be reset after its FIN.
        if ((!tunneled || !failure) && !(tunneled && write_finished && eof))
        {
            cancellation.request_cancellation();
        }
        readable.set();
        writable.set();
        if (response_head)
        {
            response_head->close();
        }
    }

    void check_failure() const
    {
        if (failure)
        {
            std::rethrow_exception(failure);
        }
    }

    void accept_tunnel() noexcept
    {
        tunneled = true;
        limit.reset();
        remaining.reset();
    }

    void check_open() const
    {
        check_failure();
        if (closed)
        {
            throw std::system_error(std::make_error_code(std::errc::operation_canceled));
        }
    }

    task<std::string> read()
    {
        while (input.empty() && !eof && !closed)
        {
            co_await readable.wait();
        }
        check_failure();
        if (!response_head || !eof)
        {
            check_open();
        }
        credit += input.size();
        wake();
        co_return std::exchange(input, {});
    }

    task<void> deliver_response(const response& metadata, const streamed_response_handler& receive)
    {
        auto reader = detail::body_access::reader([this] { return read(); }, trailers);
        co_await receive(metadata, reader);
        while (!(co_await read()).empty())
        {
        }
    }

    task<void> write(std::string_view bytes, bool final = false)
    {
        check_open();
        if (!started || write_finished || (remaining && bytes.size() > *remaining) || !output.empty())
        {
            throw std::logic_error("invalid streamed response write");
        }
        if (remaining)
        {
            *remaining -= bytes.size();
        }

        // A body_writer's source stays valid through write(). Withdraw a borrowed view even if the writer is
        // cancelled while waiting for credit. Other backends can retain their owned storage after a reset.
        struct reset_borrow
        {
            stream_exchange& flow;

            explicit reset_borrow(stream_exchange& owner) noexcept
                : flow(owner)
            {
            }

            reset_borrow(const reset_borrow&) = delete;
            reset_borrow& operator=(const reset_borrow&) = delete;

            ~reset_borrow()
            {
                if (flow.borrow_output)
                {
                    flow.output = {};
                    flow.offset = 0;
                }
            }
        } guard{*this};

        while (!suppress && !bytes.empty())
        {
            const auto n = std::min<std::size_t>(borrow_output ? 65536 : 16384, bytes.size());
            if (borrow_output)
            {
                output = bytes.substr(0, n);
            }
            else
            {
                output_storage.assign(bytes.substr(0, n));
                output = output_storage;
            }
            bytes.remove_prefix(n);
            if (final && bytes.empty())
            {
                write_finished = true;
            }
            offset = 0;
            resume = true;
            wake();
            co_await writable.wait();
            check_open();
        }
    }

    void start_output(response metadata, std::optional<std::size_t> size, bool head_request, bool tunneled = false)
    {
        check_open();
        if (started || !metadata.body_view().empty() || !metadata.trailers.empty() || (limit && size > limit))
        {
            throw std::invalid_argument("invalid streamed response head or length");
        }
        suppress =
            !tunneled && (head_request || metadata.status == 204 || metadata.status == 205 || metadata.status == 304);
        declared = size;
        remaining = size ? size : limit;
        head.emplace(std::move(metadata));
        started = true;
        wake();
    }

    task<void> finish_output(header_map fields)
    {
        check_open();
        if (!started || write_finished || !output.empty() || (!suppress && declared && remaining.value_or(0)))
        {
            throw std::logic_error("invalid streamed response completion");
        }
        outgoing_trailers = std::move(fields);
        write_finished = resume = true;
        wake();
        co_return;
    }

    struct tunnel_stream
    {
        stream_exchange& owner;
        io_context& io;

        task<std::size_t> read_some(std::span<std::byte> bytes)
        {
            while (!bytes.empty() && owner.input.empty() && !owner.eof && !owner.closed)
            {
                co_await owner.readable.wait();
            }
            owner.check_failure();
            if (!owner.response_head || !owner.eof)
            {
                owner.check_open();
            }
            const auto size = std::min(bytes.size(), owner.input.size());
            std::copy_n(as_bytes(owner.input).data(), size, bytes.data());
            owner.input.erase(0, size);
            owner.credit += size;
            owner.wake();
            co_return size;
        }

        task<void> write_all(std::span<const std::byte> bytes)
        {
            return owner.write({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        }

        task<void> shutdown_write()
        {
            return owner.finish_output({});
        }

        void close() noexcept
        {
            owner.close();
        }

        io_context& context() const noexcept
        {
            return io;
        }
    };

    // The reader and its callback borrow the invoke frame. A completed, empty stream
    // needs neither a concurrent upload task nor chunked framing on an HTTP/1 upstream.
    struct request_input
    {
        stream_exchange& owner;
        bool claimed = false;
        bool read = false;
    };

    struct read_request
    {
        request_input* state;

        task<std::string> operator()() const
        {
            if (state->claimed)
            {
                throw std::logic_error("HTTP stream taken over");
            }
            state->read = true;
            return state->owner.read();
        }
    };

    struct write_response
    {
        request_input* state;

        task<void> operator()(std::string_view bytes) const
        {
            if (state->claimed)
            {
                throw std::logic_error("HTTP stream taken over");
            }
            return state->owner.write(bytes);
        }
    };

    // A fixed-length origin cannot send trailers. End on the final credited
    // DATA frame, keeping the producer parked until its window is no longer borrowed.
    static std::optional<task<void>> finish_borrowed_response(body_writer& writer, std::string_view tail)
    {
        const auto* target = writer.write_.target<write_response>();
        if (!target || target->state->claimed || tail.empty())
        {
            return {};
        }
        auto& flow = target->state->owner;
        if (!flow.borrow_output || flow.suppress || !flow.declared || flow.remaining != tail.size())
        {
            return {};
        }
        return flow.write(tail, true);
    }

    // A complete, small HTTP/1 upstream response can travel with its still-pending
    // HTTP/2 head. The stream owns the bytes even while DATA waits for credit.
    static bool finish_small_response(body_writer& writer, std::string& body)
    {
        const auto* target = writer.write_.target<write_response>();
        // Bound retained storage as well as payload when a peer stalls its window.
        if (!target || target->state->claimed || body.empty() || body.size() > 4096 || body.capacity() > 8192)
        {
            return false;
        }
        auto& flow = target->state->owner;
        if (!flow.borrow_output || !flow.head || flow.suppress || flow.write_finished || !flow.output.empty()
            || flow.declared != body.size() || flow.remaining != flow.declared)
        {
            return false;
        }
        flow.check_open();
        flow.output_storage = std::move(body);
        flow.output = flow.output_storage;
        flow.remaining = 0;
        flow.write_finished = flow.resume = true;
        flow.wake();
        return true;
    }

    static std::size_t preferred_response_input(const body_reader& reader) noexcept
    {
        const auto* input = reader.read_.target<read_request>();
        return input ? input->state->owner.preferred_input : 0;
    }

    static bool empty_request(const body_reader& reader) noexcept
    {
        const auto* input = reader.read_.target<read_request>();
        if (!input || input->state->claimed || input->state->read)
        {
            return false;
        }
        const auto& owner = input->state->owner;
        return owner.eof && !owner.closed && !owner.failure && owner.input.empty() && owner.trailers.empty();
    }

    task<void> invoke(request incoming)
    {
        const bool head_request = incoming.method == "HEAD";
        const bool connect = incoming.method == "CONNECT";
        request_input source{*this};
        auto& claimed = source.claimed;
        auto& body_read = source.read;
        tunnel_stream stream{*this, this_context()};
        auto reader =
            detail::body_access::reader(read_request{&source}, trailers, std::function<void()>{}, buffered_limit);
        auto writer = detail::body_access::writer(
            [&](response metadata, std::optional<std::size_t> size) -> task<void>
            {
                start_output(std::move(metadata), size, head_request);
                co_return;
            },
            write_response{&source},
            [&](std::optional<response> metadata, tunnel_ownership ownership) -> task<tunnel>
            {
                if (ownership != tunnel_ownership::borrowed)
                {
                    throw std::logic_error("a tunnel over an HTTP/2 or HTTP/3 stream cannot own its connection");
                }
                if (!multiplexed || !connect || !metadata || body_read || metadata->status < 200
                    || metadata->status >= 300)
                {
                    throw std::logic_error("HTTP stream cannot be taken over");
                }
                start_output(std::move(*metadata), {}, false, true);
                accept_tunnel();
                claimed = true;
                co_return tunnel::borrow(stream);
            },
            [&](header_map fields)
            {
                if (!multiplexed || claimed)
                {
                    throw std::logic_error("cannot finish this HTTP response explicitly");
                }
                return finish_output(std::move(fields));
            },
            [&](const response& metadata) -> task<void>
            {
                check_open();
                if (started || sent_informational == max_informational || metadata.status < 100
                    || metadata.status >= 200 || metadata.status == 101 || !metadata.body_view().empty()
                    || !metadata.trailers.empty())
                {
                    throw std::invalid_argument("invalid HTTP informational response");
                }
                ++sent_informational;
                informational.push_back(metadata);
                wake();
                co_return;
            }
        );
        writer.datagrams_ = datagrams;
        writer.datagram_protocol_ = incoming.connect_protocol.empty() ? nullptr : &datagram_protocol;
        // An adapter may borrow its live table after moving the request into user code.
        const auto pinned = incoming.route_snapshot;
        co_await handle(std::move(incoming), reader, writer);
        if (!started || (!suppress && declared && remaining.value_or(0)))
        {
            throw std::logic_error("incomplete streamed response");
        }
        finish();
    }

    void finish()
    {
        finished = write_finished = resume = true;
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
        output = {};
        offset = 0;
        writable.set();
    }
};
} // namespace pace::http
