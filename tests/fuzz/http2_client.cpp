// Fuzz input: the bytes an HTTP/2 server sends on a cleartext prior-knowledge connection after the client's preface:
// SETTINGS and their acknowledgement, HEADERS and CONTINUATION with HPACK, DATA, trailers, PUSH_PROMISE,
// RST_STREAM, GOAWAY, PING and WINDOW_UPDATE frames, answering one GET.

#include <pace/http2/protocol.hpp>
#include "fuzz/loopback.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http2::limits bounds;
    bounds.max_body_bytes = 64 * 1024;
    pace::fuzz::feed_client(
        pace::fuzz::as_string_view(data, size),
        [&](pace::io_context& io, pace::tcp::endpoint server) -> pace::task<void>
        {
            auto transport = co_await pace::tcp::connect(server, {.context = &io});
            const auto response = co_await pace::http2::async_get(std::move(transport), "127.0.0.1", "/fuzz", bounds);
            if (response.status < 200 || response.status > 999 || response.body.size() > bounds.max_body_bytes)
            {
                std::abort();
            }
        }
    );
    return 0;
}
