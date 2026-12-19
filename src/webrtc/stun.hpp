#pragma once
#include <pace/webrtc.hpp>

namespace pace::webrtc::detail
{
// A validated STUN Binding request or response. Views borrow the datagram.
struct binding
{
    std::string_view transaction, username, mapped;
    std::optional<ice_role> role;
};

[[nodiscard]] std::optional<binding> authenticate(std::string_view packet, std::string_view password);
} // namespace pace::webrtc::detail
