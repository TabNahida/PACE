// Fuzz input: everything a client sends to a WebSocket server, starting with the HTTP/1.1 opening handshake
// (Upgrade and Connection tokens, Sec-WebSocket-Key and -Version, Sec-WebSocket-Protocol offers, Origin), then
// frames. websocket_server fixes the handshake to spend its time on frames; this target fuzzes the handshake.

#include <pace/websocket/stream.hpp>
#include "fuzz/loopback.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::websocket::limits bounds;
    bounds.max_header_bytes = 4096;
    bounds.max_frame_bytes = 16 * 1024;
    bounds.max_message_bytes = 16 * 1024;
    pace::fuzz::feed_server(
        pace::fuzz::as_string_view(data, size),
        [&](pace::tcp::stream stream) -> pace::task<void>
        {
            pace::websocket::stream socket(std::move(stream), pace::websocket::role::server, bounds);
            const auto request = co_await socket.accept(
                {"chat", "superchat"},
                [](const pace::websocket::upgrade_request& offer) { return offer.origin != "http://denied.example"; }
            );
            // An accepted handshake names the target and the Host it was made to.
            if (request.target.empty() || request.host.empty())
            {
                std::abort();
            }
            for (int messages = 0; messages < 4; ++messages)
            {
                auto message = co_await socket.receive();
                if (!message)
                {
                    break;
                }
                co_await socket.send(std::move(*message));
            }
        }
    );
    return 0;
}
