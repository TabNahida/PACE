#pragma once
#include <pace/webrtc.hpp>

namespace pace::webrtc::detail
{
// Shared by the passive inspector and full handshake. A zero-byte ServerHelloDone
// is complete even though it never has any payload bytes.
struct handshake_message
{
    unsigned type = 0;
    std::vector<std::byte> body;
    std::vector<bool> present;
    std::size_t received = 0;

    void add(unsigned kind, std::size_t length, std::size_t offset, std::span<const std::byte> part);

    [[nodiscard]] bool complete() const noexcept
    {
        return type && received == body.size();
    }
};

// One unauthenticated epoch-zero message. Bound both retained bytes and duplicate work.
class hello_assembler
{
public:
    [[nodiscard]] std::optional<dtls_client_hello> push(std::span<const std::byte> datagram);

private:
    handshake_message hello_;
    std::size_t fragments_ = 0;
};
} // namespace pace::webrtc::detail
