#include <pace/runtime/base64.hpp>
#include "support/pace_test.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
namespace b64 = pace::base64;

std::string text(const std::vector<std::byte>& bytes)
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}
} // namespace

TEST_CASE("base64 encodes the RFC 4648 test vectors in both alphabets")
{
    constexpr std::array<std::pair<std::string_view, std::string_view>, 7> vectors{{
        {"", ""},
        {"f", "Zg=="},
        {"fo", "Zm8="},
        {"foo", "Zm9v"},
        {"foob", "Zm9vYg=="},
        {"fooba", "Zm9vYmE="},
        {"foobar", "Zm9vYmFy"},
    }};
    for (const auto& [plain, encoded] : vectors)
    {
        CHECK(b64::encode(plain) == encoded);
        CHECK(b64::encode(plain, b64::alphabet::url) == encoded);
        auto unpadded = std::string(encoded);
        unpadded.erase(unpadded.find_last_not_of('=') + 1);
        CHECK(b64::encode(plain, b64::alphabet::standard, false) == unpadded);
        CHECK(text(b64::decode(encoded).value()) == plain);
        CHECK(text(b64::decode(unpadded).value()) == plain);
        CHECK(text(b64::decode(unpadded, b64::alphabet::url).value()) == plain);
    }
    // The alphabets differ in the last two characters.
    const std::array<std::byte, 3> high{std::byte{0xfb}, std::byte{0xff}, std::byte{0xbf}};
    CHECK(b64::encode(high) == "+/+/");
    CHECK(b64::encode(high, b64::alphabet::url) == "-_-_");
    CHECK(b64::decode("+/+/") == std::vector<std::byte>(high.begin(), high.end()));
    CHECK(b64::decode("-_-_", b64::alphabet::url) == std::vector<std::byte>(high.begin(), high.end()));
    CHECK_FALSE(b64::decode("-_-_"));
    CHECK_FALSE(b64::decode("+/+/", b64::alphabet::url));
    // Every byte value round-trips.
    std::vector<std::byte> all;
    for (unsigned i = 0; i < 256; ++i)
    {
        all.push_back(static_cast<std::byte>(i));
    }
    CHECK(b64::decode(b64::encode(all)) == all);
    CHECK(b64::decode(b64::encode(all, b64::alphabet::url, false), b64::alphabet::url) == all);
}

TEST_CASE("base64 decoding rejects malformed text")
{
    for (const std::string_view malformed : {
             "Z",           // one leftover character
             "Zm9vY",       // the same after a full group
             "Zg=",         // padding that does not complete the group
             "Zg===",       // too much padding
             "=",           // padding alone
             "====",        // a group of padding
             "Zg==Zg==",    // padding inside the text
             "Zm9=v",       // padding before the end
             "Zh==",        // unused bits set
             "Zm9=",        // unused bits set with one '='
             "Zm 9v",       // whitespace
             "Zm9v\n",      // a line break
             "Zm9v!",       // outside the alphabet
             "Zm9\xc3\xa9", // non-ASCII
         })
    {
        CHECK_MESSAGE(!b64::decode(malformed), malformed);
    }
    CHECK(b64::decode("")->empty());
}
