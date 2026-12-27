#include <pace/net/address.hpp>
#include "support/pace_test.hpp"

using namespace pace::net;

TEST_CASE("numeric address round trips and explicit unmapping")
{
    for (auto text : {"0.0.0.0", "192.0.2.37", "::", "::1", "2001:db8::abcd", "::ffff:192.0.2.37"})
    {
        auto address = ip_address::parse(text);
        REQUIRE(address);
        CHECK(ip_address::parse(address->to_string()) == address);
    }
    const auto mapped = ip_address::parse("::ffff:192.0.2.37").value();
    const auto v4 = ip_address::parse("192.0.2.37").value();
    CHECK(mapped != v4);
    CHECK(mapped.unmapped() == v4);
    CHECK(v4.unmapped() == v4);
    CHECK(ip_address::parse("::192.0.2.37").value().unmapped() != v4);
    for (auto text : {"", "localhost", "::1%1", "[::1]", "1.2.3.256", "192.0.2.1:80", " 192.0.2.1"})
    {
        CHECK_FALSE(ip_address::parse(text));
    }
    CHECK_FALSE(ip_address::parse(std::string_view("::1\0x", 5)));
}

TEST_CASE("prefix preserves host bits and compares binary addresses without crossing families")
{
    auto p = ip_prefix::parse("192.0.2.37/24").value();
    CHECK(p.to_string() == "192.0.2.37/24");
    CHECK(p.address().to_string() == "192.0.2.37");
    CHECK(p.network().to_string() == "192.0.2.0");
    CHECK(p.contains(ip_address::parse("192.0.2.255").value()));
    CHECK_FALSE(p.contains(ip_address::parse("192.0.3.0").value()));
    CHECK_FALSE(p.contains(ip_address::parse("::ffff:192.0.2.37").value()));
    for (auto text : {"1.2.3.4/0", "::1/0", "1.2.3.4/32", "2001:db8::1/128", "192.0.2.201/25", "2001:db8::ff/121"})
    {
        auto prefix = ip_prefix::parse(text).value();
        CHECK(prefix.contains(prefix.address()));
        CHECK(prefix.contains(prefix.network()));
        if (prefix.length() == 0)
        {
            CHECK(prefix.network().bytes()[0] == 0);
            CHECK_FALSE(prefix.contains(
                ip_address::parse(prefix.address().family() == pace::address_family::ipv4 ? "::" : "0.0.0.0").value()
            ));
        }
        else if (prefix.length() == 32 || prefix.length() == 128)
        {
            CHECK(prefix.network() == prefix.address());
        }
        else
        {
            CHECK(prefix.network().bytes().back() == 128);
            CHECK_FALSE(
                prefix.contains(ip_address::parse(prefix.length() == 25 ? "192.0.2.127" : "2001:db8::7f").value())
            );
        }
    }
    for (auto text : {"::1", "1.2.3.4/33", "::/129", "::/-1", "::/", "::/1/1", "::/1x"})
    {
        CHECK_FALSE(ip_prefix::parse(text));
    }
}

TEST_CASE("host and port codec never resolves names or infers an unbracketed IPv6 port")
{
    for (auto text : {"localhost:80", "api.example.:443", "192.0.2.1:65535", "[2001:db8::1]:1"})
    {
        auto endpoint = host_port::parse(text);
        REQUIRE(endpoint);
        CHECK(endpoint->to_string() == text);
    }
    CHECK(host_port::parse("[::1]:80").value().host == "::1");
    CHECK(host_port::parse("[::]:0", port_policy::allow_zero).value().port == 0);
    for (auto text :
         {"[::]:0",
          "::1:80",
          "::1",
          "localhost",
          "[localhost]:90",
          "[127.0.0.1]:1",
          ":1",
          "a:",
          "a:99999",
          "a:65536",
          "a:+1",
          "a:80/",
          "http://a:80",
          "a..b:44",
          "300.0.0.1:88",
          "user@host:1",
          "foo :80"})
    {
        CHECK_FALSE(host_port::parse(text));
    }
}
