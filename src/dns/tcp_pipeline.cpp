#include "dns/tcp_pipeline.hpp"

#include <pace/dns/resolver.hpp>
#include <pace/runtime/channel.hpp>
#include <pace/runtime/this_context.hpp>
#include "dns/transport.hpp"
#include "runtime/resource_limits.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <optional>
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

    static task<void> read(std::shared_ptr<session> self)
    {
        try
        {
            while (!self->closed)
            {
                auto prefix = co_await self->stream.read_exact(2);
                auto size = static_cast<unsigned char>(prefix[0]) * 256u + static_cast<unsigned char>(prefix[1]);
                auto packet = co_await self->stream.read_exact(size);
                if (packet.size() < 2)
                {
                    wire::malformed();
                }
                const auto id = static_cast<std::uint16_t>(
                    static_cast<unsigned char>(packet[0]) * 256u + static_cast<unsigned char>(packet[1])
                );
                const auto it = self->pending.find(id);
                if (it == self->pending.end())
                {
                    continue;
                }
                if (!it->second)
                {
                    self->pending.erase(it);
                    --self->abandoned;
                    continue;
                }
                auto& request = *it->second;
                auto reply = wire::decode_reply(as_string_view(packet), request.question, request.strict, false);
                if (!reply || (reply->flags & 0x0200))
                {
                    request.failure = std::make_exception_ptr(std::system_error(10, error_category()));
                }
                else
                {
                    self->consecutive_timeouts = 0;
                    request.answer = std::move(reply);
                }
                (void)request.ready.try_send(true);
                self->pending.erase(it);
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
