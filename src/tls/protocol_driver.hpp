#pragma once
#include <pace/tls/stream.hpp>

#ifdef PACE_HAS_TLS
namespace pace::tls::detail
{
class driver
{
public:
    // Authenticated plaintext borrowed until the next read, detach or destruction of the stream.
    static task<std::span<const std::byte>> read_view(stream& transport, std::size_t limit);
    static task<void> write_parts(stream& transport, std::string_view head, std::string_view body);
    static std::size_t record_buffer_bytes(const stream& transport);
    static tcp::stream* tcp_transport(stream& stream) noexcept;
    static void set_client_alpn(stream& stream, std::initializer_list<std::string_view> protocols);
};
} // namespace pace::tls::detail
#endif
