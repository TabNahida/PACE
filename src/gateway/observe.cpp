#include "gateway/observe.hpp"

#include "http/proxy_route.hpp"
#include "http1/forwarded_head.hpp"

namespace pace::http::detail
{
namespace
{
// Finish at handler completion even if a parser retains the request until the next read.
struct exchange
{
    std::shared_ptr<proxy_observation> state;
    unsigned status = 0;
    bool completed = false;

    exchange(const std::shared_ptr<gateway::observer>& sink, std::size_t site, http::request& request)
    {
        if (auto record = sink->start(site, request))
        {
            state = std::make_shared<proxy_observation>();
            state->record = std::move(record);
        }
        request.observation = state;
    }

    exchange(const exchange&) = delete;
    exchange& operator=(const exchange&) = delete;

    ~exchange()
    {
        if (state)
        {
            auto record = std::move(state->record);
            state->outcome.status = status;
            state->outcome.aborted = !completed;
            record->finish(state->outcome);
        }
    }
};

class observed_handler final : public http::detail::handler_base
{
    std::shared_ptr<gateway::observer> sink_;
    std::size_t site_;
    http::handler inner_;
    http::detail::streaming_function stream_, direct_;

    static pace::task<http::response> buffered(std::shared_ptr<const observed_handler> self, http::request req)
    {
        exchange scope(self->sink_, self->site_, req);
        auto reply = co_await http::detail::handler_access::run(self->inner_, req, true);
        scope.status = reply.status;
        scope.completed = true;
        co_return reply;
    }

    pace::task<void> forward(http::request& req, http::response& reply, const http::proxy_request_fields& fields) const
    {
        exchange scope(sink_, site_, req);
        const auto* route = http::detail::select_stream(inner_, req)->target<http::proxy_route>();
        try
        {
            co_await route->forward(req, reply, fields);
        }
        catch (...)
        {
            if (fields.head.relaying)
            {
                scope.status = reply.status;
            }
            throw;
        }
        scope.status = reply.status;
        scope.completed = true;
    }

    pace::task<void> stream(http::request req, http::body_reader& reader, http::body_writer& writer) const
    {
        exchange scope(sink_, site_, req);
        const auto* route = http::detail::select_stream(inner_, req);
        if (!route)
        {
            // Another worker may have filled the GET cache between selection and invocation.
            auto reply = co_await http::detail::handler_access::run(inner_, req, true);
            scope.status = reply.status;
            auto body = std::exchange(reply.body, {});
            co_await writer.start(std::move(reply), body.size());
            co_await writer.write(body);
        }
        else
        {
            auto decorated = http::detail::body_access::with_start(
                writer,
                [&](http::response head, std::optional<std::size_t> length)
                {
                    scope.status = head.status;
                    return writer.start(std::move(head), length);
                }
            );
            http::detail::body_access::observe_tunnel(decorated, [&](unsigned status) { scope.status = status; });
            co_await (*route)(std::move(req), reader, decorated);
        }
        scope.completed = true;
    }

public:
    observed_handler(std::shared_ptr<gateway::observer> sink, std::size_t site, http::handler inner)
        : handler_base(http::detail::handler_access::get(inner)->streams())
        , sink_(std::move(sink))
        , site_(site)
        , inner_(std::move(inner))
    {
        stream_ = [this](http::request req, http::body_reader& reader, http::body_writer& writer)
        { return stream(std::move(req), reader, writer); };
        direct_ = http::proxy_route{
            stream_,
            [this](http::request& req, http::response& result, const http::proxy_request_fields& fields)
            { return forward(req, result, fields); }
        };
    }

    pace::task<http::response> call(http::request& req, bool) const override
    {
        return buffered(std::static_pointer_cast<const observed_handler>(shared_from_this()), std::move(req));
    }

    const http::detail::streaming_function* stream_for(const http::request& req) const override
    {
        const auto* route = http::detail::select_stream(inner_, req);
        return !route ? nullptr : route->target<http::proxy_route>() ? &direct_ : &stream_;
    }

    unsigned authority_status(const http::request& req) const override
    {
        return http::detail::route_authority_status(inner_, req);
    }
};
} // namespace

handler observe_handler(std::shared_ptr<gateway::observer> sink, std::size_t site, handler inner)
{
    return handler_access::make(std::make_shared<observed_handler>(std::move(sink), site, std::move(inner)));
}
} // namespace pace::http::detail
