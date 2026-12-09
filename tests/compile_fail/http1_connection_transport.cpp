// An HTTP/1 client connection over a transport PACE does not build it for.
// expect: http1::basic_connection: the transport must be tcp::stream, tls::stream, proxy::stream or any_stream
#include <pace/http1.hpp>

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
    pace::http1::basic_connection<transport> connection(std::move(stream));
}
