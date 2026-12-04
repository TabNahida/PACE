// A WebSocket over a transport PACE does not build it for.
// expect: websocket::basic_stream: the transport must be tcp::stream, tls::stream, proxy::stream
#include <pace/websocket.hpp>

struct pipe_end
{
};

#ifdef PACE_FIXED
using transport = pace::tcp::stream;
#else
using transport = pipe_end;
#endif

void use(transport stream)
{
    pace::websocket::basic_stream<transport> socket(std::move(stream), pace::websocket::role::client);
}
