// Deliberately compiled through headers to check cross-TU ABI compatibility.
#include <pace/http/types.hpp>
#include <pace/net.hpp>
#include <pace/webrtc.hpp>

pace::task<int> module_header_task(pace::io_context& io)
{
    co_await io.yield();
    co_return 42;
}

pace::http::response module_header_response(pace::http::request request)
{
    return pace::http::text(std::move(request.target));
}

#ifdef PACE_HAS_WEBRTC
pace::webrtc::data_channel_options module_header_delivery()
{
    return {.ordered = false, .max_retransmits = 0};
}
#endif
