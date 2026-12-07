#include <utility>

#include <boost/asio.hpp>
#include <boost/beast.hpp>

namespace asio = boost::asio;
namespace beast = boost::beast;
using tcp = asio::ip::tcp;

asio::awaitable<void> echo(tcp::socket socket)
{
    socket.set_option(tcp::no_delay(true));
    beast::websocket::stream<tcp::socket> ws(std::move(socket));
    ws.auto_fragment(false);
    co_await ws.async_accept(asio::use_awaitable);
    beast::flat_buffer buffer;
    for (;;)
    {
        co_await ws.async_read(buffer, asio::use_awaitable);
        ws.binary(ws.got_binary());
        co_await ws.async_write(buffer.data(), asio::use_awaitable);
        buffer.consume(buffer.size());
    }
}

asio::awaitable<void> serve(tcp::acceptor& listener)
{
    for (;;)
    {
        auto socket = co_await listener.async_accept(asio::use_awaitable);
        asio::co_spawn(listener.get_executor(), echo(std::move(socket)), asio::detached);
    }
}

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return 1;
    }
    asio::io_context io(1);
    tcp::acceptor listener(io, {asio::ip::address_v4::loopback(), static_cast<unsigned short>(std::stoul(argv[1]))});
    asio::co_spawn(io, serve(listener), asio::detached);
    io.run();
}
