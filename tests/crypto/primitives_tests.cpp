#include <pace/crypto.hpp>
#include "crypto/hex.hpp"
#include "crypto/ike_vectors.hpp"
#include "crypto/update_context.hpp"
#include "support/pace_test.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <concepts>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <utility>

#include <openssl/crypto.h>
#include <openssl/err.h>

#ifdef __APPLE__
#include <sys/mman.h>
#endif

namespace
{
using namespace pace::crypto;
using bytes = std::span<const std::byte>;
using buffer = std::vector<std::byte>;
using pace::test::hex;

bytes as_bytes(std::string_view text)
{
    return {reinterpret_cast<const std::byte*>(text.data()), text.size()};
}

buffer sequence(std::size_t size)
{
    buffer result(size);
    for (std::size_t i = 0; i < size; ++i)
    {
        result[i] = static_cast<std::byte>(i % 251);
    }
    return result;
}

TEST_CASE("SHA-512, legacy hashes and incremental digest and HMAC contexts")
{
    const auto abc = as_bytes("abc");
    const auto expected_sha512 =
        hex("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
            "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    auto digest_state = hash_context(hash::sha512);
    digest_state.update(abc.first(1));
    digest_state.update({});
    auto moved = std::move(digest_state);
    CHECK_THROWS_AS(digest_state.update(abc), std::logic_error);
    moved.update(abc.subspan(1));
    CHECK(moved.finish() == expected_sha512);
    CHECK_THROWS_AS((void)moved.finish(), std::logic_error);
    CHECK(digest(hash::sha512, abc) == expected_sha512);

    const auto message = as_bytes("Hi There");
    const buffer key(20, std::byte{0x0b});
    const auto expected_mac =
        hex("87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cde"
            "daa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854");
    auto mac = hmac_context(hash::sha512, key);
    mac.update(message.first(3));
    mac.update(message.subspan(3));
    CHECK(std::ranges::equal(mac.finish(), expected_mac)); // RFC 4231 case 1
    CHECK_THROWS_AS(mac.update({}), std::logic_error);
    CHECK(std::ranges::equal(hmac(hash::sha512, key, message), expected_mac));
    auto long_mac = hmac_context(hash::sha512, buffer(131, std::byte{0xaa}));
    long_mac.update(as_bytes("Test Using Larger Than Block-Size Key - Hash Key First"));
    CHECK(
        std::ranges::equal(
            long_mac.finish(),
            hex("80b24263c7c1a3ebb71493c1dd7be8b49b46d1f41b4aeec1121b013783f8f352"
                "6b56d037e05f2598bd0fd2215d6a1e5295e64f73f63f0aec8b915a985d786598")
        )
    ); // RFC 4231 case 6

    auto legacy_sha = legacy::sha1_context();
    auto legacy_md5 = legacy::md5_context();
    auto legacy_mac = legacy::hmac_sha1_context(key);
    for (const auto byte : abc)
    {
        legacy_sha.update(bytes(&byte, 1));
        legacy_md5.update(bytes(&byte, 1));
    }
    legacy_mac.update(message.first(1));
    legacy_mac.update(message.subspan(1));
    const auto expected_sha1 = hex("a9993e364706816aba3e25717850c26c9cd0d89d");
    const auto expected_md5 = hex("900150983cd24fb0d6963f7d28e17f72");
    const auto expected_hmac_sha1 = hex("b617318655057264e28bc0b6fb378c8ef146be00"); // RFC 2202 case 1
    CHECK(legacy_sha.finish() == expected_sha1);
    CHECK(legacy_md5.finish() == expected_md5);
    CHECK(std::ranges::equal(legacy_mac.finish(), expected_hmac_sha1));
    CHECK(std::ranges::equal(legacy::sha1(abc), expected_sha1));
    CHECK(std::ranges::equal(legacy::md5(abc), expected_md5));
    CHECK(std::ranges::equal(legacy::hmac_sha1(key, message), expected_hmac_sha1));
}

TEST_CASE("digests written to caller storage and reused hash contexts match the allocating digest")
{
    // A packet transform such as Salamander hashes a key and a per-packet salt for every datagram.
    const auto key = as_bytes("password");
    const auto first = sequence(8), second = sequence(1200);
    for (const auto algorithm :
         {hash::sha256, hash::sha384, hash::sha512, hash::blake2s_256, hash::blake2b_256, hash::blake3})
    {
        CAPTURE(static_cast<int>(algorithm));
        const auto size = hash_size(algorithm);
        // One byte more than the largest digest, so the oversized output below stays inside the storage.
        std::array<std::byte, 65> storage{};
        const auto output = std::span(storage).first(size);
        digest(algorithm, second, output);
        CHECK(std::ranges::equal(output, digest(algorithm, second)));
        CHECK_THROWS_AS(digest(algorithm, second, std::span(storage).first(size - 1)), std::invalid_argument);

        hash_context context(algorithm);
        for (const auto* message : {&first, &second, &first})
        {
            context.update(key);
            context.update(*message);
            context.finish(output);
            buffer joined(key.begin(), key.end());
            joined.insert(joined.end(), message->begin(), message->end());
            CHECK(std::ranges::equal(output, digest(algorithm, joined)));
        }
        context.update(second);
        context.reset();
        context.update(first);
        context.finish(output);
        CHECK(std::ranges::equal(output, digest(algorithm, first)));
        CHECK_THROWS_AS(context.finish(std::span(storage).first(size + 1)), std::invalid_argument);
        // The context survives a rejected output and still finishes the ordinary way.
        context.update(first);
        CHECK(context.finish() == digest(algorithm, first));
        CHECK_THROWS_AS(context.reset(), std::logic_error);
        CHECK_THROWS_AS(context.finish(output), std::logic_error);
    }
    auto sha1 = legacy::sha1_context();
    std::array<std::byte, 20> sha1_output{};
    sha1.update(as_bytes("abc"));
    sha1.finish(sha1_output);
    CHECK(std::ranges::equal(sha1_output, hex("a9993e364706816aba3e25717850c26c9cd0d89d")));
}

TEST_CASE("PBKDF2 uses the selected SHA-2 hash and checks provider limits before allocating")
{
    // RFC 7914 section 11. Two SHA-256 blocks.
    CHECK(
        std::ranges::equal(
            pbkdf2(hash::sha256, as_bytes("passwd"), as_bytes("salt"), 1, 64),
            hex("55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc"
                "49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783")
        )
    );
    // RFC 7677 section 3 example, with the decoded salt. Expected values checked with hashlib.pbkdf2_hmac.
    CHECK(
        std::ranges::equal(
            pbkdf2(hash::sha256, as_bytes("pencil"), hex("5b6d99689d12358eeca04b141236fa81"), 4096, 32),
            hex("c4a49510323ab4f952cac1fa99441939e78ea74d6be81ddf7096e87513dc615d")
        )
    );
    CHECK(
        std::ranges::equal(
            pbkdf2(hash::sha384, hex("700073"), hex("610062"), 2, 33),
            hex("f9d91c2ddc156de3b222ca3f3d55f000629aa5dbabb4b019f25c61088483b03b56")
        )
    );
    CHECK(
        std::ranges::equal(
            pbkdf2(hash::sha512, {}, {}, 3, 32),
            hex("ba78a2c18fe1f3cfffaba0f93ccf85fc342edf2c34ff439f928c464fe04ee9c4")
        )
    );
    for (auto algorithm : {hash::blake2s_256, hash::blake2b_256, hash::blake3})
    {
        CHECK_THROWS_AS((void)pbkdf2(algorithm, {}, {}, 1, 32), std::invalid_argument);
    }
    CHECK_THROWS_AS((void)pbkdf2(hash::sha256, {}, {}, 0, 32), std::invalid_argument);
    CHECK_THROWS_AS((void)pbkdf2(hash::sha256, {}, {}, UINT32_MAX, 32), std::invalid_argument);
    CHECK_THROWS_AS((void)pbkdf2(hash::sha256, {}, {}, 1, 0), std::invalid_argument);
    CHECK_THROWS_AS((void)pbkdf2(hash::sha256, {}, {}, 1, std::size_t{INT_MAX} + 1), std::length_error);
}

TEST_CASE("HKDF expands SHA-1, SHA-512 and BLAKE hashes and PBKDF2 preserves embedded zeroes")
{
    const auto info = hex("f0f1f2f3f4f5f6f7f8f9");
    const auto prk = legacy::hkdf_extract_sha1(hex("000102030405060708090a0b0c"), buffer(11, std::byte{0x0b}));
    CHECK(std::ranges::equal(prk, hex("9b6c18c432a7bf8f0e71c8eb88f4b30baa2ba243"))); // RFC 5869 A.4
    CHECK(
        std::ranges::equal(
            legacy::hkdf_expand_sha1(prk, info, 42),
            hex("085a01ea1b10f36933068b56efa5ad81a4f14b822f5b091568a9cdd4f155fda2c22e422478d305f3f896")
        )
    );
    CHECK(legacy::hkdf_expand_sha1(prk, info, 5100).size() == 5100);
    CHECK_THROWS_AS((void)legacy::hkdf_expand_sha1(prk, info, 5101), std::length_error);

    // Independently generated with Python hmac, hashlib and the blake3 bindings.
    const auto check_hkdf = [](hash algorithm, std::string_view extract, std::string_view expand)
    {
        const auto secret = hkdf_extract(algorithm, as_bytes("pepper"), as_bytes("pace primitive vectors"));
        CHECK(std::ranges::equal(secret, hex(extract)));
        CHECK(std::ranges::equal(hkdf_expand(algorithm, secret, as_bytes("app info"), 71), hex(expand)));
        CHECK(hkdf_expand(algorithm, secret, {}, 0).empty());
        CHECK_THROWS_AS((void)hkdf_expand(algorithm, secret, {}, 255 * hash_size(algorithm) + 1), std::length_error);
    };
    check_hkdf(
        hash::sha512,
        "d937d82eabe825729127cdb3bf29379ab6e130dc2334077076ed0c0cd8ac84ac0c"
        "a0863fee780089f808fbe58d7875d70b9490b3d6d164d4ae6f14bacc1e6021",
        "df01ab68a5677c2cb2ec0bc2e91ee83656c3ac72b445911488f5569c6d5f26838"
        "1e8b963d333d09531dbdd42354dae508102ead98d8a9b1098824d97bbcaf797e0e92b1a973905"
    );
    check_hkdf(
        hash::blake2s_256,
        "4e862fe366587df11d69bc6bc8205f492a869a2f5536dbe592a68d407f1d5236",
        "cfe665535b8c9e3bed0cacffdc0cf6bea1d53b5f6d0350cad8d3a87d19cd6d49ce"
        "144eff66fb9ab48cbdbba2716d6bccea6cb67553dfe27b9ebeb20f37099618f8c96a58090915"
    );
    check_hkdf(
        hash::blake2b_256,
        "a043800bb48258814c261e271937de074b6c495c213825be6a66fcefd071cdc1",
        "76d10d5f340d5b6ffb93054083c2e8bfa7d490639283e37cf2c92d7c7e8e092fcbe"
        "a299ef9a63d59a886a69161ca6b8645dde865dcba6a51f2a0ddb4943a1e7f7f36425ca697ec"
    );

    check_hkdf(
        hash::blake3,
        "bd7e99cff62ecccbbfd9044d02d274aade9644144613e98fb59a1ff38983d335",
        "b5f4b694b04375f41ea39c85884a7dccb3edc2f8852eeaa93b680c249632135b"
        "06b9a522f4fc2fc754f0e1bd6913cfc86617c15456a49fe85de35ab99a39d49f9bb1bc221e73cc"
    );

    CHECK(
        std::ranges::equal(
            legacy::pbkdf2_hmac_sha1(as_bytes("password"), as_bytes("salt"), 1, 20),
            hex("0c60c80f961f0e71f3a9b524af6012062fe037a6")
        )
    ); // RFC 6070
    CHECK(
        std::ranges::equal(
            legacy::pbkdf2_hmac_sha1(
                as_bytes(std::string_view("pass\0word", 9)),
                as_bytes(std::string_view("sa\0lt", 5)),
                4096,
                16
            ),
            hex("56fa6aa75548099dcc37d7f03425e0c3")
        )
    );
    CHECK_THROWS_AS((void)legacy::pbkdf2_hmac_sha1({}, {}, 0, 16), std::invalid_argument);
    CHECK(legacy::pbkdf2_hmac_sha1({}, {}, 1, 0).empty());
}

TEST_CASE("Derived key results own their secret storage")
{
    auto prk = hkdf_extract(hash::sha256, {}, as_bytes("temporary input"));
    static_assert(std::same_as<decltype(prk), secret_buffer>);
    static_assert(std::same_as<buffer, std::vector<std::byte>>);
    auto output = hkdf_expand(hash::sha256, prk, {}, 32);
    static_assert(std::same_as<decltype(output), secret_buffer>);
    const auto copy = output;
    output.resize(64);
    CHECK(std::ranges::equal(bytes(output).first(32), copy));
    erase(output);
    CHECK(std::ranges::all_of(output, [](auto byte) { return byte == std::byte{0}; }));
    const auto moved = std::move(prk);
    CHECK(hkdf_expand(hash::sha256, moved, {}, 32) == copy);
    CHECK(hkdf_expand(hash::sha256, hkdf_extract(hash::sha256, {}, as_bytes("temporary input")), {}, 32) == copy);
}

TEST_CASE("constant-time comparison and movable key exchanges")
{
    const auto left = pace::test::bytes_of(1, 2, 3);
    const auto right = pace::test::bytes_of(1, 2, 4);
    CHECK(constant_time_equal(left, left));
    CHECK_FALSE(constant_time_equal(left, right));
    CHECK_FALSE(constant_time_equal(left, bytes(left).first(2)));
    CHECK(constant_time_equal({}, {}));
    secret_buffer a(3), b(3);
    a.assign(left);
    b.assign(left);
    CHECK(a == b);
    b.assign(right);
    CHECK_FALSE(a == b);

    key_exchange first(named_group::x25519);
    const auto share = first.offer();
    key_exchange moved(std::move(first));
    CHECK(moved.offer() == share);
    CHECK_THROWS_AS((void)first.offer(), std::logic_error); // NOLINT(bugprone-use-after-move): the moved-from rule
    first = std::move(moved);
    CHECK(first.offer() == share);
}

TEST_CASE("Secret buffer mutations wipe bytes in retained storage")
{
    const auto original = sequence(8);
    secret_buffer secret;
    secret.assign(original);
    // These bytes stay live through in-place mutations. Observe the tail before growing again.
    const auto retained = bytes(secret);
    const auto tail_is_wiped = [&]
    { return std::ranges::all_of(retained.subspan(secret.size()), [](auto byte) { return byte == std::byte{0}; }); };

    secret.resize(4);
    REQUIRE(secret.data() == retained.data());
    CHECK(std::ranges::equal(secret, bytes(original).first(4)));
    CHECK(tail_is_wiped());

    secret.resize(original.size());
    CHECK(std::ranges::all_of(bytes(secret).subspan(4), [](auto byte) { return byte == std::byte{0}; }));
    secret.assign(original);
    secret.clear();
    REQUIRE(secret.data() == retained.data());
    CHECK(secret.empty());
    CHECK(tail_is_wiped());

    secret_buffer shorter;
    shorter.assign(bytes(original).subspan(2, 3));
    secret.assign(original);
    secret = shorter;
    REQUIRE(secret.data() == retained.data());
    CHECK(secret == shorter);
    CHECK(tail_is_wiped());

    secret.assign(original);
    secret.assign(bytes(secret).subspan(2, 3));
    REQUIRE(secret.data() == retained.data());
    CHECK(secret == shorter);
    CHECK(tail_is_wiped());
}

TEST_CASE("HKDF accepts at most 32 KiB of info")
{
    // RFC 5869 expand computed independently with Python's hmac.digest.
    const auto prk = sequence(64);
    CHECK(
        std::ranges::equal(
            hkdf_expand(hash::sha512, prk, sequence(32768), 72),
            hex("daadf8952836ee261946650ac6c1034f5a4c3325fb19a5cccb2ef6fa092d142700"
                "7d2c86c654963a7b410080d318994a54d62470e9da8b68512357bed1d8f1f65d940bbc098256b7")
        )
    );
    const auto oversized = sequence(32769);
    for (auto algorithm :
         {hash::sha256, hash::sha384, hash::sha512, hash::blake2s_256, hash::blake2b_256, hash::blake3})
    {
        CHECK_THROWS_AS((void)hkdf_expand(algorithm, prk, oversized, 72), std::length_error);
        CHECK_THROWS_AS((void)hkdf_expand(algorithm, prk, oversized, 0), std::length_error);
    }
    CHECK_THROWS_AS((void)legacy::hkdf_expand_sha1(prk, oversized, 72), std::length_error);
    CHECK_THROWS_AS((void)legacy::hkdf_expand_sha1(prk, oversized, 0), std::length_error);
}

TEST_CASE("Native BLAKE2s verifies the exact tag length")
{
    const auto message = sequence(64);
    const auto key = bytes(message).first(32);
    const auto test_size = [&](auto verify, buffer known_tag)
    {
        CHECK(verify(key, message, known_tag));
        CHECK_FALSE(verify(key, message, {}));
        CHECK_FALSE(verify(key, message, bytes(known_tag).first(known_tag.size() - 1)));
        known_tag.front() ^= std::byte{1};
        CHECK_FALSE(verify(key, message, known_tag));
        known_tag.front() ^= std::byte{1};
        known_tag.back() ^= std::byte{1};
        CHECK_FALSE(verify(key, message, known_tag));
        known_tag.back() ^= std::byte{1};
        known_tag.push_back(std::byte{0});
        CHECK_FALSE(verify(key, message, known_tag));
    };
    test_size(verify_blake2s_mac_128, hex("f1efa90d2547036841ecd3627fafbc36"));
    test_size(verify_blake2s_mac_256, hex("8975b0577fd35566d750b362b0897a26c399136df07bababbde6203ff2954ed4"));
    CHECK_FALSE(verify_blake2s_mac_128(key, message, bytes(blake2s_mac_256(key, message)).first(16)));
    CHECK(verify_blake2s_mac_128(key, {}, blake2s_mac_128(key, {})));
    CHECK(verify_blake2s_mac_256(key, {}, blake2s_mac_256(key, {})));
}

TEST_CASE("A failing provider update destroys the state and propagates its error")
{
    auto state = std::make_unique<unsigned>(0);
    update_context(state, [](unsigned& progress) { ++progress; });
    REQUIRE(state);
    CHECK(*state == 1);
    CHECK_THROWS_WITH_AS(
        update_context(
            state,
            [](unsigned& progress)
            {
                ++progress;
                throw std::runtime_error("provider failed after updating");
            }
        ),
        "provider failed after updating",
        std::runtime_error
    );
    CHECK_FALSE(state);
}

#if defined(__APPLE__) && SIZE_MAX > UINT32_MAX
TEST_CASE("Oversized XChaCha inputs leave the packet untouched and CFB size errors are retryable")
{
    constexpr auto size = static_cast<std::size_t>(INT_MAX) + 1;
    // Reserve inaccessible pages to catch both provider reads and erroneous cleanup without committing RAM.
    auto* region = static_cast<std::uint8_t*>(mmap(nullptr, size + 16, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0));
    REQUIRE(region != MAP_FAILED);
    const auto unmap = [](std::uint8_t* address) { munmap(address, size + 16); };
    const std::unique_ptr<std::uint8_t, decltype(unmap)> mapping(region, unmap);
    const std::span large(reinterpret_cast<std::byte*>(region), size);
    const std::span large_packet(reinterpret_cast<std::byte*>(region), size + 16);
    const std::array<std::byte, 32> key{};
    const std::array<std::byte, 24> nonce{};
    xchacha20_poly1305 writer(direction::encrypt, key);
    xchacha20_poly1305 reader(direction::decrypt, key);
    buffer packet(17, std::byte{0x5a});
    const auto plaintext = packet;
    CHECK_THROWS_AS(writer.seal(nonce, large, packet), std::length_error);
    CHECK_THROWS_AS(writer.seal(nonce, {}, large_packet), std::length_error);
    CHECK_THROWS_AS(static_cast<void>(reader.open(nonce, large, packet)), std::length_error);
    CHECK_THROWS_AS(static_cast<void>(reader.open(nonce, {}, large_packet)), std::length_error);
    CHECK(packet == plaintext);
    writer.seal(nonce, {}, packet);
    REQUIRE(reader.open(nonce, {}, packet));
    CHECK(packet.front() == plaintext.front());

    const auto iv = std::span(nonce).first<16>();
    legacy::aes_cfb128 cfb(direction::encrypt, key, iv);
    auto expected = plaintext;
    legacy::aes_cfb128(direction::encrypt, key, iv).update(expected);
    packet = plaintext;
    cfb.update(std::span(packet).first(7));
    CHECK_THROWS_AS(cfb.update(large), std::length_error);
    cfb.update(std::span(packet).subspan(7));
    CHECK(packet == expected);
}
#endif

TEST_CASE("BLAKE2s native MAC and BLAKE2b parameterized output")
{
    CHECK(digest(hash::blake2s_256, {}) == hex("69217a3079908094e11121d042354a7c1f55b6482ca1a51e1b250dfd1ed0eef9"));
    const auto input = sequence(64);
    CHECK(
        std::ranges::equal(
            blake2s_mac_256(bytes(input).first(32), input),
            hex("8975b0577fd35566d750b362b0897a26c399136df07bababbde6203ff2954ed4")
        )
    ); // BLAKE2 team's blake2-kat.json, keyed with 00..1f
    CHECK(std::ranges::equal(blake2s_mac_128(bytes(input).first(32), input), hex("f1efa90d2547036841ecd3627fafbc36")));
    CHECK_THROWS_AS((void)blake2s_mac_128({}, input), std::invalid_argument);
    CHECK_THROWS_AS((void)blake2s_mac_256(input, input), std::invalid_argument);
    CHECK(
        digest(hash::blake2b_256, as_bytes("abc"))
        == hex("bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319")
    );
}

TEST_CASE("BLAKE3 reference vectors cover chunk boundaries and extended derive_key output")
{
    std::ifstream cases(pace::test::test_root() / "crypto" / "blake3_vectors.txt");
    REQUIRE(cases.good());
    std::string line;
    std::size_t count{};
    while (std::getline(cases, line))
    {
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        std::istringstream row(line);
        std::size_t size{};
        std::string expected_hash, expected_key;
        REQUIRE(static_cast<bool>(row >> size >> expected_hash >> expected_key));
        CAPTURE(size);
        const auto input = sequence(size);
        const auto key = hex(expected_key);
        auto state = hash_context(hash::blake3);
        for (std::size_t offset = 0; offset < size; offset += 333)
        {
            state.update(bytes(input).subspan(offset, std::min<std::size_t>(333, size - offset)));
        }
        CHECK(state.finish() == hex(expected_hash));
        CHECK(digest(hash::blake3, input) == hex(expected_hash));
        CHECK(
            std::ranges::equal(
                blake3_derive_key("BLAKE3 2019-12-27 16:29:52 test vectors context", input, key.size()),
                key
            )
        );
        ++count;
    }
    CHECK(count == 35);
    CHECK(blake3_derive_key({}, {}, 0).empty());
}

TEST_CASE("AES ECB, CBC and CFB128 match FIPS 197 and NIST SP 800-38A")
{
    const auto block_input = hex("00112233445566778899aabbccddeeff");
    for (const auto size : {16U, 32U})
    {
        const auto key = sequence(size);
        const auto block_output =
            hex(size == 16 ? "69c4e0d86a7b0430d8cdb78070b4c55a" : "8ea2b7ca516745bfeafc49904b496089");
        aes_block encrypt(direction::encrypt, key);
        aes_block decrypt(direction::decrypt, key);
        CHECK(std::ranges::equal(encrypt(bytes(block_input).first<16>()), block_output));
        CHECK(std::ranges::equal(encrypt(bytes(block_input).first<16>()), block_output));
        CHECK(std::ranges::equal(decrypt(bytes(block_output).first<16>()), block_input));
    }

    const auto key192 = sequence(24);
    const auto block192 = aes_block(direction::encrypt, key192)(bytes(block_input).first<16>());
    CHECK(std::ranges::equal(block192, hex("dda97ca4864cdfe06eaf70a0ec0d7191")));
    CHECK(std::ranges::equal(aes_block(direction::decrypt, key192)(block192), block_input));

    const auto iv_data = sequence(16);
    const auto iv = bytes(iv_data).first<16>();
    const auto message =
        hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51"
            "30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    for (const auto size : {16U, 32U})
    {
        CAPTURE(size);
        const auto key = size == 16 ? hex("2b7e151628aed2a6abf7158809cf4f3c")
                                    : hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
        const auto cbc_expected =
            hex(size == 16 ? "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2"
                             "73bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca307586e1a7"
                           : "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d"
                             "39f23369a9d9bacfa530e26304231461b2eb05e2c39be9fcda6c19078c6a9d1b");
        const auto cfb_expected =
            hex(size == 16 ? "3b3fd92eb72dad20333449f8e83cfb4ac8a64537a0b3a93fcde3cdad9f1ce58b"
                             "26751f67a3cbb140b1808cf187a4f4dfc04b05357c5d1c0eeac4c66f9ff7f2e6"
                           : "dc7e84bfda79164b7ecd8486985d386039ffed143b28b1c832113c6331e5407b"
                             "df10132415e54b92a13ed0a8267ae2f975a385741ab9cef82031623d55b1e471");
        aes_cbc cbc_writer(direction::encrypt, key);
        aes_cbc cbc_reader(direction::decrypt, key);
        auto packet = message;
        cbc_writer.crypt(iv, packet);
        CHECK(packet == cbc_expected);
        cbc_reader.crypt(iv, packet);
        CHECK(packet == message);
        CHECK_THROWS_AS(cbc_writer.crypt(iv, std::span(packet).first(15)), std::invalid_argument);
        auto fresh_iv = sequence(16);
        fresh_iv.front() ^= std::byte{0x71}; // A distinct fixture IV for the second encryption.
        const auto second_iv = bytes(fresh_iv).first<16>();
        auto second_expected = message;
        aes_cbc(direction::encrypt, key).crypt(second_iv, second_expected);
        cbc_writer.crypt(second_iv, {});
        cbc_writer.crypt(second_iv, packet);
        CHECK(packet == second_expected);
        CHECK(packet != cbc_expected);
        cbc_reader.crypt(second_iv, packet);
        CHECK(packet == message);

        legacy::aes_cfb128 stream_writer(direction::encrypt, key, iv);
        legacy::aes_cfb128 stream_reader(direction::decrypt, key, iv);
        packet = message;
        const auto span = std::span(packet);
        stream_writer.update(span.first(7));
        stream_writer.update({});
        stream_writer.update(span.subspan(7, 30));
        stream_writer.update(span.subspan(37));
        CHECK(packet == cfb_expected);
        stream_reader.update(span.first(19));
        stream_reader.update(span.subspan(19, 1));
        stream_reader.update(span.subspan(20));
        CHECK(packet == message);
    }
    const auto cbc192_key = hex("8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b");
    auto cbc192 = message;
    aes_cbc(direction::encrypt, cbc192_key).crypt(iv, cbc192);
    CHECK(
        cbc192
        == hex(
            "4f021db243bc633d7178183a9fa071e8b4d9ada9ad7dedf4e5e738763f69145a"
            "571b242012fb7ae07fa9baac3df102e008b0e27988598881d920a9e64f5615cd"
        )
    );
    aes_cbc(direction::decrypt, cbc192_key).crypt(iv, cbc192);
    CHECK(cbc192 == message);
    CHECK_THROWS_AS(legacy::aes_cfb128(direction::encrypt, key192, iv), std::invalid_argument);
    CHECK_THROWS_AS(aes_block(direction::encrypt, {}), std::invalid_argument);
    CHECK_THROWS_AS(aes_cbc(direction::encrypt, {}), std::invalid_argument);
    CHECK_THROWS_AS(legacy::aes_cfb128(direction::encrypt, {}, iv), std::invalid_argument);
}

TEST_CASE("ESP-style HMAC gates CBC decryption and uses the negotiated tag length")
{
    const buffer key(16, std::byte{1}), mac_key(32, std::byte{2}), message(16, std::byte{3});
    const std::array<std::byte, 16> iv{};
    aes_cbc writer(direction::encrypt, key);
    aes_cbc reader(direction::decrypt, key);
    auto payload = message;
    writer.crypt(iv, payload);
    buffer authenticated(iv.begin(), iv.end());
    authenticated.insert(authenticated.end(), payload.begin(), payload.end());
    for (const auto algorithm : {hash::sha256, hash::sha384, hash::sha512})
    {
        const auto tag_length = hash_size(algorithm) / 2;
        const auto full = hmac(algorithm, mac_key, authenticated);
        const auto tag = bytes(full).first(tag_length);
        CHECK_FALSE(verify_hmac(algorithm, mac_key, authenticated, tag.first(1), tag_length));
        CHECK_FALSE(verify_hmac(algorithm, mac_key, authenticated, {}, 0));
        auto modified = authenticated;
        modified.front() ^= std::byte{1};
        CHECK_FALSE(verify_hmac(algorithm, mac_key, modified, tag, tag_length));
        modified = authenticated;
        modified.back() ^= std::byte{1};
        CHECK_FALSE(verify_hmac(algorithm, mac_key, modified, tag, tag_length));
        auto decrypted = payload;
        REQUIRE(verify_hmac(algorithm, mac_key, authenticated, tag, tag_length));
        reader.crypt(iv, decrypted);
        CHECK(decrypted == message);
    }
    const auto full_sha1 = legacy::hmac_sha1(mac_key, authenticated);
    const auto sha1_tag = bytes(full_sha1).first(12);
    CHECK(legacy::verify_hmac_sha1(mac_key, authenticated, sha1_tag, 12));
    CHECK_FALSE(legacy::verify_hmac_sha1(mac_key, authenticated, sha1_tag, 13));
    authenticated.back() ^= std::byte{1};
    CHECK_FALSE(legacy::verify_hmac_sha1(mac_key, authenticated, sha1_tag, 12));
}

TEST_CASE("Wycheproof raw AES CBC and XChaCha20-Poly1305, including the XChaCha draft vector")
{
    std::ifstream cases(pace::test::test_root() / "crypto" / "proxy_cipher_vectors.txt");
    REQUIRE(cases.good());
    std::string line;
    std::size_t cbc_count{}, xchacha_count{};
    while (std::getline(cases, line))
    {
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        std::istringstream row(line);
        std::string kind, id, verdict;
        REQUIRE(static_cast<bool>(row >> kind >> id >> verdict));
        CAPTURE(kind);
        CAPTURE(id);
        const auto read = [&]
        {
            std::string field;
            REQUIRE(static_cast<bool>(row >> field));
            return field == "-" ? buffer{} : hex(field);
        };
        const auto key = read();
        const auto iv = read();
        if (kind == "cbc")
        {
            REQUIRE(iv.size() == 16);
            auto plaintext = read();
            auto ciphertext = read();
            const auto padding = 16 - plaintext.size() % 16;
            plaintext.insert(plaintext.end(), padding, static_cast<std::byte>(padding));
            auto encrypted = plaintext;
            aes_cbc(direction::encrypt, key).crypt(bytes(iv).first<16>(), encrypted);
            CHECK(encrypted == ciphertext);
            aes_cbc(direction::decrypt, key).crypt(bytes(iv).first<16>(), ciphertext);
            CHECK(ciphertext == plaintext);
            ++cbc_count;
        }
        else
        {
            REQUIRE(kind == "xchacha");
            REQUIRE(iv.size() == 24);
            REQUIRE(key.size() == 32);
            const auto aad = read();
            const auto plaintext = read();
            auto packet = read();
            const auto tag = read();
            REQUIRE(tag.size() == 16);
            packet.insert(packet.end(), tag.begin(), tag.end());
            const auto nonce = bytes(iv).first<24>();
            xchacha20_poly1305 reader(direction::decrypt, bytes(key).first<32>());
            if (verdict == "valid")
            {
                auto encrypted = plaintext;
                encrypted.resize(encrypted.size() + tag.size());
                xchacha20_poly1305 writer(direction::encrypt, bytes(key).first<32>());
                writer.seal(nonce, aad, encrypted);
                CHECK(encrypted == packet);
                REQUIRE(reader.open(nonce, aad, packet));
                CHECK(std::ranges::equal(bytes(packet).first(plaintext.size()), plaintext));
            }
            else
            {
                CHECK_FALSE(reader.open(nonce, aad, packet));
                CHECK(std::ranges::all_of(packet, [](auto byte) { return byte == std::byte{0}; }));
            }
            ++xchacha_count;
        }
    }
    CHECK(cbc_count == 48);
    CHECK(xchacha_count > 300);

    const std::array<std::byte, 32> key{};
    const std::array<std::byte, 24> nonce{};
    buffer packet(15);
    xchacha20_poly1305 writer(direction::encrypt, key);
    xchacha20_poly1305 reader(direction::decrypt, key);
    CHECK_FALSE(reader.open(nonce, {}, packet));
    CHECK_THROWS_AS(writer.seal(nonce, {}, packet), std::invalid_argument);
    CHECK_THROWS_AS(reader.seal(nonce, {}, packet), std::logic_error);
    CHECK_THROWS_AS(static_cast<void>(writer.open(nonce, {}, packet)), std::logic_error);
}

TEST_CASE("XChaCha verifies the next nonce after an authentication failure")
{
    std::array<std::byte, 32> key{};
    std::array<std::byte, 24> first_nonce{};
    key.front() = std::byte{18};
    auto second_nonce = first_nonce;
    second_nonce.front() = std::byte{1}; // Change the HChaCha20 input while keeping the IETF nonce suffix.
    const auto aad = as_bytes("header");
    const auto plaintext = sequence(67);
    auto packet = plaintext;
    packet.resize(packet.size() + 16);
    xchacha20_poly1305 writer(direction::encrypt, key);
    xchacha20_poly1305 reader(direction::decrypt, key);
    writer.seal(first_nonce, aad, packet);
    auto second = plaintext;
    second.resize(second.size() + 16);
    writer.seal(second_nonce, aad, second);
    CHECK(second != packet);
    packet.back() ^= std::byte{1};
    CHECK_FALSE(reader.open(first_nonce, aad, packet));
    CHECK(std::ranges::all_of(packet, [](auto byte) { return byte == std::byte{0}; }));
    REQUIRE(reader.open(second_nonce, aad, second));
    CHECK(std::ranges::equal(bytes(second).first(plaintext.size()), plaintext));
}

TEST_CASE("RFC 8032 Ed25519 seed, public key and detached signature")
{
    const auto seed = hex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
    const auto public_key = ed25519_public(bytes(seed).first<32>());
    CHECK(std::ranges::equal(public_key, hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")));
    const auto proof = ed25519_sign(bytes(seed).first<32>(), {});
    CHECK(
        std::ranges::equal(
            proof,
            hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")
        )
    );
    CHECK(ed25519_verify(public_key, {}, proof));
    CHECK_FALSE(ed25519_verify(public_key, as_bytes("changed"), proof));
    CHECK_FALSE(ed25519_verify(public_key, {}, bytes(proof).first(63)));

    const auto other_seed = hex("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb");
    const auto message = hex("72");
    const auto other_key = ed25519_public(bytes(other_seed).first<32>());
    const auto other_proof = ed25519_sign(bytes(other_seed).first<32>(), message);
    CHECK(std::ranges::equal(other_key, hex("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c")));
    CHECK(
        std::ranges::equal(
            other_proof,
            hex("92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
                "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00")
        )
    );
    CHECK(ed25519_verify(other_key, message, other_proof));
    // Encodings of y = p, y = p + 1, and x = 0 with a negative sign bit.
    for (const auto encoded :
         {"edffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
          "eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f",
          "0100000000000000000000000000000000000000000000000000000000000080"})
    {
        CHECK_FALSE(ed25519_verify(bytes(hex(encoded)).first<32>(), {}, proof));
    }
}

TEST_CASE("ML-DSA-65 signing capability matches the public provider interface")
{
    const auto prior_error = ERR_peek_error();
    CHECK(supports_mldsa65_signing(mldsa_signing::hedged));
    CHECK_FALSE(supports_mldsa65_signing(static_cast<mldsa_signing>(42)));
#ifdef OPENSSL_IS_AWSLC
    CHECK(provider_name() == "aws-lc");
#else
    CHECK(provider_name().starts_with("openssl"));
#endif
#if defined(OPENSSL_IS_AWSLC) && !defined(PACE_MLDSA_BOTAN)
    CHECK_FALSE(supports_mldsa65_signing(mldsa_signing::deterministic));
#else
    CHECK(supports_mldsa65_signing(mldsa_signing::deterministic));
#endif
    CHECK(ERR_peek_error() == prior_error);
}

bool mldsa_unsupported(std::span<const std::byte, 32> seed, std::span<const std::byte> context)
{
    try
    {
        (void)mldsa65_sign(seed, {}, context, mldsa_signing::deterministic);
    }
    catch (const std::system_error& error)
    {
        return error.code() == std::errc::operation_not_supported;
    }
    return false;
}

TEST_CASE("ML-DSA-65 keys, deterministic signatures and contexts match Go's crypto/mldsa")
{
    // Expected values from Go 1.27 crypto/mldsa: NewPrivateKey(MLDSA65(), seed), PublicKey().Bytes() and
    // SignDeterministic(message, &Options{Context: ...}), compared through their SHA-256. AWS-LC without
    // the optional Botan signer uses hedged signatures here.
    buffer seed(32);
    buffer message(64);
    for (std::size_t i = 0; i < seed.size(); ++i)
    {
        seed[i] = static_cast<std::byte>(i);
    }
    for (std::size_t i = 0; i < message.size(); ++i)
    {
        message[i] = static_cast<std::byte>(0xa0 + i);
    }
    const auto key = bytes(seed).first<32>();
    const auto context = as_bytes("PACE ML-DSA test");
    ERR_clear_error();
    const auto public_key = mldsa65_public(key);
    REQUIRE(public_key.size() == 1952);
    CHECK(digest(hash::sha256, public_key) == hex("d666806e11cee19a7c989f7445f90dd419cf4d2d51db8c0fdb4c0f0a542238c9"));
#if defined(OPENSSL_IS_AWSLC) && !defined(PACE_MLDSA_BOTAN)
    CHECK(mldsa_unsupported(key, {}));
    CHECK(mldsa_unsupported(key, context));
    CHECK(ERR_peek_error() == 0);
    constexpr auto mode = mldsa_signing::hedged;
#else
    constexpr auto mode = mldsa_signing::deterministic;
#endif
    const auto plain = mldsa65_sign(key, message, {}, mode);
    REQUIRE(plain.size() == 3309);
    const auto bound = mldsa65_sign(key, message, context, mode);
    REQUIRE(bound.size() == 3309);
#if !defined(OPENSSL_IS_AWSLC) || defined(PACE_MLDSA_BOTAN)
    CHECK(digest(hash::sha256, plain) == hex("12485c99767f65f94065201bc5f553fbd3793cd0cfdfaa8781805a9054c4bc19"));
    CHECK(digest(hash::sha256, bound) == hex("6a319974970ff498f840ee7447be3b788f5d664afbaf3089967937e6b72bc029"));
    CHECK(mldsa65_sign(key, message, {}, mode) == plain);
    CHECK_FALSE(mldsa_unsupported(key, context));
#endif

    CHECK(mldsa65_verify(public_key, message, plain));
    CHECK(mldsa65_verify(public_key, message, plain, {}));
    CHECK(mldsa65_verify(public_key, message, bound, context));
    // A context is part of what is signed.
    CHECK_FALSE(mldsa65_verify(public_key, message, plain, context));
    CHECK_FALSE(mldsa65_verify(public_key, message, bound));
    CHECK_FALSE(mldsa65_verify(public_key, message, bound, context.first(context.size() - 1)));

    auto changed = message;
    changed.back() ^= std::byte{1};
    CHECK_FALSE(mldsa65_verify(public_key, changed, plain));
    CHECK_FALSE(mldsa65_verify(public_key, {}, plain));
    auto forged = plain;
    forged[100] ^= std::byte{0x10};
    CHECK_FALSE(mldsa65_verify(public_key, message, forged));
    auto other_seed = seed;
    other_seed[0] ^= std::byte{1};
    const auto other_key = mldsa65_public(bytes(other_seed).first<32>());
    CHECK(other_key != public_key);
    CHECK_FALSE(mldsa65_verify(other_key, message, plain));
    CHECK(mldsa65_verify(other_key, message, mldsa65_sign(bytes(other_seed).first<32>(), message, {}, mode)));

    // Malformed sizes are rejected, not thrown.
    CHECK_FALSE(mldsa65_verify(bytes(public_key).first(1951), message, plain));
    auto long_key = public_key;
    long_key.push_back(std::byte{0});
    CHECK_FALSE(mldsa65_verify(long_key, message, plain));
    CHECK_FALSE(mldsa65_verify({}, message, plain));
    CHECK_FALSE(mldsa65_verify(public_key, message, bytes(plain).first(3308)));
    auto long_signature = plain;
    long_signature.push_back(std::byte{0});
    CHECK_FALSE(mldsa65_verify(public_key, message, long_signature));
    CHECK_FALSE(mldsa65_verify(public_key, message, {}));

    // Contexts up to 255 bytes; a longer one is an error when signing and a failure when verifying.
    const buffer longest(255, std::byte{0x5a});
    const auto longest_signature = mldsa65_sign(key, {}, longest, mode);
    CHECK(mldsa65_verify(public_key, {}, longest_signature, longest));
    CHECK_FALSE(mldsa65_verify(public_key, {}, longest_signature, bytes(longest).first(254)));
    const buffer too_long(256, std::byte{0x5a});
    CHECK_THROWS_AS((void)mldsa65_sign(key, message, too_long), std::length_error);
    CHECK_THROWS_AS((void)mldsa65_sign(key, message, too_long, mldsa_signing::deterministic), std::length_error);
    CHECK_FALSE(mldsa65_verify(public_key, {}, longest_signature, too_long));
    // The failures above leave nothing in the provider's error queue for later operations.
    CHECK(ERR_peek_error() == 0);
    CHECK(mldsa65_verify(public_key, message, plain));
}

TEST_CASE("ML-DSA-65 signs hedged by default")
{
    buffer seed(32, std::byte{0x42});
    const auto key = bytes(seed).first<32>();
    const auto message = as_bytes("hedged message");
    const auto context = as_bytes("PACE ML-DSA test");
    const auto public_key = mldsa65_public(key);
    ERR_clear_error();

    const auto first = mldsa65_sign(key, message);
    const auto second = mldsa65_sign(key, message, {}, mldsa_signing::hedged);
    REQUIRE(first.size() == 3309);
    REQUIRE(second.size() == 3309);
    CHECK(mldsa65_verify(public_key, message, first));
    CHECK(mldsa65_verify(public_key, message, second));
    // Fresh randomness in every signature: two of the same message differ.
    CHECK(first != second);
    CHECK_FALSE(mldsa65_verify(public_key, message, first, context));

    const auto bound = mldsa65_sign(key, message, context);
    const auto bound_again = mldsa65_sign(key, message, context);
    CHECK(bound != bound_again);
    CHECK(mldsa65_verify(public_key, message, bound, context));
    CHECK(mldsa65_verify(public_key, message, bound_again, context));
    CHECK_FALSE(mldsa65_verify(public_key, message, bound));
    CHECK(mldsa65_verify(public_key, {}, mldsa65_sign(key, {}), {}));
    const buffer longest(255, std::byte{0x5a});
    CHECK(mldsa65_verify(public_key, message, mldsa65_sign(key, message, longest), longest));

#if defined(OPENSSL_IS_AWSLC) && !defined(PACE_MLDSA_BOTAN)
    CHECK(mldsa_unsupported(key, context));
#else
    const auto deterministic = mldsa65_sign(key, message, {}, mldsa_signing::deterministic);
    CHECK(mldsa65_sign(key, message, {}, mldsa_signing::deterministic) == deterministic);
    CHECK(first != deterministic);
    CHECK(second != deterministic);
#endif
    CHECK_THROWS_AS((void)mldsa65_sign(key, message, {}, static_cast<mldsa_signing>(2)), std::invalid_argument);
    CHECK(ERR_peek_error() == 0);
}

TEST_CASE("NIST ACVP ML-DSA-65 key generation and deterministic signatures")
{
    std::ifstream cases(pace::test::test_root() / "crypto" / "acvp_mldsa65_vectors.txt");
    REQUIRE(cases.good());
    std::map<std::string, unsigned> counts;
    std::string line;
    while (std::getline(cases, line))
    {
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        std::istringstream row(line);
        std::string kind, id;
        REQUIRE(static_cast<bool>(row >> kind >> id));
        INFO(kind << " tcId " << id);
        auto field = [&]
        {
            std::string value;
            REQUIRE(static_cast<bool>(row >> value));
            return value == "-" ? buffer{} : hex(value);
        };
        if (kind == "keygen")
        {
            const auto seed = field();
            const auto public_hash = field();
            REQUIRE(seed.size() == 32);
            CHECK(digest(hash::sha256, mldsa65_public(bytes(seed).first<32>())) == public_hash);
        }
        else
        {
            REQUIRE(kind == "verify");
            const auto public_key = field();
            const auto message = field();
            const auto context = field();
            const auto signature = field();
            CHECK(mldsa65_verify(public_key, message, signature, context));
            CHECK_FALSE(mldsa65_verify(public_key, message, signature, as_bytes("other")));
            auto changed = signature;
            changed[changed.size() / 2] ^= std::byte{1};
            CHECK_FALSE(mldsa65_verify(public_key, message, changed, context));
        }
        ++counts[kind];
    }
    CHECK(counts["keygen"] == 25);
    CHECK(counts["verify"] == 4);
}

#if !defined(OPENSSL_IS_AWSLC) && !defined(OPENSSL_NO_SECURE_MEMORY)
TEST_CASE("MODP keeps its private exponent in the OpenSSL secure heap")
{
    // Initialize the cached group parameters before enabling the temporary secure heap.
    CHECK(ike_key_exchange(ike_group::modp2048).offer().size() == 256);
    REQUIRE(CRYPTO_secure_malloc_init(16384, 32) != 0);
    const auto before = CRYPTO_secure_used();
    {
        ike_key_exchange exchange(ike_group::modp2048);
        CHECK(CRYPTO_secure_used() > before);
        CHECK(exchange.offer().size() == 256);
    }
    CHECK(CRYPTO_secure_used() == before);
    CHECK(CRYPTO_secure_malloc_done() == 1);
}
#endif

TEST_CASE("IKE key exchanges use fixed-width MODP and ECP encodings")
{
    for (const auto [curve, offer_size, secret_size] :
         {std::tuple{ike_group::modp2048, 256U, 256U},
          std::tuple{ike_group::ecp256, 64U, 32U},
          std::tuple{ike_group::ecp384, 96U, 48U}})
    {
        ike_key_exchange alice(curve);
        ike_key_exchange bob(curve);
        const auto share = alice.offer();
        REQUIRE(share.size() == offer_size);
        CHECK(alice.offer() == share);
        CHECK(bob.offer().size() == offer_size);
        const auto shared = alice.finish(bob.offer());
        CHECK(shared.size() == secret_size);
        CHECK(shared == bob.finish(share));
        CHECK_THROWS((void)alice.finish(bytes(share).subspan(1)));
        CHECK_THROWS((void)alice.finish(buffer(offer_size)));
    }
    CHECK_THROWS_AS(ike_key_exchange(static_cast<ike_group>(0)), std::invalid_argument);

    // RFC 5903, sections 8.1 and 8.2. The shared value is the X coordinate alone.
    CHECK(
        std::ranges::equal(
            ike_vectors::ecp(
                ike_group::ecp256,
                hex("c88f01f510d9ac3f70a292daa2316de544e9aab8afe84049c62a9c57862d1433"),
                hex("d12dfb5289c8d4f81208b70270398c342296970a0bccb74c736fc7554494bf63"
                    "56fbf3ca366cc23e8157854c13c58d6aac23f046ada30f8353e74f33039872ab")
            ),
            hex("d6840f6b42f6edafd13116e0e12565202fef8e9ece7dce03812464d04b9442de")
        )
    );
    CHECK(
        std::ranges::equal(
            ike_vectors::ecp(
                ike_group::ecp384,
                hex("099f3c7034d4a2c699884d73a375a67f7624ef7c6b3c0f160647b67414dce655e35b538041e649ee3faef896783ab194"),
                hex("e558dbef53eecde3d3fccfc1aea08a89a987475d12fd950d83cfa41732bc509d0d1ac43a0336def96fda41d0774a3571"
                    "dcfbec7aacf3196472169e838430367f66eebe3c6e70c416dd5f0c68759dd1fff83fa40142209dff5eaad96db9e6386c")
            ),
            hex("11187331c279962d93d604243fd592cb9d0a926f422e47187521287e7156c5c4d603135569b9e9d09cf5d4a270f59746")
        )
    );
}

TEST_CASE("RFC 3526 group 14 fixed exponents and peer subgroup validation")
{
    // Fixed exponent and peer values independently computed as pow(2, exponent, p).
    const auto scalar = hex("6a29af42b4ae25a093cc33886c2dda9d5084e63493a62301bce002597e07d15c");
    const auto peer =
        hex("2d0332510ae5e521c358649079d2900934b9dfc143d853673680dd2cbefca2ab888e8b3dc3528aa778adfd59974eb5f8"
            "e222f44f200be68fc7ce3273b1326ee22a03496cba583d0d147b474f657c489c03244cd8647d6a1c44bfc251335023ce"
            "bf1a89bd5352e7c1f2854497651f99b99ef4b077c3c9aca6e4bb9aa99be1563e590eb27945c84114c0cdcf936a1b302c"
            "379a5064852a5f32b5514cccf9c0cca46d66711e4755c96e2a3541a34556ab3779feb6bd73c4bf21a25cddeba596ce6b"
            "8b62c2482dceeb4e1a03c8b4ad7f38ec54aa2a92fea7fb6764fd0d70c5242427a01f3b00df344bfc3e44789ede56d818"
            "8b783b86d1a9e829fa19d60de5fccd13");
    const auto expected_public =
        hex("e1604986bc9fb33c4321c600c7d1d796af9ea1b9cfa772cca8bae8ae0447b74a3e99ba5959ee044643d3f1df667cc0b5"
            "5680ad72f585e0c3fab273c77fc7fa6f9a09b9e225fb4f10fd03b02718d5d9599a017b04dac1adf870e85f92cd3bae75"
            "be382053aa2358b3e17ddd33e29e7d6e3941f507926ea4b6c60beb6cc5799ca50bc3ecbcb6199977b4ae9e2463b5d17c"
            "9dd4fac1251333e954611c3ae9a936554e736997ba12f541b09286b3ded86d3f48bc9a81ae73428a8c6283901bfaa3d5"
            "a9ae19ac976560bdf7a61820874c3ad3ec9070911324525627449a11b469e0be0497fbcd4aa35f907915809058361188"
            "b5844163b764ff0b6c3103ae7570d8de");
    const auto expected_secret =
        hex("a99e90887f7d0466a3f05f0cdf97ea9d4e4731af9933b29295a4256861a7ce156f232f421960b70e1ec38bcbad12f433"
            "5b105e4a053462fff5ebea146f58adc516270afb8b53ed46c6f90151d1e0628375ecefc8372ec9ef875f6f9b059652d3"
            "fa2a4c7693818be321588bf864899319b37bc4b282514b247c7728bd5b1cc4c2930cdbfaa7db453724a3a541d7d74c22"
            "7d1f69763521560c4ee9a279bb9d535313f8fa6b1e3aa5eea497f4cc28def867caf78955cb9997a0da0ffac1416f5114"
            "c519976a59875667ef18b09255446021e7b39217232d575f53cd8fd0dfc9173b69e99d6f5b5d82ede7d50c6a353d0789"
            "df521a51743d19f5d3350c4066de04e9");
    const auto result = ike_vectors::modp2048(scalar, peer);
    CHECK(result.share == expected_public);
    CHECK(std::ranges::equal(result.secret, expected_secret));

    buffer element(256);
    element.back() = std::byte{4};
    auto zero_padded_public = buffer(256);
    zero_padded_public.back() = std::byte{4};
    auto zero_padded_shared = buffer(256);
    zero_padded_shared.back() = std::byte{16};
    const auto padded = ike_vectors::modp2048(hex("02"), element);
    CHECK(padded.share == zero_padded_public);
    CHECK(std::ranges::equal(padded.secret, zero_padded_shared));

    element.back() = std::byte{1};
    CHECK_THROWS(ike_vectors::modp2048(scalar, element));
    element.back() = std::byte{11}; // In the valid numeric range, outside the order-q subgroup.
    CHECK_THROWS(ike_vectors::modp2048(scalar, element));
}

TEST_CASE("The wireguard-go reference handshake reproduces transcript, MACs and transport keys")
{
    std::ifstream fixture(pace::test::test_root() / "crypto" / "wireguard_handshake.txt");
    REQUIRE(fixture.good());
    std::map<std::string, buffer> expected;
    std::string line;
    while (std::getline(fixture, line))
    {
        if (line.empty() || line.starts_with('#'))
        {
            continue;
        }
        std::istringstream row(line);
        std::string name, value;
        REQUIRE(static_cast<bool>(row >> name >> value));
        expected.emplace(name, hex(value));
    }
    constexpr auto algorithm = hash::blake2s_256;
    const auto si = bytes(expected.at("si")).first<32>();
    const auto sr = bytes(expected.at("sr")).first<32>();
    const auto ei = bytes(expected.at("ei")).first<32>();
    const auto er = bytes(expected.at("er")).first<32>();
    const auto public_si = x25519_public(si);
    const auto public_sr = x25519_public(sr);
    const auto public_ei = x25519_public(ei);
    const auto public_er = x25519_public(er);

    auto chain = digest(algorithm, as_bytes("Noise_IKpsk2_25519_ChaChaPoly_BLAKE2s"));
    CHECK(chain == expected.at("initial-chain"));
    auto transcript = chain;
    const auto mix_hash = [&](bytes input)
    {
        hash_context context(algorithm);
        context.update(transcript);
        context.update(input);
        transcript = context.finish();
    };
    const auto derive = [&](bytes input, std::size_t count)
    {
        auto keys = hkdf_expand(algorithm, hkdf_extract(algorithm, chain, input), {}, count * 32);
        chain.assign(keys.begin(), keys.begin() + 32);
        return keys;
    };
    const auto seal = [](bytes key, bytes aad, bytes plaintext)
    {
        const std::array<std::byte, 12> nonce{};
        buffer packet(plaintext.begin(), plaintext.end());
        packet.resize(packet.size() + 16);
        aead(cipher::chacha20_poly1305, direction::encrypt, key).seal(nonce, aad, packet);
        return packet;
    };
    const auto check_mac = [](bytes packet, bytes identity)
    {
        hash_context context(algorithm);
        context.update(as_bytes("mac1----"));
        context.update(identity);
        CHECK(
            verify_blake2s_mac_128(context.finish(), packet.first(packet.size() - 32), packet.last<32>().first<16>())
        );
    };

    mix_hash(as_bytes("WireGuard v1 zx2c4 Jason@zx2c4.com"));
    CHECK(transcript == expected.at("initial-hash"));
    mix_hash(public_sr);
    mix_hash(public_ei);
    derive(public_ei, 1);
    const auto init = bytes(expected.at("init"));
    REQUIRE(init.size() == 148);
    CHECK(std::ranges::equal(public_ei, init.subspan(8, 32)));
    auto keys = derive(x25519_shared(ei, public_sr), 2);
    const auto encrypted_static = seal(bytes(keys).last<32>(), transcript, public_si);
    CHECK(std::ranges::equal(encrypted_static, init.subspan(40, 48)));
    mix_hash(encrypted_static);
    keys = derive(x25519_shared(si, public_sr), 2);
    const auto timestamp = seal(bytes(keys).last<32>(), transcript, hex("400000006285a1c200010203"));
    CHECK(std::ranges::equal(timestamp, init.subspan(88, 28)));
    mix_hash(timestamp);
    CHECK(transcript == expected.at("init-hash"));
    CHECK(chain == expected.at("init-chain"));
    check_mac(init, public_sr);

    const auto response = bytes(expected.at("response"));
    REQUIRE(response.size() == 92);
    CHECK(std::ranges::equal(public_er, response.subspan(12, 32)));
    mix_hash(public_er);
    derive(public_er, 1);
    derive(x25519_shared(er, public_ei), 1);
    derive(x25519_shared(er, public_si), 1);
    keys = derive(buffer(32), 3); // Default preshared key in the reference test.
    mix_hash(bytes(keys).subspan(32, 32));
    const auto confirmation = seal(bytes(keys).last<32>(), transcript, {});
    CHECK(std::ranges::equal(confirmation, response.subspan(44, 16)));
    mix_hash(confirmation);
    CHECK(transcript == expected.at("response-hash"));
    CHECK(chain == expected.at("response-chain"));
    check_mac(response, public_si);

    keys = derive({}, 2);
    CHECK(seal(bytes(keys).first<32>(), {}, as_bytes("wireguard test message 2")) == expected.at("initiator-packet"));
    CHECK(seal(bytes(keys).last<32>(), {}, as_bytes("wireguard test message 1")) == expected.at("responder-packet"));
}
} // namespace
