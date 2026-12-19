#include <pace/runtime/task_group.hpp>
#include "runtime/reactor_signal.hpp"
#include "webrtc/sctp.hpp"

#include <utility>

namespace pace::webrtc
{
namespace detail
{
struct association_state
{
    dtls_session& transport;
    sctp_engine engine;
    pace::detail::reactor_signal wake{this_context()}, changed{this_context()};
    bool started = false;

    association_state(dtls_session& transport, const data_description& local, const data_description& peer)
        : transport(transport)
        , engine(transport.active(), local, peer)
    {
    }

    void check() const
    {
        if (engine.stopped)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_aborted), "SCTP stopped");
        }
    }

    task<void> read()
    {
        while (!engine.stopped)
        {
            auto packet = co_await transport.receive();
            if (!packet)
            {
                engine.stopped = true;
            }
            else
            {
                engine.ingest(*packet, clock::now());
            }
            wake.notify();
            changed.notify();
        }
    }

    task<void> write()
    {
        while (!engine.stopped)
        {
            const auto next = engine.advance(clock::now());
            if (!engine.output.empty())
            {
                while (!engine.stopped && !engine.output.empty())
                {
                    engine.expire(clock::now());
                    if (engine.output.empty())
                    {
                        break;
                    }
                    auto packet = std::move(engine.output.front());
                    engine.output.pop_front();
                    co_await transport.send(packet);
                }
                // Reads and application sends can run while a write is pending.
                // Recompute the window and timer before parking.
                changed.notify();
                continue;
            }
            changed.notify();
            co_await wake.wait(next);
        }
    }

    task<void> send(channel_state& channel, bytes data, bool is_text)
    {
        while (!engine.send(channel, data, is_text, clock::now()))
        {
            co_await changed.wait();
        }
        wake.notify();
    }
};
} // namespace detail

sctp_association::sctp_association(dtls_session& transport, const data_description& local, const data_description& peer)
    : state_(std::make_shared<detail::association_state>(transport, local, peer))
{
}

sctp_association::~sctp_association()
{
    stop();
}

task<void> sctp_association::run()
{
    auto& state = *state_;
    if (std::exchange(state.started, true))
    {
        throw std::logic_error("SCTP already running");
    }
    try
    {
        co_await with_task_group(
            [&](task_group& group) -> task<void>
            {
                auto reader = group.spawn(state.read());
                co_await state.write();
                group.cancel();
            }
        );
    }
    catch (...)
    {
        stop();
        throw;
    }
    stop();
}

void sctp_association::stop() noexcept
{
    state_->engine.stop();
    state_->wake.notify();
    state_->changed.notify();
}

std::size_t sctp_association::max_send_size() const noexcept
{
    return state_->engine.send_limit;
}

sctp_stats sctp_association::stats() const noexcept
{
    return state_->engine.stats;
}

task<data_channel> sctp_association::open(std::string label, std::string protocol)
{
    return open(std::move(label), std::move(protocol), {});
}

task<data_channel> sctp_association::open(std::string label, std::string protocol, data_channel_options options)
{
    auto& state = *state_;
    while (!state.engine.established)
    {
        state.check();
        co_await state.changed.wait();
    }
    state.check();
    auto channel = state.engine.open(std::move(label), std::move(protocol), options);
    state.wake.notify();
    try
    {
        while (!channel->opened && !channel->closing)
        {
            state.check();
            co_await state.changed.wait();
        }
        state.check();
        if (channel->closing)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_refused), "DCEP rejected");
        }
    }
    catch (...)
    {
        channel->closing = true;
        state.wake.notify();
        throw;
    }
    co_return data_channel(state_, std::move(channel));
}

task<std::optional<data_channel>> sctp_association::accept()
{
    auto& state = *state_;
    while (state.engine.incoming.empty())
    {
        if (state.engine.stopped)
        {
            co_return std::nullopt;
        }
        co_await state.changed.wait();
    }
    auto stream = state.engine.accept();
    state.wake.notify();
    co_return data_channel(state_, std::move(stream));
}

data_channel::data_channel(std::shared_ptr<detail::association_state> owner, detail::stream stream)
    : owner_(std::move(owner))
    , stream_(std::move(stream))
{
}

std::uint16_t data_channel::id() const noexcept
{
    return stream_->id;
}

std::string_view data_channel::label() const noexcept
{
    return stream_->label;
}

std::string_view data_channel::protocol() const noexcept
{
    return stream_->protocol;
}

data_channel_options data_channel::options() const noexcept
{
    return stream_->options;
}

task<void> data_channel::send_text(std::string_view value)
{
    co_await owner_->send(*stream_, crypto::detail::text(value), true);
}

task<void> data_channel::send_binary(std::span<const std::byte> data)
{
    co_await owner_->send(*stream_, data, false);
}

task<std::optional<channel_message>> data_channel::receive()
{
    for (;;)
    {
        if (auto message = owner_->engine.receive(*stream_))
        {
            owner_->wake.notify();
            co_return message;
        }
        if (owner_->engine.stopped || stream_->incoming_reset)
        {
            co_return std::nullopt;
        }
        co_await owner_->changed.wait();
    }
}

task<void> data_channel::close()
{
    if (!stream_->closing)
    {
        owner_->check();
        owner_->engine.reset(*stream_);
        owner_->wake.notify();
    }
    while (!stream_->retired)
    {
        owner_->check();
        co_await owner_->changed.wait();
    }
}
} // namespace pace::webrtc
