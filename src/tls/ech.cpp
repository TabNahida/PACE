#include <pace/crypto/key_exchange.hpp>
#include "crypto/bytes.hpp"
#include "tls/ech_client.hpp"
#include "tls/wire.hpp"

#include <algorithm>
#include <bitset>
#include <utility>

namespace pace::tls
{
namespace
{
using namespace crypto;
using crypto::detail::buffer;
using crypto::detail::buffer_of;
using crypto::detail::bytes;
using namespace wire;
constexpr std::uint16_t ech_type = 0xfe0d;
constexpr std::uint16_t outer_extensions = 0xfd00;

bool public_name_ok(std::string_view name)
{
    if (name.empty() || name.size() > 253)
    {
        return false;
    }
    for (;;)
    {
        auto dot = name.find('.');
        auto label = name.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-'
            || label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-")
                   != std::string_view::npos)
        {
            return false;
        }
        if (dot == std::string_view::npos)
        {
            return label.find_first_not_of("0123456789") != std::string_view::npos
                   && ((!label.starts_with("0x") && !label.starts_with("0X"))
                       || label.substr(2).find_first_not_of("0123456789abcdefABCDEF") != std::string_view::npos);
        }
        name.remove_prefix(dot + 1);
    }
}

buffer hpke_info(bytes config)
{
    auto info = buffer_of('t', 'l', 's', ' ', 'e', 'c', 'h', 0);
    append(info, config);
    return info;
}

std::uint16_t aead_id(cipher algorithm)
{
    return algorithm == cipher::aes_128_gcm ? 1 : 3;
}

struct hello
{
    bytes legacy, sid, ciphers, compression, padding;
    std::vector<std::pair<std::uint16_t, bytes>> exts;

    explicit hello(bytes body, bool padded = false)
    {
        reader r(body);
        legacy = r.take(34);
        sid = r.vector(1);
        ciphers = r.vector(2);
        compression = r.vector(1);
        reader all(r.vector(2));
        std::bitset<65536> seen;
        while (!all.empty())
        {
            auto type = static_cast<std::uint16_t>(all.integer(2));
            if (seen.test(type))
            {
                reject("duplicate ClientHello extension");
            }
            seen.set(type);
            exts.emplace_back(type, all.vector(2));
        }
        if (padded)
        {
            padding = r.take(r.remaining());
            if (!sid.empty() || !std::ranges::all_of(padding, [](auto c) { return c == std::byte{0}; }))
            {
                // RFC 9849 section 5.1.
                reject("invalid encoded ClientHelloInner", alert_description::illegal_parameter);
            }
        }
        r.end();
    }

    bytes get(std::uint16_t id) const
    {
        auto it = std::ranges::find_if(exts, [id](const auto& e) { return e.first == id; });
        return it == exts.end() ? bytes{} : it->second;
    }

    buffer encode(bytes session, bytes extensions) const
    {
        buffer body;
        append(body, legacy);
        vector(body, 1, session);
        vector(body, 2, ciphers);
        vector(body, 1, compression);
        vector(body, 2, extensions);
        return body;
    }
};

buffer reconstruct(bytes decrypted, const hello& outer)
{
    hello inner(decrypted, true);
    auto tag = inner.get(ech_type);
    if (tag.size() != 1 || tag[0] != std::byte{1})
    {
        // RFC 9849 section 7.1.
        reject("missing inner ECH extension", alert_description::illegal_parameter);
    }
    buffer result;
    std::bitset<65536> seen;
    auto put = [&](std::uint16_t id, bytes value)
    {
        if (seen.test(id))
        {
            reject("duplicate reconstructed inner extension", alert_description::illegal_parameter);
        }
        seen.set(id);
        extension(result, id, value);
    };
    for (const auto& [id, value] : inner.exts)
    {
        if (id != outer_extensions)
        {
            put(id, value);
            continue;
        }
        reader encoded(value);
        reader refs(encoded.vector(1));
        encoded.end();
        if (refs.empty())
        {
            reject("empty ECH outer extension list");
        }
        auto current = outer.exts.begin();
        while (!refs.empty())
        {
            const auto ref = refs.integer(2);
            if (ref == ech_type || ref == outer_extensions)
            {
                // RFC 9849 section 5.1: these and the next two are illegal_parameter.
                reject("invalid ECH outer extension reference", alert_description::illegal_parameter);
            }
            while (current != outer.exts.end() && current->first != ref)
            {
                ++current;
            }
            if (current == outer.exts.end())
            {
                reject("missing or unordered ECH outer extension", alert_description::illegal_parameter);
            }
            put(current->first, current->second);
            ++current;
        }
    }
    auto body = inner.encode(outer.sid, result);
    hello rebuilt(body);
    if (rebuilt.get(43).empty())
    {
        // RFC 9849 section 7.1: ClientHelloInner offers TLS 1.3, which needs supported_versions.
        reject("ECH requires TLS 1.3", alert_description::illegal_parameter);
    }
    reader versions(rebuilt.get(43));
    reader offered(versions.vector(1));
    versions.end();
    bool tls13 = false;
    while (!offered.empty())
    {
        auto v = offered.integer(2);
        if (v >= 0x0300 && v < 0x0304)
        {
            // RFC 9849 section 7.1.
            reject("legacy TLS version in ECH inner", alert_description::illegal_parameter);
        }
        tls13 |= v == 0x0304;
    }
    if (!tls13)
    {
        reject("ECH requires TLS 1.3", alert_description::illegal_parameter);
    }
    auto message = buffer_of(1);
    vector(message, 3, body);
    return message;
}

buffer outer_value(std::uint8_t id, std::uint16_t aead, bytes enc, bytes payload)
{
    auto value = buffer_of(0, 0, 1);
    integer(value, 2, aead);
    value.push_back(static_cast<std::byte>(id));
    vector(value, 2, enc);
    vector(value, 2, payload);
    return value;
}
} // namespace

