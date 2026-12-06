#include <pace/tls/session.hpp>
#include "tls/record.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <system_error>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace;
    const std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
    // Test both untrusted ciphertext and authenticated inner framing with a fixed test traffic secret.
    const std::array<std::byte, 32> secret{};
    const auto algorithm = crypto::cipher::aes_128_gcm;
    try
    {
        auto read = tls::record_protection::tls13(algorithm, crypto::direction::decrypt, secret);
        (void)read.open(input);
    }
    catch (const std::system_error&)
    {
    }
    if (input.size() <= 16385)
    {
        auto key = tls::expand_label(crypto::hash::sha256, secret, "key", {}, 16);
        auto iv = tls::expand_label(crypto::hash::sha256, secret, "iv", {}, 12);
        crypto::aead aead(algorithm, crypto::direction::encrypt, key);
        const auto length = input.size() + 16;
        std::vector<std::byte> record{
            std::byte{23},
            std::byte{3},
            std::byte{3},
            static_cast<std::byte>(length >> 8),
            static_cast<std::byte>(length)
        };
        record.insert(record.end(), input.begin(), input.end());
        record.resize(record.size() + 16);
        aead.seal(std::span(iv).first<12>(), std::span(record).first(5), std::span(record).subspan(5));
        // Previously authenticated data, including a trailing zero, precedes the next inner record.
        const std::array prefix{std::byte{23}, std::byte{0}};
        std::vector<std::byte> plaintext(prefix.begin(), prefix.end());
        std::optional<tls::content_type> type;
        try
        {
            auto read = tls::record_protection::tls13(algorithm, crypto::direction::decrypt, secret);
            type = read.append_opened(record, plaintext);
        }
        catch (const std::system_error&)
        {
            if (plaintext.size() != prefix.size())
            {
                std::abort();
            }
        }
        try
        {
            auto read = tls::record_protection::tls13(algorithm, crypto::direction::decrypt, secret);
            const auto opened = read.open_in_place(record);
            if (opened.type != type || !std::ranges::equal(opened.payload, std::span(plaintext).subspan(prefix.size())))
            {
                std::abort();
            }
        }
        catch (const std::system_error&)
        {
            if (type)
            {
                std::abort();
            }
        }
        if (plaintext.size() < prefix.size() || !std::equal(prefix.begin(), prefix.end(), plaintext.begin()))
        {
            std::abort();
        }
    }
    return 0;
}
