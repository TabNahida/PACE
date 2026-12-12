#include "dns/tcp_pipeline.hpp"

#include <pace/dns/resolver.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/this_context.hpp>
#include "dns/transport.hpp"
#include "runtime/resource_limits.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace pace::dns
{
namespace
{
struct transaction
{
    wire::question question;
    bool strict;
    channel<bool> ready;
    std::optional<wire::message> answer;
    std::exception_ptr failure;
    cancellation_token token;
    bool started = false;
};
} // namespace

struct tcp_pipeline::session : std::enable_shared_from_this<session>
{
    tcp::endpoint peer;
    tcp::stream stream{this_context()};
    std::map<std::uint16_t, std::shared_ptr<transaction>> pending;
    std::deque<std::shared_ptr<transaction>> writes;
    io_context::timer_handle idle;
    std::size_t waiting = 0, abandoned = 0;
    unsigned consecutive_timeouts = 0;
    bool connected = false, writing = false, closed = false;

    explicit session(tcp::endpoint endpoint)
        : peer(std::move(endpoint))
    {
    }

    void close(const std::exception_ptr& error = {})
    {
        if (closed)
        {
            return;
        }
        closed = true;
        idle.cancel();
        stream.close();
        for (auto& [id, request] : pending)
        {
            if (request)
            {
                request->failure = error;
                request->ready.close();
            }
        }
        pending.clear();
        writes.clear();
    }

    static std::uint16_t word(std::span<const std::byte> bytes)
    {
        return static_cast<std::uint16_t>(
            static_cast<unsigned char>(bytes[0]) * 256u + static_cast<unsigned char>(bytes[1])
        );
    }

    void deliver(std::span<const std::byte> packet)
    {
        if (packet.size() < 2)
        {
            wire::malformed();
        }
        const auto it = pending.find(word(packet));
        if (it == pending.end())
        {
            return;
        }
        if (!it->second)
        {
            pending.erase(it);
            --abandoned;
            return;
        }
        auto& request = *it->second;
        auto reply = wire::decode_reply(as_string_view(packet), request.question, request.strict, false);
        if (!reply || (reply->flags & 0x0200))
        {
            request.failure = std::make_exception_ptr(std::system_error(10, error_category()));
        }
        else
        {
            consecutive_timeouts = 0;
            request.answer = std::move(reply);
        }
        (void)request.ready.try_send(true);
        pending.erase(it);
    }

    task<void> read_ahead(std::size_t window)
    {
        // Idle connections need only a small first read. Allocate the full window during a burst.
        std::array<std::byte, 512> single{};
        std::unique_ptr<std::byte[]> batch;
        unsigned frames = 0;
        while (!closed)
        {
            std::span<std::byte> input = single;
            if (pending.size() > abandoned + 1)
            {
                if (!batch)
                {
                    batch = std::make_unique_for_overwrite<std::byte[]>(window);
                }
                input = {batch.get(), window};
            }
            else
            {
                batch.reset();
            }
            const auto count = co_await stream.read_some(input);
            if (!count)
            {
                throw std::system_error(std::make_error_code(std::errc::connection_reset), "EOF before DNS reply");
            }
            auto bytes = input.first(count);
            while (!bytes.empty() && !closed)
            {
                if (bytes.size() == 1)
                {
                    input[0] = bytes.front();
                    co_await stream.read_exact(input.subspan(1, 1));
                    bytes = input.first(2);
                }
                const auto size = word(bytes);
                bytes = bytes.subspan(2);
                // Complete only the last partial frame. Never wait for a following response.
                if (size > bytes.size())
                {
                    std::unique_ptr<std::byte[]> large;
                    auto target = input;
                    if (size > input.size())
                    {
                        large = std::make_unique_for_overwrite<std::byte[]>(size);
                        target = {large.get(), size};
                    }
                    std::memmove(target.data(), bytes.data(), bytes.size());
                    co_await stream.read_exact(target.subspan(bytes.size(), size - bytes.size()));
                    deliver(target.first(size));
                    bytes = {};
                }
                else
                {
                    deliver(bytes.first(size));
                    bytes = bytes.subspan(size);
                }
                if (++frames == 64)
                {
                    frames = 0;
                    co_await this_context().yield();
                }
            }
        }
    }

    static task<void> read(std::shared_ptr<session> self)
    {
        try
        {
            if (const auto window = pace::detail::limits_for(this_context().profile()).dns_read_ahead_bytes)
            {
                co_await self->read_ahead(window);
                co_return;
            }
            while (!self->closed)
            {
                auto prefix = co_await self->stream.read_exact(2);
                auto packet = co_await self->stream.read_exact(word(prefix));
                self->deliver(packet);
            }
        }
        catch (...)
        {
            self->close(std::current_exception());
        }
    }

    static task<void> write(std::shared_ptr<session> self)
    {
        try
        {
            if (!self->connected && !self->closed)
            {
                co_await self->stream.connect(self->peer);
                self->connected = true;
                this_context().spawn(read(self));
            }
            const auto batch = pace::detail::limits_for(this_context().profile()).dns_write_batch;
            constexpr std::size_t batch_bytes = std::size_t{16} * 1024;
            while (!self->writes.empty())
            {
                // Only combine requests already queued. Never wait to fill a batch.
                std::string frames;
                std::size_t count = 0;
                do
                {
                    const auto& request = self->writes.front();
                    if (!request->token.cancelled())
                    {
                        const auto& packet = request->question.packet;
                        // A single raw query may need the full 65535-byte DNS payload.
                        if (count && frames.size() + 2 + packet.size() > batch_bytes)
                        {
                            break;
                        }
                        wire::append16(frames, static_cast<std::uint16_t>(packet.size()));
                        frames += packet;
                        // Reserve every ID before write_all can suspend with a partial write.
                        request->started = true;
                        ++count;
                    }
                    self->writes.pop_front();
                } while (count < batch && !self->writes.empty());
                if (count)
                {
                    co_await self->stream.write_all(as_bytes(frames));
                }
            }
        }
        catch (...)
        {
            self->close(std::current_exception());
        }
        self->writing = false;
    }

    task<wire::message> query(const wire::question& original, bool strict, std::chrono::milliseconds timeout)
    {
        auto& io = this_context();
        auto token = co_await this_task::cancellation();
        auto request = std::make_shared<transaction>(transaction{original, strict, {io, 1}, {}, {}, std::move(token)});
        auto& q = request->question;
        // Sent IDs stay reserved until the reply arrives, even if the caller leaves.
        while (pending.contains(q.id))
        {
            ++q.id;
        }
        q.packet[0] = static_cast<char>(q.id >> 8);
        q.packet[1] = static_cast<char>(q.id);
        idle.cancel();
        pending.emplace(q.id, request);
        ++waiting;
        try
        {
            writes.push_back(request);
            if (!writing)
            {
                writing = true;
                io.spawn(write(shared_from_this()));
            }
            (void)co_await request->ready.receive();
            if (request->failure)
            {
                std::rethrow_exception(request->failure);
            }
            if (!request->answer)
            {
                throw std::logic_error("DNS pipeline completed without a response");
            }
        }
        catch (...)
        {
            if (auto it = pending.find(q.id); it != pending.end() && it->second == request)
            {
                if (request->started)
                {
                    it->second.reset();
                    ++abandoned;
                    if (request->token.error() == std::errc::timed_out)
                    {
                        ++consecutive_timeouts;
                    }
                    // Also bound IDs left behind by explicit cancellation, even if other queries still succeed.
                    if (consecutive_timeouts >= 2 || abandoned >= 64)
                    {
                        close(std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::timed_out))));
                    }
                }
                else
                {
                    std::erase(writes, request);
                    pending.erase(it);
                }
            }
            if (--waiting == 0)
            {
                close();
            }
            throw;
        }
        if (--waiting == 0 && !closed)
        {
            idle = io.call_at(
                std::chrono::steady_clock::now() + timeout,
                [weak = weak_from_this()]
                {
                    if (auto self = weak.lock())
                    {
                        self->close();
                    }
                }
            );
        }
        co_return std::move(request->answer.value());
    }
};

tcp_pipeline::~tcp_pipeline()
{
    for (const auto& [key, session] : sessions_)
    {
        session->close();
    }
}

task<wire::message> tcp_pipeline::exchange(
    const tcp::endpoint& server,
    const wire::question& question,
    bool strict,
    std::chrono::milliseconds idle_timeout
)
{
    auto& slot = sessions_[endpoint_key(server)];
    for (unsigned attempt = 0;; ++attempt)
    {
        if (!slot || slot->closed)
        {
            slot = std::make_shared<session>(server);
        }
        auto current = slot;
        if (current->pending.size() == 65536)
        {
            throw std::system_error(std::make_error_code(std::errc::no_buffer_space));
        }
        bool reused = current->connected && current->waiting == 0;
        try
        {
            co_return co_await current->query(question, strict, idle_timeout);
        }
        catch (const std::system_error& e)
        {
            if (attempt != 0 || !reused || e.code() == std::errc::operation_canceled || e.code() == std::errc::timed_out
                || e.code().category() == error_category())
            {
                throw;
            }
            // A server may close an idle stream between its selection and the first write.
            if (slot == current)
            {
                slot = std::make_shared<session>(server);
            }
        }
    }
}
} // namespace pace::dns
