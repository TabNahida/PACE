// The HTTP/1 server's forward-proxy building blocks.
#include <pace/http.hpp>
#include <pace/http1.hpp>
#include <pace/runtime.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace pace;
using test::require;
namespace h = pace::http;
namespace h1 = pace::http1;

std::string_view form_name(h::target_form form)
{
    switch (form)
    {
    case h::target_form::origin:
        return "origin";
    case h::target_form::absolute:
        return "absolute";
    case h::target_form::authority:
        return "authority";
    case h::target_form::asterisk:
        return "asterisk";
    }
    return "?";
}

// What a handler saw of a request's target.
std::string describe(const h::request& incoming)
{
    return std::string(form_name(incoming.form)) + " " + incoming.target_scheme + " " + incoming.target_authority + " "
           + incoming.target + " " + std::string(incoming.header("Host"));
}

template <class Stream>
task<std::string> read_to_end(Stream& socket)
{
    std::string text;
    std::array<std::byte, 1024> buffer{};
    for (;;)
    {
        const auto count = co_await socket.read_some(buffer);
        if (!count)
        {
            co_return text;
        }
        text += as_string_view(std::span(buffer).first(count));
    }
}

// Sends one request on a new connection and returns the body of the answer, which closes it.
task<std::string> probe_target(const tcp::listener& listener, std::string wire)
{
    auto client = co_await tcp::connect(listener.local_endpoint());
    co_await write(client, std::move(wire));
    const auto reply = co_await read_to_end(client);
    const auto end = reply.find("\r\n\r\n");
    require(reply.starts_with("HTTP/1.1 200") && end != std::string::npos, "request-target probe failed: " + reply);
    co_return reply.substr(end + 4);
}

TEST_CASE("HTTP/1 server reports the form of the request-target")
{
    run(
        [](io_context& io) -> task<void>
        {
            tcp::listener listener(io, {"127.0.0.1", 0});
            std::vector<h::target_form> admitted;
            h1::server_options options;
            options.admit = [&](const h1::request_head& head)
            {
                admitted.push_back(head.form);
                return h1::admission::accept();
            };
            // One streaming handler for every method, CONNECT included, answers with what it saw.
            h::handler probe = [](h::request incoming, h::body_reader&, h::body_writer& writer) -> task<void>
            {
                const auto body = describe(incoming);
                co_await writer.start({.status = 200, .close = true}, body.size());
                co_await writer.write(body);
            };
            co_await with_task_group(
                [&](task_group& group) -> task<void>
                {
                    (void)group.spawn(h1::serve(listener, probe, options));
                    const std::string close = "Connection: close\r\n\r\n";
                    // A forward-proxy request: the absolute form wins over a Host field.
                    require(
                        co_await probe_target(
                            listener,
                            "GET http://example.com:8080/p?q HTTP/1.1\r\nHost: other.example\r\n" + close
                        ) == "absolute http example.com:8080 /p?q example.com:8080",
                        "absolute-form target"
                    );
                    // The same resource in origin form is told apart.
                    require(
                        co_await probe_target(listener, "GET /p?q HTTP/1.1\r\nHost: example.com:8080\r\n" + close)
                            == "origin   /p?q example.com:8080",
                        "origin-form target"
                    );
                    require(
                        co_await probe_target(listener, "GET HTTPS://Example.COM/ HTTP/1.1\r\nHost: x\r\n" + close)
                            == "absolute https Example.COM / Example.COM",
                        "absolute-form https target keeps the authority as received"
                    );
                    require(
                        co_await probe_target(listener, "OPTIONS * HTTP/1.1\r\nHost: example.com\r\n" + close)
                            == "asterisk   * example.com",
                        "asterisk-form target"
                    );
                    require(
                        co_await probe_target(listener, "CONNECT [2001:db8::1]:443 HTTP/1.1\r\nHost: x\r\n" + close)
                            == "authority   [2001:db8::1]:443 x",
                        "authority-form target"
                    );
                    group.cancel();
                }
            );
            require(
                admitted
                    == std::vector{
                        h::target_form::absolute,
                        h::target_form::origin,
                        h::target_form::absolute,
                        h::target_form::asterisk,
                        h::target_form::authority
                    },
                "admission saw the target forms"
            );
        }
    );
}

} // namespace

