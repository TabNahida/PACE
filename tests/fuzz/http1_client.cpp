// Fuzz input: the bytes an HTTP/1.1 server answers to one GET (status line, informational
// responses, headers, chunked / length / EOF-delimited bodies, trailers).

#include <pace/http1/protocol.hpp>
#include "fuzz/loopback.hpp"
#include "http1/client_access.hpp"
#include "http1/forwarded_head.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http1::limits bounds;
    bounds.max_body_bytes = 64 * 1024;
    pace::fuzz::feed_client(
        pace::fuzz::as_string_view(data, size),
        [&](pace::io_context& io, pace::tcp::endpoint server) -> pace::task<void>
        {
            const auto url = "http://127.0.0.1:" + std::to_string(server.port) + "/fuzz";
            (void)co_await pace::http1::async_get(io, url, bounds);
        }
    );
    pace::fuzz::feed_client(
        pace::fuzz::as_string_view(data, size),
        [&](pace::io_context& io, pace::tcp::endpoint server) -> pace::task<void>
        {
            auto transport = co_await pace::tcp::connect(server, {.context = &io});
            pace::http1::connection connection(std::move(transport), bounds);
            pace::http::request outgoing{.method = "GET", .target = "/fuzz"};
            outgoing.headers.push_back({"Host", "localhost"});
            std::string wire;
            pace::http1::forwarded_head head(wire);
            const pace::http::response_head_handler inform;
            pace::http::response result;
            co_await pace::http1::client_access::send(connection, outgoing, result, inform, &head);
            head.accepted = true;
            (void)head.finish("HTTP/1.1 200 OK\r\n\r\n");
        }
    );
    return 0;
}
