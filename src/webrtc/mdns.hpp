#pragma once
#include <string_view>

namespace pace::webrtc::detail
{
bool mdns_name(std::string_view address);
} // namespace pace::webrtc::detail