std::optional<ech_parameters> select_ech(bytes encoded)
{
    reader input(encoded);
    reader items(input.vector(2));
    input.end();
    if (items.empty())
    {
        reject("empty ECHConfigList");
    }
    std::optional<ech_parameters> selected;
    while (!items.empty())
    {
        auto version = items.integer(2);
        auto body = items.vector(2);
        if (version != ech_type)
        {
            continue;
        }
        reader c(body);
        auto id = static_cast<std::uint8_t>(c.integer(1));
        auto kem = c.integer(2);
        auto pk = c.vector(2);
        reader suites(c.vector(2));
        if (pk.empty() || suites.empty())
        {
            reject("empty ECHConfig key or cipher suites");
        }
        std::optional<cipher> suite;
        while (!suites.empty())
        {
            auto kdf = suites.integer(2);
            auto aead = suites.integer(2);
            if (!suite && kdf == 1 && (aead == 1 || aead == 3))
            {
                suite = aead == 1 ? cipher::aes_128_gcm : cipher::chacha20_poly1305;
            }
        }
        auto max = static_cast<std::uint8_t>(c.integer(1));
        auto name = c.vector(1);
        std::string dns(chars(name));
        bool mandatory = false;
        extensions(c, [&](auto t, bytes) { mandatory |= (t & 0x8000) != 0; });
        if (!selected && kem == 32 && pk.size() == 32 && suite && !mandatory && public_name_ok(dns))
        {
            buffer config;
            extension(config, ech_type, body);
            selected = ech_parameters{id, *suite, copy(pk), std::move(dns), max, hpke_info(config)};
        }
    }
    return selected;
}

ech_key::ech_key(
    std::uint8_t id,
    std::string_view public_name,
    std::uint8_t maximum_name_length,
    std::span<const std::byte, 32> private_key
)
    : id_(id)
{
    if (!public_name_ok(public_name))
    {
        throw std::invalid_argument("invalid ECH public name");
    }
    auto body = buffer_of(id, 0, 32);
    vector(body, 2, x25519_public(private_key));
    vector(body, 2, buffer_of(0, 1, 0, 1, 0, 1, 0, 3));
    body.push_back(static_cast<std::byte>(maximum_name_length));
    vector(body, 1, text(public_name));
    integer(body, 2, 0);
    extension(config_, ech_type, body);
    std::ranges::copy(private_key, private_key_.begin());
}

ech_key::ech_key(bytes encoded, std::span<const std::byte, 32> private_key)
try
{
    buffer list;
    vector(list, 2, encoded);
    auto parameters = select_ech(list);
    if (!parameters || !std::ranges::equal(parameters->key, x25519_public(private_key)))
    {
        throw std::invalid_argument("ECH key and config mismatch");
    }
    reader frame(encoded);
    if (frame.integer(2) != ech_type)
    {
        reject("invalid ECHConfig version");
    }
    reader body(frame.vector(2));
    frame.end();
    id_ = static_cast<std::uint8_t>(body.integer(1));
    body.take(2);
    body.vector(2);
    reader suites(body.vector(2));
    suites_ = 0;
    while (!suites.empty())
    {
        const auto kdf = suites.integer(2);
        const auto aead = suites.integer(2);
        if (kdf == 1 && (aead == 1 || aead == 3))
        {
            suites_ |= 1 << aead;
        }
    }
    config_ = copy(encoded);
    std::ranges::copy(private_key, private_key_.begin());
}
catch (const std::system_error& error)
{
    // The configuration comes from the caller, not from a peer.
    throw std::invalid_argument(error.what());
}

