#include <pace/dns.hpp>
#include <pace/runtime/run.hpp>

#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
using pace::dns::record_type;

void require(bool valid, const char* failure)
{
    if (!valid)
    {
        throw std::runtime_error(failure);
    }
}

pace::task<void> expect_error(pace::dns::resolver& resolver, const char* name, int code)
{
    try
    {
        (void)co_await resolver.query(name, record_type::a);
    }
    catch (const std::system_error& error)
    {
        if (error.code() == std::error_code(code, pace::dns::error_category()))
        {
            co_return;
        }
        throw;
    }
    throw std::runtime_error(std::string("expected DNS failure for ") + name);
}

pace::task<void> check_answers(pace::dns::resolver& resolver)
{
    const auto answer = co_await resolver.resolve("peer.pace.test.", pace::dns::family::ipv4);
    require(answer.addresses.size() == 1 && answer.addresses.front().text == "192.0.2.42", "unexpected A record");
    const auto chain = co_await resolver.resolve("alias.pace.test.", pace::dns::family::ipv4);
    require(
        chain.canonical_name == "peer.pace.test" && chain.addresses.size() == 1
            && chain.addresses.front().text == "192.0.2.42",
        "unexpected CNAME chain result"
    );
    const auto bulk = co_await resolver.query("bulk.pace.test.", record_type::a);
    require(bulk.records.size() == 100, "large A RRset is incomplete");
    const auto https = co_await resolver.query("service.pace.test.", record_type::https);
    require(https.records.size() == 1, "missing HTTPS record");
    const auto* service = https.records.front().as_service_binding();
    require(
        service && service->priority == 1 && service->target == "." && service->port() == 8443
            && service->alpn() == std::vector<std::string>{"h2", "h3"},
        "unexpected HTTPS service binding"
    );
    co_await expect_error(resolver, "missing.pace.test.", 4);
    co_await expect_error(resolver, "failure.pace.test.", 3);
}

pace::task<void> check_bad_name(pace::dns::resolver& resolver)
{
    try
    {
        (void)co_await resolver.query("peer.pace.test.", record_type::a);
    }
    catch (const std::system_error& error)
    {
        if (error.code() == std::errc::protocol_error)
        {
            co_return;
        }
        throw;
    }
    throw std::runtime_error("encrypted DNS accepted the wrong certificate name");
}
} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        return 2;
    }
    const std::string_view mode = argv[2];
    const bool dot = mode == "dot" || mode == "dot-bad-name";
    const bool doh = mode == "doh-get" || mode == "doh-post" || mode == "doh3" || mode == "doh-bad-name"
                     || mode == "doh-opportunistic";
    const bool doq = mode == "doq" || mode == "doq-bad-name" || mode == "doq-opportunistic";
    const bool tls = dot || doh || doq;
    if (argc != (tls ? 4 : 3) || (!tls && mode != "udp" && mode != "tcp"))
    {
        return 2;
    }
    try
    {
        pace::dns::resolver_options settings{
            .servers = {argv[1]},
            .plaintext = mode == "tcp" ? pace::dns::plaintext_transport::tcp
                                       : pace::dns::plaintext_transport::udp_with_tcp_fallback,
            .timeout = std::chrono::seconds(3),
            .tries = 2
        };
        if (tls)
        {
#ifdef PACE_HAS_DNS_ENCRYPTED
            std::ifstream ca(argv[3], std::ios::binary);
            require(ca.good(), "cannot open the DNS peer CA");
            const std::string pem{std::istreambuf_iterator<char>(ca), {}};
            auto trust = std::make_shared<pace::crypto::trust_store>(pace::crypto::trust_roots::none);
            for (const auto& root : pace::crypto::certificates_from_pem(pem))
            {
                trust->add_root(root);
            }
            const bool opportunistic = mode.ends_with("-opportunistic");
            const std::string name = opportunistic || mode.ends_with("-bad-name") ? "wrong.pace.test" : "localhost";
            const auto profile =
                opportunistic ? pace::dns::privacy_profile::opportunistic : pace::dns::privacy_profile::strict;
            pace::tls::config config;
            config.trust = std::move(trust);
            if (dot)
            {
                settings.upstream = pace::dns::dns_over_tls(name, config, {.profile = profile});
            }
            if (doh)
            {
#ifdef PACE_HAS_DOH
                auto uri = "https://" + name + "/dns-query{?dns}";
                settings.upstream = pace::dns::dns_over_https(
                    std::move(uri),
                    config,
                    {.method = mode == "doh-get" ? pace::dns::doh_method::get : pace::dns::doh_method::post,
                     .profile = profile,
                     .prefer_http3 = mode == "doh3"}
                );
#else
                return 2;
#endif
            }
            if (doq)
            {
#ifdef PACE_HAS_DOQ
                settings.upstream = pace::dns::dns_over_quic(name, config, {.profile = profile});
#else
                return 2;
#endif
            }
#else
            return 2;
#endif
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                pace::dns::resolver resolver(io, settings);
                if (mode.ends_with("-bad-name"))
                {
                    co_await check_bad_name(resolver);
                }
                else
                {
                    co_await check_answers(resolver);
                }
            }
        );
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
