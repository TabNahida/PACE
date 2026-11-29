#include <pace/dns.hpp>
#include <pace/runtime/run.hpp>

#include <fstream>
#include <iostream>
#include <iterator>

int main(int argc, char** argv)
{
    if (argc != 2 && argc != 4)
    {
        return 2;
    }
    try
    {
        pace::dns::options settings{.timeout = std::chrono::seconds(2), .servers = argv[1], .randomize_case = true};
        if (argc == 4)
        {
#ifdef PACE_HAS_DNS_ENCRYPTED
            std::ifstream ca(argv[3], std::ios::binary);
            std::string pem{std::istreambuf_iterator<char>(ca), {}};
            auto trust = std::make_shared<pace::crypto::trust_store>(false);
            for (const auto& root : pace::crypto::certificates_from_pem(pem))
            {
                trust->add_root(root);
            }
            settings.upstream = pace::dns::dns_over_tls(argv[2], {.trust = std::move(trust)});
#else
            return 2;
#endif
        }
        auto answer = pace::run(pace::dns::resolve("peer.pace.test.", pace::dns::family::ipv4, settings));
        return answer.addresses.size() == 1 && answer.addresses.front().text == "192.0.2.42" ? 0 : 1;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
