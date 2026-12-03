#include <pace/http3.hpp>

#include <iostream>

namespace
{
pace::task<pace::http::response> respond(pace::http::request request)
{
    const auto& path = request.target;
    if (path == "/64.bin" || path == "/4096.bin")
    {
        co_return pace::http::response{
            .body = std::string(path == "/64.bin" ? 64 : 4096, 'x'),
            .content_type = "application/octet-stream"
        };
    }
    co_return pace::http::response{.status = 404, .body = {}};
}
}

int main(int argc, char** argv)
{
    if (argc != 6 || std::string_view(argv[1]) != "h3" || std::string_view(argv[3]) != "1")
    {
        return 2;
    }
    try
    {
        pace::io_context io;
        pace::quic::context config(pace::quic::role::server);
        config.use_certificate_chain(argv[4], argv[5]);
        config.set_alpn_protocols({"h3"});
        const auto port = static_cast<std::uint16_t>(std::stoul(argv[2]));
        auto listener = pace::quic::listen(io, {"127.0.0.1", port}, config);
        pace::http3::limits limits;
        limits.max_requests_per_connection = 10'000'000;
        io.spawn(pace::http3::serve(listener, respond, limits));
        io.run();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