ech_key::~ech_key()
{
    erase(private_key_);
}

bytes ech_key::encoded() const noexcept
{
    return config_;
}

buffer ech_config_list(const ech_keys& keys)
{
    buffer items;
    for (const auto& key : keys)
    {
        if (!key)
        {
            throw std::invalid_argument("missing ECH key");
        }
        append(items, key->encoded());
    }
    if (items.empty())
    {
        throw std::invalid_argument("empty ECH key list");
    }
    buffer result;
    vector(result, 2, items);
    return result;
}

// Random identities, ages and binders with the inner pre_shared_key's shape, so that the outer hello
// does not reveal resumption by its length.
buffer grease_psk(bytes inner)
{
    reader value(inner);
    reader identities(value.vector(2));
    reader binders(value.vector(2));
    value.end();
    buffer fake_identities;
    buffer fake_binders;
    while (!identities.empty())
    {
        buffer identity(identities.vector(2).size());
        random_bytes(identity);
        vector(fake_identities, 2, identity);
        std::array<std::byte, 4> age{};
        random_bytes(age);
        append(fake_identities, age);
        (void)identities.integer(4);
    }
    while (!binders.empty())
    {
        buffer binder(binders.vector(1).size());
        random_bytes(binder);
        vector(fake_binders, 1, binder);
    }
    buffer result;
    vector(result, 2, fake_identities);
    vector(result, 2, fake_binders);
    return result;
}

ech_client::ech_client(ech_parameters config)
    : config_(std::move(config))
    , context_(hpke::sender(config_.suite, config_.key, config_.info))
{
    random_bytes(outer_random_);
}

buffer ech_client::seal(bytes inner_body, std::size_t name_length, const outer_layout& layout)
{
    hello inner(inner_body);
    buffer outer_ext;
    buffer inner_ext;
    // Keep the application protocol and private SNI exclusively in the encrypted hello.
    auto hostname = buffer_of(0);
    vector(hostname, 2, text(config_.name));
    buffer names;
    vector(names, 2, hostname);
    extension(outer_ext, 0, names);
    bytes inner_psk;
    for (const auto& [id, value] : inner.exts)
    {
        extension(inner_ext, id, value);
        // early_data lets a server that rejects ECH and continues with this hello skip the early records
        // (RFC 9849 section 6.1); the PSK modes accompany the GREASE PSK below.
        if (id == 10 || id == 13 || id == 43 || id == 51 || id == 44 || id == 42 || id == 45)
        {
            extension(outer_ext, id, value);
        }
        if (id == 41)
        {
            inner_psk = value;
        }
    }
    buffer padded = inner.encode({}, inner_ext);
    auto extra =
        name_length == 0 ? config_.max_name + 9 : (name_length < config_.max_name ? config_.max_name - name_length : 0);
    padded.resize((padded.size() + extra + 31) / 32 * 32);
    auto enc = context_.encapsulated_key();
    const buffer zeros(padded.size() + 16);
    const auto value = outer_value(config_.id, aead_id(config_.suite), first_ ? bytes(enc) : bytes{}, zeros);
    buffer outer;
    if (layout)
    {
        outer = layout(value, inner_psk);
    }
    else
    {
        extension(outer_ext, ech_type, value);
        if (!inner_psk.empty())
        {
            // pre_shared_key stays last. Real identities never leave the encrypted hello (section 6.1.2).
            extension(outer_ext, 41, grease_psk(inner_psk));
        }
        outer = inner.encode(inner.sid, outer_ext);
    }
    std::ranges::copy(outer_random_, outer.begin() + 2);
    std::size_t payload = 0;
    {
        const hello parsed(outer);
        const auto carried = parsed.get(ech_type);
        if (!std::ranges::equal(carried, value) || !std::ranges::equal(parsed.sid, inner.sid))
        {
            throw std::logic_error("ClientHelloOuter layout changed the ECH extension");
        }
        payload = static_cast<std::size_t>(carried.data() - outer.data()) + carried.size() - zeros.size();
    }
    auto ct = context_.seal(outer, padded);
    std::ranges::copy(ct, outer.begin() + static_cast<std::ptrdiff_t>(payload));
    first_ = false;
    return outer;
}

