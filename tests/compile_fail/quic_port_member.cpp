// A QUIC datagram port without send_to.
// expect: QUIC packet_io: needs a member task<std::size_t> send_to(std::span<const std::byte>, udp::endpoint)
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;
namespace udp = pace::udp;

struct counted_socket
{
    udp::socket socket;

    counted_socket(pace::io_context& io, udp::endpoint local)
        : socket(io, std::move(local))
    {
    }

    pace::task<udp::datagram> receive_from(std::span<std::byte> buffer)
    {
        return socket.receive_from(buffer);
    }
#ifdef PACE_FIXED
    pace::task<std::size_t> send_to(std::span<const std::byte> data, udp::endpoint peer)
    {
        return socket.send_to(data, std::move(peer));
    }
#endif
    udp::endpoint local_endpoint() const
    {
        return socket.local_endpoint();
    }

    void close()
    {
        socket.close();
    }
};

struct policies : quic::default_policies
{
    using packet_io = counted_socket;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_listener<policies> listener(io, {"127.0.0.1", 0}, config);
}
