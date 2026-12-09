#include <pace/tls/server_hello.hpp>
#include "tls/handshake_fields.hpp"
#include "tls/resumption.hpp"
#include "tls/server_hello_draft.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>

namespace pace::tls
{
namespace
{
using crypto::cipher;
using crypto::named_group;
using wire::buffer;
using wire::bytes;

[[noreturn]] void invalid(const char* reason)
{
    throw std::invalid_argument(reason);
}

std::uint16_t suite_code(cipher c)
{
    switch (c)
    {
        case cipher::aes_128_gcm:
            return 0x1301;
        case cipher::aes_256_gcm:
            return 0x1302;
        case cipher::chacha20_poly1305:
            return 0x1303;
    }
    return 0;
}

// The length of a TLS 1.3 server's key_exchange for a group: an X25519 or uncompressed P-256 or P-384 point, or
// the ML-KEM-768 ciphertext followed by the X25519 point.
std::size_t server_share_size(named_group g)
{
    switch (g)
    {
        case named_group::x25519:
            return 32;
        case named_group::p256:
            return 65;
        case named_group::p384:
            return 97;
        case named_group::x25519_mlkem768:
            return 1088 + 32;
    }
    return 0;
}

constexpr std::array<std::byte, 32> retry_random{std::byte{0xcf}, std::byte{0x21}, std::byte{0xad}, std::byte{0x74},
                                                 std::byte{0xe5}, std::byte{0x9a}, std::byte{0x61}, std::byte{0x11},
                                                 std::byte{0xbe}, std::byte{0x1d}, std::byte{0x8c}, std::byte{0x02},
                                                 std::byte{0x1e}, std::byte{0x65}, std::byte{0xb8}, std::byte{0x91},
                                                 std::byte{0xc2}, std::byte{0xa2}, std::byte{0x11}, std::byte{0x16},
                                                 std::byte{0x7a}, std::byte{0xbb}, std::byte{0x8c}, std::byte{0x5e},
                                                 std::byte{0x07}, std::byte{0x9e}, std::byte{0x09}, std::byte{0xe2},
                                                 std::byte{0xc8}, std::byte{0xa8}, std::byte{0x33}, std::byte{0x9c}};

// The fields of a template ServerHello that PACE checks, and where its key_exchange bytes start.
struct template_fields
{
    std::uint16_t suite = 0;
    std::uint16_t group = 0;
    std::size_t share_offset = 0, share_size = 0;
    bool versions = false, psk = false;
};

template_fields parse_template(bytes message, bytes session_id)
{
    template_fields result;
    wire::reader frame(message);
    if (frame.integer(1) != 2)
    {
        invalid("TLS ServerHello template is not a ServerHello");
    }
    const auto body_size = frame.integer(3);
    if (body_size != frame.remaining())
    {
        invalid("TLS ServerHello template length mismatch");
    }
    wire::reader hello(frame.take(body_size));
    if (hello.integer(2) != 0x0303)
    {
        invalid("TLS ServerHello template has another legacy_version");
    }
    if (wire::equal(hello.take(32), retry_random))
    {
        invalid("TLS ServerHello template is a HelloRetryRequest");
    }
    if (!wire::equal(hello.vector(1), session_id))
    {
        invalid("TLS ServerHello template does not echo the client's legacy_session_id");
    }
    result.suite = static_cast<std::uint16_t>(hello.integer(2));
    if (hello.integer(1) != 0)
    {
        invalid("TLS ServerHello template selects a compression method");
    }
    const auto block_start = message.size() - hello.remaining();
    wire::reader block(hello.vector(2));
    hello.end();
    std::size_t offset = block_start + 2;
    while (!block.empty())
    {
        const auto type = block.integer(2);
        const auto value = block.vector(2);
        const auto value_offset = offset + 4;
        offset = value_offset + value.size();
        wire::reader field(value);
        switch (type)
        {
            case 43:
                if (result.versions)
                {
                    invalid("TLS ServerHello template repeats supported_versions");
                }
                result.versions = true;
                if (field.integer(2) != 0x0304)
                {
                    invalid("TLS ServerHello template does not select TLS 1.3");
                }
                break;
            case 51:
            {
                if (result.share_offset)
                {
                    invalid("TLS ServerHello template repeats key_share");
                }
                result.group = static_cast<std::uint16_t>(field.integer(2));
                result.share_size = field.integer(2);
                result.share_offset = value_offset + 4;
                field.take(result.share_size);
                break;
            }
            case 41:
                if (result.psk)
                {
                    invalid("TLS ServerHello template repeats pre_shared_key");
                }
                result.psk = true;
                if (field.integer(2) != 0)
                {
                    invalid("TLS ServerHello template selects a PSK identity other than the first");
                }
                break;
            default:
                invalid("TLS ServerHello template has an extension PACE cannot honour");
        }
        field.end();
    }
    if (!result.versions)
    {
        invalid("TLS ServerHello template does not select TLS 1.3");
    }
    if (!result.share_offset)
    {
        invalid("TLS ServerHello template has no key_share");
    }
    return result;
}
} // namespace

std::vector<flight_message> detail::server_hello_draft::flight() const
{
    auto result = leading;
    if (!resumed)
    {
        result.push_back({15, verify_size});
    }
    result.push_back({20, 4 + crypto::hash_size(suite_hash(suite))});
    return result;
}

void detail::server_hello_draft::check_layout(const std::vector<flight_record>& records) const
{
    if (records.empty())
    {
        return;
    }
    const auto messages = flight();
    std::size_t next = 0;
    for (const auto& entry : records)
    {
        if (entry.messages == 0)
        {
            invalid("TLS flight record carries no handshake message");
        }
        if (entry.messages > messages.size() - next)
        {
            invalid("TLS flight layout carries more handshake messages than the flight has");
        }
        if (entry.wire_size > max_record_size())
        {
            invalid("TLS flight record exceeds the client's record size limit");
        }
        std::size_t size = server_hello_builder::record_overhead;
        for (std::size_t i = 0; i < entry.messages; ++i)
        {
            size += messages[next + i].size;
        }
        next += entry.messages;
        if (size > (entry.wire_size ? entry.wire_size : max_record_size()))
        {
            invalid("TLS handshake messages do not fit their flight record");
        }
    }
    if (next != messages.size())
    {
        invalid("TLS flight layout carries fewer handshake messages than the flight has");
    }
}

server_hello_builder::server_hello_builder(detail::server_hello_draft& draft) noexcept
    : draft_(&draft)
{
}

std::span<const std::byte> server_hello_builder::message() const noexcept
{
    return draft_->message;
}

bool server_hello_builder::hello_retried() const noexcept
{
    return draft_->retried;
}

bool server_hello_builder::resumed() const noexcept
{
    return draft_->resumed;
}

std::size_t server_hello_builder::max_record_size() const noexcept
{
    return draft_->max_record_size();
}

std::vector<flight_message> server_hello_builder::flight() const
{
    return draft_->flight();
}

void server_hello_builder::use_template(std::span<const std::byte> server_hello)
{
    auto& draft = *draft_;
    template_fields fields;
    try
    {
        fields = parse_template(server_hello, draft.session_id);
    }
    catch (const wire::protocol_error&)
    {
        invalid("malformed TLS ServerHello template");
    }
    const auto suite = std::ranges::find(draft.suites, fields.suite, suite_code);
    if (suite == draft.suites.end() || !wire::contains(draft.offered_suites, fields.suite))
    {
        invalid("TLS ServerHello template selects a cipher suite this server cannot negotiate");
    }
    if ((draft.retried || draft.resumed) && *suite != draft.suite)
    {
        invalid("TLS ServerHello template changes a cipher suite fixed by the retry or the PSK");
    }
    const auto group = static_cast<named_group>(fields.group);
    if (!wire::contains(draft.groups, group) || !draft.client_shares->contains(group))
    {
        invalid("TLS ServerHello template selects a group without a usable client key share");
    }
    if (fields.share_size != server_share_size(group))
    {
        invalid("TLS ServerHello template key share has the wrong length for its group");
    }
    if (fields.psk != draft.resumed)
    {
        invalid(
            draft.resumed ? "TLS ServerHello template does not accept the PSK this server selected"
                          : "TLS ServerHello template accepts a PSK this server did not select"
        );
    }
    // Build everything first and change the draft only with operations that cannot throw.
    std::optional<crypto::exchange_result> agreement;
    if (group != draft.group)
    {
        agreement =
            wire::with_peer_share([&] { return crypto::key_exchange::accept(group, draft.client_shares->at(group)); });
    }
    const auto& share = agreement ? agreement->share : draft.agreement.share;
    if (share.size() != fields.share_size)
    {
        invalid("TLS ServerHello template key share has the wrong length for its group");
    }
    buffer message(server_hello.begin(), server_hello.end());
    std::ranges::copy(share, message.begin() + static_cast<std::ptrdiff_t>(fields.share_offset));
    if (agreement)
    {
        draft.agreement = std::move(*agreement);
        draft.group = group;
    }
    draft.message = std::move(message);
    draft.suite = *suite;
}

void server_hello_builder::force_signature_scheme(crypto::signature_scheme scheme)
{
    if (!wire::contains(detail::tls13_signatures, scheme) || !draft_->identity->supports(scheme))
    {
        invalid("TLS signature scheme unusable for CertificateVerify with these credentials");
    }
    draft_->signature = scheme;
}

void server_hello_builder::set_flight_layout(std::vector<flight_record> layout)
{
    draft_->check_layout(layout);
    draft_->layout = std::move(layout);
}

void server_hello_builder::add_padding_records(
    std::vector<std::size_t> after_finished,
    std::vector<std::size_t> after_client_finished
)
{
    for (const auto* sizes : {&after_finished, &after_client_finished})
    {
        for (auto size : *sizes)
        {
            if (size < record_overhead || size > draft_->max_record_size())
            {
                invalid("TLS padding record size outside the record limits");
            }
        }
    }
    draft_->after_finished = std::move(after_finished);
    draft_->after_client_finished = std::move(after_client_finished);
}
} // namespace pace::tls
