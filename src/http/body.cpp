#include <pace/http/body.hpp>

#include <stdexcept>

namespace pace::http
{
// Coroutines, so that a call the server cannot honour fails from the returned task.
task<void> body_writer::inform(response head) const
{
    if (!inform_)
    {
        throw std::logic_error("this HTTP handler cannot send informational responses");
    }
    co_await inform_(head);
}

task<tunnel> body_writer::accept_tunnel(response head) const
{
    co_return co_await accept_tunnel(std::move(head), tunnel_ownership::borrowed);
}

task<tunnel> body_writer::takeover() const
{
    co_return co_await takeover(tunnel_ownership::borrowed);
}

task<tunnel> body_writer::accept_tunnel(response head, tunnel_ownership ownership) const
{
    if (!takeover_)
    {
        throw std::logic_error("this HTTP handler cannot accept a tunnel");
    }
    co_return co_await takeover_(std::move(head), ownership);
}

task<tunnel> body_writer::takeover(tunnel_ownership ownership) const
{
    if (!takeover_)
    {
        throw std::logic_error("this HTTP handler cannot take over a connection");
    }
    co_return co_await takeover_(std::nullopt, ownership);
}

task<void> body_writer::finish(header_map trailers) const
{
    if (!finish_)
    {
        throw std::logic_error("this HTTP handler cannot finish a response explicitly");
    }
    co_await finish_(std::move(trailers));
}
} // namespace pace::http
