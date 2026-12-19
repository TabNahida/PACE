#include <pace/crypto/primitives.hpp>
#include <pace/p2p.hpp>

#include <array>

namespace pace::p2p
{
credentials make_credentials()
{
    std::array<std::byte, 40> bytes{};
    crypto::random_bytes(bytes);
    std::string text;
    for (auto b : bytes)
    {
        text += "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[std::to_integer<unsigned>(b) & 63];
    }
    return {text.substr(0, 8), text.substr(8)};
}

} // namespace pace::p2p
