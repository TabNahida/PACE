// Verified HTTP/1 test client for external TLS and ECH peers. Input address must be numeric.
#include <pace/runtime/run.hpp>
#include <pace/tls/stream.hpp>

#include <fstream>
#include <iostream>
#include <iterator>

namespace
{
std::string load(const char* path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        throw std::runtime_error("cannot open TLS fixture");
    }
    return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 5 || argc > 7)
    {
        std::cerr << "usage: pace_native_tls_client <address> <port> <name> <CA.pem|system> [ech-config-list] "
                     "[--cloudflare-trace]\n";
        return 2;
    }
    try
    {
        pace::tls::config cfg;
        cfg.alpn = {"http/1.1"};
        if (std::string_view(argv[4]) != "system")
        {
            auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
            for (const auto& cert : pace::crypto::certificates_from_pem(load(argv[4])))
            {
                trust->add_root(cert);
            }
            cfg.trust = std::move(trust);
        }
        if (argc >= 6)
        {
            auto list = load(argv[5]);
            if (list.empty())
            {
                throw std::runtime_error("empty ECH list");
            }
            const auto bytes = pace::as_bytes(list);
            cfg.ech_configs.assign(bytes.begin(), bytes.end());
        }
        bool trace = argc == 7;
        if (trace && std::string_view(argv[6]) != "--cloudflare-trace")
        {
            return 2;
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                auto stream = co_await pace::tls::connect(
                    io,
                    cfg,
                    {argv[1], static_cast<std::uint16_t>(std::stoul(argv[2]))},
                    argv[3]
                );
                if (!cfg.ech_configs.empty() && !stream.ech_accepted())
                {
                    throw std::runtime_error("ECH not accepted");
                }
                std::string request = std::string("GET ") + (trace ? "/cdn-cgi/trace" : "/")
                                      + " HTTP/1.1\r\nHost: " + argv[3] + "\r\nConnection: close\r\n\r\n";
                co_await pace::write(stream, request);
                std::string response;
                while (response.size() < 65536)
                {
                    std::array<std::byte, 4096> data;
                    auto n = co_await stream.read_some(data);
                    if (!n)
                    {
                        break;
                    }
                    response.append(reinterpret_cast<const char*>(data.data()), n);
                    if (trace ? response.find("sni=encrypted") != response.npos
                              : response.find("\r\n\r\n") != response.npos)
                    {
                        break;
                    }
                }
                if (!response.starts_with("HTTP/") || (trace && response.find("sni=encrypted") == response.npos))
                {
                    throw std::runtime_error("missing expected peer response");
                }
                std::cout << response.substr(0, response.find("\r\n"))
                          << (stream.ech_accepted() ? " (ECH accepted)" : "") << '\n';
            }
        );
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
