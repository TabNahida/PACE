#pragma once
#include <pace/webrtc.hpp>

namespace pace::webrtc::detail
{
// One unauthenticated epoch-zero message. Bound both retained bytes and duplicate work.
class hello_assembler
{
public:
    [[nodiscard]] std::optional<dtls_client_hello> push(std::span<const std::byte> datagram);

private:
    std::vector<std::byte> body_;
    std::vector<bool> present_;
    std::size_t received_ = 0, fragments_ = 0;
};
} // namespace pace::webrtc::detail
