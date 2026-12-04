// Fuzz input: what a WebSocket server answers after the status line and the computed Sec-WebSocket-Accept field:
// further header fields (Sec-WebSocket-Protocol, Sec-WebSocket-Extensions, a second Accept), the blank line, then
// unmasked server frames. The fake server derives the Accept value from the client's random key, so the fuzzer
// reaches the client's response checks and its frame parser.

#include <pace/websocket/stream.hpp>
#include "fuzz/loopback.hpp"
#include "websocket/upgrade.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace
{
std::string answer(std::string_view request, std::string_view input)
{
    constexpr std::string_view field = "Sec-WebSocket-Key: ";
    std::string key;
    if (const auto start = request.find(field); start != std::string_view::npos)
    {
        const auto value = request.substr(start + field.size());
        key = value.substr(0, value.find("\r\n"));
    }
    std::string reply = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: ";
    reply += pace::websocket::accept_key(key);
    reply += "\r\n";
    reply += input;
    return reply;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::websocket::limits bounds;
    bounds.max_header_bytes = 4096;
    bounds.max_frame_bytes = 16 * 1024;
    bounds.max_message_bytes = 16 * 1024;
    pace::fuzz::feed_client(
        pace::fuzz::as_string_view(data, size),
        [&](pace::io_context& io, pace::tcp::endpoint server) -> pace::task<void>
        {
            auto socket =
                co_await pace::websocket::connect(io, server, "127.0.0.1", "/chat", {"chat", "superchat"}, bounds);
            const auto selected = socket.selected_protocol();
            if (!selected.empty() && selected != "chat" && selected != "superchat")
            {
                std::abort();
            }
            for (int messages = 0; messages < 8; ++messages)
            {
                if (!co_await socket.receive())
                {
                    break;
                }
            }
        },
        answer
    );
    return 0;
}