// A rejecting HRR continues with the public ClientHello. Preserve the opaque ECH extension
// from the first flight, and update only the fields permitted by TLS 1.3: the key shares, the cookie and no
// early_data (RFC 8446 section 4.1.2). A template's ClientHello also drops its padding and carries the cookie
// after key_share, as its own second ClientHello does.
buffer retry_outer_hello(bytes first, bytes key_shares, bytes cookie, bool template_layout)
{
    hello outer(first);
    buffer exts;
    auto add_cookie = [&]
    {
        if (!cookie.empty())
        {
            buffer encoded;
            vector(encoded, 2, cookie);
            extension(exts, 44, encoded);
            cookie = {};
        }
    };
    for (const auto& [id, value] : outer.exts)
    {
        if (id == 42 || (template_layout && id == 21))
        {
            continue;
        }
        if (id == 41)
        {
            add_cookie(); // pre_shared_key stays last.
        }
        extension(exts, id, id == 51 ? key_shares : value);
        if (id == 51 && template_layout)
        {
            add_cookie();
        }
    }
    add_cookie();
    return outer.encode(outer.sid, exts);
}

buffer grease_ech(std::uint16_t aead, std::uint8_t config_id, std::size_t payload_size)
{
    key_exchange ephemeral(named_group::x25519);
    buffer payload(payload_size);
    random_bytes(payload);
    return outer_value(config_id, aead, ephemeral.offer(), payload);
}

buffer grease_ech(std::size_t length)
{
    std::array<std::uint8_t, 2> choice{};
    random_bytes(std::as_writable_bytes(std::span(choice)));
    key_exchange ephemeral(named_group::x25519);
    buffer payload((length + 31) / 32 * 32 + 16);
    random_bytes(payload);
    return outer_value(choice[0], choice[1] % 2 == 0 ? 1 : 3, ephemeral.offer(), payload);
}

ech_frontend::ech_frontend(ech_keys keys)
    : keys_(std::move(keys))
{
    for (const auto& key : keys_)
    {
        if (!key)
        {
            throw std::invalid_argument("missing ECH key");
        }
    }
}

std::optional<buffer> ech_frontend::open(bytes client_hello)
{
    if (++count_ > 2)
    {
        reject("unexpected extra ECH ClientHello");
    }
    reader frame(client_hello);
    if (frame.integer(1) != 1)
    {
        reject("expected ECH ClientHello");
    }
    auto body = frame.vector(3);
    frame.end();
    hello outer(body);
    auto value = outer.get(ech_type);
    if (value.empty())
    {
        if (context_)
        {
            // RFC 9849 section 7.1.1.
            reject("missing second ECH extension", alert_description::missing_extension);
        }
        return {};
    }
    reader ext(value);
    if (ext.integer(1) != 0)
    {
        reject("unexpected inner ClientHello on ECH frontend");
    }
    auto kdf = ext.integer(2);
    auto suite = ext.integer(2);
    auto id = ext.integer(1);
    auto enc = ext.vector(2);
    auto ciphertext = ext.vector(2);
    ext.end();
    if (ciphertext.empty())
    {
        reject("empty ECH payload");
    }
    if (count_ == 2 && !context_)
    {
        return {};
    }
    buffer aad = copy(body);
    auto offset = ciphertext.data() - body.data();
    std::fill_n(aad.begin() + offset, ciphertext.size(), std::byte{0});
    if (context_)
    {
        if (!enc.empty() || kdf != 1 || suite != aead_ || id != id_)
        {
            reject("invalid second ECH offer", alert_description::illegal_parameter);
        }
        auto opened = context_->open(aad, ciphertext);
        if (!opened)
        {
            reject("undecryptable second ECH ClientHello", alert_description::decrypt_error);
        }
        return reconstruct(*opened, outer);
    }
    if (kdf != 1 || (suite != 1 && suite != 3) || enc.size() != 32)
    {
        return {};
    }
    for (const auto& key : keys_)
    {
        if (id != key->id_ || !(key->suites_ & (1 << suite)))
        {
            continue;
        }
        buffer plaintext;
        try
        {
            auto hp = hpke::recipient(
                suite == 1 ? cipher::aes_128_gcm : cipher::chacha20_poly1305,
                key->private_key_,
                enc,
                hpke_info(key->encoded())
            );
            auto opened = hp.open(aad, ciphertext);
            if (!opened)
            {
                continue;
            }
            plaintext = std::move(*opened);
            context_.emplace(std::move(hp));
        }
        catch (const std::system_error&)
        {
            continue;
        }
        id_ = static_cast<std::uint8_t>(id);
        aead_ = static_cast<std::uint16_t>(suite);
        return reconstruct(plaintext, outer);
    }
    return {};
}

ech_retry_error::ech_retry_error(buffer retry_configs)
    : std::system_error(std::make_error_code(std::errc::protocol_error), "TLS peer rejected ECH")
    , retry_configs_(std::move(retry_configs))
{
}

const buffer& ech_retry_error::retry_configs() const noexcept
{
    return retry_configs_;
}
} // namespace pace::tls
