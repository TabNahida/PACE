#include <pace/http/router.hpp>
#include "http/header_edits.hpp"
#include "http/proxy_route.hpp"
#include "http/stream_exchange.hpp"
#include "http1/forwarded_head.hpp"

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pace::http
{
namespace detail
{
// A registration shares its callable state across all routes and snapshots.
// Extending a chain never mutates a previously published handler.
struct middleware_chain
{
    std::vector<std::shared_ptr<const middleware>> steps;
    bool before = false;
    bool head = false;

    void append(std::shared_ptr<const middleware> step)
    {
        before = before || step->before;
        head = head || step->head;
        steps.push_back(std::move(step));
    }
};
} // namespace detail

namespace
{
using detail::handler_access;
using detail::middleware_chain;
using detail::streaming_function;

task<void> send_reply(response reply, body_writer& writer, bool http10)
{
    reply.chunked = false;
    if (const auto* buffered = stream_exchange::buffered_sender(writer); buffered && reply.trailers.empty())
    {
        co_await buffered->send(std::move(reply));
        co_return;
    }
    auto body = reply.take_body();
    auto trailers = std::exchange(reply.trailers, {});
    const auto length = trailers.empty() || http10 ? std::optional{body.size()} : std::nullopt;
    co_await writer.start(std::move(reply), length);
    if (!body.empty())
    {
        co_await writer.write(body);
    }
    if (!trailers.empty() && !http10)
    {
        co_await writer.finish(std::move(trailers));
    }
}

class middleware_handler final : public detail::handler_base
{
    handler inner_;
    std::shared_ptr<const middleware_chain> chain_;
    std::function<void(unsigned, header_map&)> edit_;
    streaming_function stream_;
    streaming_function direct_;

    void unwind(unsigned status, header_map& fields, std::size_t entered) const
    {
        while (entered)
        {
            const auto& step = *chain_->steps[--entered];
            if (step.head)
            {
                step.head(status, fields);
            }
        }
    }

    void edit(response& head) const
    {
        if (edit_)
        {
            detail::edit_response_fields(head, edit_);
        }
    }

    static response invoke_sync(const detail::handler_base& base, request& req)
    {
        const auto& self = static_cast<const middleware_handler&>(base);
        const auto& inner = *handler_access::get(self.inner_);
        auto reply = inner.call_sync(inner, req);
        self.edit(reply);
        return reply;
    }

    task<std::optional<response>> before(request& req) const
    {
        // Keep the selected path, captures and transport mode in agreement.
        const auto method = req.method;
        const auto target = req.target;
        const auto protocol = req.connect_protocol;
        std::size_t entered = 0;
        for (const auto& step : chain_->steps)
        {
            ++entered;
            if (!step->before)
            {
                continue;
            }
            auto reply = co_await step->before(req);
            if (method != req.method || target != req.target || protocol != req.connect_protocol)
            {
                throw std::invalid_argument("HTTP middleware changed the selected route");
            }
            if (reply)
            {
                if (edit_)
                {
                    detail::edit_response_fields(
                        *reply,
                        [&](unsigned status, header_map& fields) { unwind(status, fields, entered); }
                    );
                }
                co_return reply;
            }
        }
        co_return std::nullopt;
    }

    template <class Request>
    task<response> buffered(Request req, [[maybe_unused]] std::shared_ptr<const void> owner) const
    {
        if (chain_->before)
        {
            if (auto reply = co_await before(req))
            {
                co_return std::move(*reply);
            }
        }
        // The wrapper already holds the application and its request. Do not
        // schedule a second task for a synchronous buffered response.
        const auto* inner = handler_access::get(inner_);
        if (!req.route_snapshot && inner->call_sync)
        {
            const auto token = co_await this_task::cancellation();
            token.throw_if_cancelled();
            auto reply = inner->call_sync(*inner, req);
            token.throw_if_cancelled();
            edit(reply);
            co_return reply;
        }
        auto reply = co_await handler_access::run(inner_, req, true);
        edit(reply);
        co_return reply;
    }

    // A native HTTP/1 proxy can commit in the parser and relay the body directly.
    // Its local replies and early rejections still travel through the normal writer.
    task<void> forward(request& req, response& reply, const proxy_request_fields& fields) const
    {
        const auto pin = req.route_snapshot;
        const auto* route = detail::select_stream(inner_, req);
        const auto* proxy = route ? route->target<proxy_route>() : nullptr;
        if (!proxy)
        {
            throw std::logic_error("HTTP proxy route changed during middleware dispatch");
        }
        if (chain_->before)
        {
            if (auto rejected = co_await before(req))
            {
                reply = std::move(*rejected);
                co_return;
            }
        }
        if (!edit_)
        {
            co_await proxy->forward(req, reply, fields);
            co_return;
        }
        http1::forwarded_head::scoped_edit scope(fields.head, edit_);
        co_await proxy->forward(req, reply, fields);
        if (!scope.called && !fields.head.accepted)
        {
            edit(reply);
        }
    }

    struct response_start
    {
        const middleware_handler& owner;
        const body_writer& writer;
        const buffered_response_start* buffered;

        task<void> operator()(response&& reply, std::optional<std::size_t> length, bool complete) const
        {
            owner.edit(reply);
            if (buffered && complete)
            {
                return buffered->send(std::move(reply));
            }
            return writer.start(std::move(reply), length);
        }
    };

    task<void> stream(request incoming, body_reader& reader, body_writer& writer) const
    {
        // Moving the request into the inner handler can release the dynamic
        // snapshot before the final head, so keep its selected wrapper alive.
        const auto pin = incoming.route_snapshot;
        const auto* route = detail::select_stream(inner_, incoming);
        const bool http10 = incoming.version == "HTTP/1.0";
        if (chain_->before)
        {
            if (auto reply = co_await before(incoming))
            {
                reader.abandon();
                co_await send_reply(std::move(*reply), writer, http10);
                co_return;
            }
        }
        if (!route)
        {
            // A GET may have become a buffered cache hit since the initial probe.
            auto reply = co_await handler_access::run(inner_, incoming, true);
            edit(reply);
            co_await send_reply(std::move(reply), writer, http10);
            co_return;
        }
        if (!edit_)
        {
            co_await (*route)(std::move(incoming), reader, writer);
            co_return;
        }
        response_start start{*this, writer, stream_exchange::buffered_sender(writer)};
        std::function<task<void>(response, std::optional<std::size_t>)> begin;
        if (start.buffered)
        {
            begin = buffered_response_start(start);
        }
        else
        {
            begin = [&start](response head, std::optional<std::size_t> length)
            { return start(std::move(head), length, false); };
        }
        auto decorated = detail::body_access::with_start(writer, std::move(begin));
        detail::body_access::edit_tunnel(decorated, [this](response& head) { edit(head); });
        co_await (*route)(std::move(incoming), reader, decorated);
    }

public:
    middleware_handler(handler inner, std::shared_ptr<const middleware_chain> chain)
        : handler_base(handler_access::get(inner)->streams())
        , inner_(std::move(inner))
        , chain_(std::move(chain))
    {
        if (chain_->head)
        {
            edit_ = [this](unsigned status, header_map& fields) { unwind(status, fields, chain_->steps.size()); };
        }
        // A head-only decorator cannot suspend. Preserve the inline dispatch
        // path for an ordinary synchronous handler on all three protocols.
        if (!chain_->before && handler_access::get(inner_)->call_sync)
        {
            call_sync = &middleware_handler::invoke_sync;
        }
        if (streams())
        {
            stream_ = [this](request req, body_reader& reader, body_writer& writer)
            { return stream(std::move(req), reader, writer); };
            direct_ = proxy_route{
                stream_,
                [this](request& req, response& result, const proxy_request_fields& fields)
                { return forward(req, result, fields); }
            };
        }
    }

    const handler& inner() const noexcept
    {
        return inner_;
    }

    task<response> call(request& incoming, bool borrowed) const override
    {
        if (borrowed)
        {
            return buffered<request&>(incoming, incoming.route_snapshot);
        }
        return buffered<request>(std::move(incoming), shared_from_this());
    }

    const streaming_function* stream_for(const request& incoming) const override
    {
        const auto* route = detail::select_stream(inner_, incoming);
        return !route ? nullptr : route->target<proxy_route>() ? &direct_ : &stream_;
    }

    unsigned authority_status(const request& incoming) const override
    {
        return detail::route_authority_status(inner_, incoming);
    }
};

handler decorated(handler inner, std::shared_ptr<const middleware_chain> chain)
{
    return handler_access::make(std::make_shared<middleware_handler>(std::move(inner), std::move(chain)));
}
} // namespace

handler wrap(handler inner, middleware steps)
{
    if (!inner || (!steps.before && !steps.head))
    {
        return inner;
    }
    auto chain = std::make_shared<middleware_chain>();
    chain->append(std::make_shared<const middleware>(std::move(steps)));
    return decorated(std::move(inner), std::move(chain));
}

handler router::decorate(handler handle, bool replace) const
{
    if (!middleware_ || !handle)
    {
        return handle;
    }
    if (replace)
    {
        // Every registered entry in a decorated table has exactly one router-owned
        // wrapper, outside any explicit wrap() supplied by the caller.
        const auto* current = static_cast<const middleware_handler*>(handler_access::get(handle));
        return decorated(current->inner(), middleware_);
    }
    return decorated(std::move(handle), middleware_);
}

void router::inherit_middleware(const detail::middleware_chain& parent, std::size_t previous)
{
    auto chain = std::make_shared<detail::middleware_chain>(parent);
    if (middleware_)
    {
        // A host owns its local suffix. Updating its parent's chain replaces
        // the inherited prefix without duplicating any callbacks.
        for (std::size_t i = previous; i < middleware_->steps.size(); ++i)
        {
            chain->append(middleware_->steps[i]);
        }
    }
    set_middleware(std::move(chain));
}

void router::set_middleware(std::shared_ptr<const detail::middleware_chain> chain)
{
    const auto previous = middleware_ ? middleware_->steps.size() : 0;
    middleware_ = std::move(chain);
    if (routes_)
    {
        routes_ = std::make_shared<route_table>(*routes_);
        for (auto& [path, methods] : *routes_)
        {
            for (auto& entry : methods)
            {
                entry.handle = decorate(std::move(entry.handle), previous != 0);
            }
        }
    }
    if (mounts_)
    {
        mounts_ = std::make_shared<std::vector<mount_entry>>(*mounts_);
        for (auto& entry : *mounts_)
        {
            entry.handle = decorate(std::move(entry.handle), previous != 0);
        }
    }
    if (patterns_)
    {
        decorate_patterns(previous != 0);
    }
    if (hosts_)
    {
        hosts_ = std::make_shared<std::vector<virtual_host>>(*hosts_);
        for (auto& host : *hosts_)
        {
            auto routes = std::make_shared<router>(*host.routes);
            routes->inherit_middleware(*middleware_, previous);
            host.routes = std::move(routes);
        }
    }
}

router& router::use(middleware steps)
{
    if (!steps.before && !steps.head)
    {
        return *this;
    }
    if (dynamic_)
    {
        update([&](router& routes) { routes.use(std::move(steps)); });
        return *this;
    }
    auto chain = middleware_ ? std::make_shared<detail::middleware_chain>(*middleware_)
                             : std::make_shared<detail::middleware_chain>();
    chain->append(std::make_shared<const middleware>(std::move(steps)));
    auto next = *this;
    next.set_middleware(std::move(chain));
    *this = std::move(next);
    return *this;
}
} // namespace pace::http
