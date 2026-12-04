// Uses only the resolve() API shared with the pre-P5 c-ares implementation.
// Configure --dns=y --protocol_benchmarks=y in release mode, then run
// xmake run pace_dns_lookup 10000 0 and xmake run pace_dns_lookup 10000 60.
// Each trial times serial IPv4 lookups after one warm-up on a persistent resolver.
// For the baseline, compile this source and 3b62ae9's src/dns/resolver.cpp with
// that revision's resolver.hpp first on the include path, linking c-ares 1.34.8
// and the same pace_net and pace_runtime libraries as the native executable.
#include <pace/dns/resolver.hpp>
#include <pace/net/udp.hpp>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>

namespace
{
pace::task<void> serve(pace::udp::socket& socket, unsigned ttl, unsigned& queries)
{
    try
    {
        for (;;)
        {
            const auto packet = co_await socket.receive(4096);
            const auto query = pace::as_string_view(packet.data);
            // This fixture accepts exactly the benchmark's single uncompressed IN A question.
            auto end = query.find('\0', 12);
            if (end == std::string_view::npos || end + 5 > query.size()
                || query.substr(end + 1, 4) != std::string("\0\1\0\1", 4))
            {
                throw std::runtime_error("unexpected benchmark question");
            }
            std::string response(query.substr(0, end + 5));
            response[2] = static_cast<char>(0x81);
            response[3] = static_cast<char>(0x80);
            response[7] = 1;
            response[10] = response[11] = 0;
            response.append("\xc0\x0c\0\1\0\1\0\0\0", 9);
            response += static_cast<char>(ttl);
            response.append("\0\4\x7f\0\0\1", 6);
            ++queries;
            co_await socket.send_to(pace::as_bytes(response), packet.sender);
        }
    }
    catch (const std::system_error& e)
    {
        if (e.code() != std::errc::operation_canceled)
        {
            throw;
        }
    }
}
} // namespace

int main(int argc, char** argv)
{
    const int count = argc > 1 ? std::stoi(argv[1]) : 10000;
    const int ttl = argc > 2 ? std::stoi(argv[2]) : 60;
    if (count < 1 || ttl < 0 || ttl > 255)
    {
        throw std::invalid_argument("expected positive lookup count and TTL from 0 to 255");
    }
    pace::io_context io;
    pace::udp::socket socket(io, {"127.0.0.1", 0});
    pace::dns::resolver_options options;
    options.servers = {"127.0.0.1:" + std::to_string(socket.local_endpoint().port)};
    pace::dns::resolver resolver(io, options);
    unsigned queries = 0;
    io.spawn(serve(socket, static_cast<unsigned>(ttl), queries));
    auto client = [&]() -> pace::task<void>
    {
        const auto lookup = [&] { return resolver.resolve("lookup.pace.test.", pace::dns::family::ipv4); };
        (void)co_await lookup();
        const auto warm = queries;
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < count; ++i)
        {
            auto answer = co_await lookup();
            if (answer.addresses.size() != 1 || answer.addresses.front().text != "127.0.0.1")
            {
                throw std::runtime_error("unexpected benchmark answer");
            }
        }
        auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::cout << "lookups,ttl,upstream_queries,seconds,lookups_per_second\n"
                  << count << ',' << ttl << ',' << queries - warm << ',' << seconds << ',' << count / seconds << '\n';
        io.stop();
    };
    io.spawn(client());
    io.run();
}
