#pragma once
#include <pace/tls/stream.hpp>

#ifdef PACE_HAS_TLS
namespace pace::tls::detail
{
class driver
{
public:
    static const tcp::stream* tcp_transport(const stream& stream) noexcept;
    static void set_client_alpn(stream& stream, std::initializer_list<std::string_view> protocols);
};
} // namespace pace::tls::detail
#endif
