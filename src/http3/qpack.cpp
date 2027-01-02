#include "http3/qpack.hpp"

#include "http/field_compression.hpp"
#include "http/multiplex_fields.hpp"
#include "http/url.hpp"
#include "http3/native.hpp"

#include <algorithm>
#include <array>
#include <ranges>
#include <span>
#include <utility>

namespace pace::http3
{
namespace
{
using http::compression::parse_result;
using http::compression::write_integer;
using http::compression::write_string;
using error_code = qpack::error_code;

using index_type = std::uint64_t;
constexpr index_type max_wire_integer = (index_type{1} << 62) - 1;

struct field_view
{
    std::string_view name;
    std::string_view value;
};

// RFC 9204, Appendix A.
constexpr std::array<field_view, 99> static_table{{
    {":authority", ""},
    {":path", "/"},
    {"age", "0"},
    {"content-disposition", ""},
    {"content-length", "0"},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"referer", ""},
    {"set-cookie", ""},
    {":method", "CONNECT"},
    {":method", "DELETE"},
    {":method", "GET"},
    {":method", "HEAD"},
    {":method", "OPTIONS"},
    {":method", "POST"},
    {":method", "PUT"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "103"},
    {":status", "200"},
    {":status", "304"},
    {":status", "404"},
    {":status", "503"},
    {"accept", "*/*"},
    {"accept", "application/dns-message"},
    {"accept-encoding", "gzip, deflate, br"},
    {"accept-ranges", "bytes"},
    {"access-control-allow-headers", "cache-control"},
    {"access-control-allow-headers", "content-type"},
    {"access-control-allow-origin", "*"},
    {"cache-control", "max-age=0"},
    {"cache-control", "max-age=2592000"},
    {"cache-control", "max-age=604800"},
    {"cache-control", "no-cache"},
    {"cache-control", "no-store"},
    {"cache-control", "public, max-age=31536000"},
    {"content-encoding", "br"},
    {"content-encoding", "gzip"},
    {"content-type", "application/dns-message"},
    {"content-type", "application/javascript"},
    {"content-type", "application/json"},
    {"content-type", "application/x-www-form-urlencoded"},
    {"content-type", "image/gif"},
    {"content-type", "image/jpeg"},
    {"content-type", "image/png"},
    {"content-type", "text/css"},
    {"content-type", "text/html; charset=utf-8"},
    {"content-type", "text/plain"},
    {"content-type", "text/plain;charset=utf-8"},
    {"range", "bytes=0-"},
    {"strict-transport-security", "max-age=31536000"},
    {"strict-transport-security", "max-age=31536000; includesubdomains"},
    {"strict-transport-security", "max-age=31536000; includesubdomains; preload"},
    {"vary", "accept-encoding"},
    {"vary", "origin"},
    {"x-content-type-options", "nosniff"},
    {"x-xss-protection", "1; mode=block"},
    {":status", "100"},
    {":status", "204"},
    {":status", "206"},
    {":status", "302"},
    {":status", "400"},
    {":status", "403"},
    {":status", "421"},
    {":status", "425"},
    {":status", "500"},
    {"accept-language", ""},
    {"access-control-allow-credentials", "FALSE"},
    {"access-control-allow-credentials", "TRUE"},
    {"access-control-allow-headers", "*"},
    {"access-control-allow-methods", "get"},
    {"access-control-allow-methods", "get, post, options"},
    {"access-control-allow-methods", "options"},
    {"access-control-expose-headers", "content-length"},
    {"access-control-request-headers", "content-type"},
    {"access-control-request-method", "get"},
    {"access-control-request-method", "post"},
    {"alt-svc", "clear"},
    {"authorization", ""},
    {"content-security-policy", "script-src 'none'; object-src 'none'; base-uri 'none'"},
    {"early-data", "1"},
    {"expect-ct", ""},
    {"forwarded", ""},
    {"if-range", ""},
    {"origin", ""},
    {"purpose", "prefetch"},
    {"server", ""},
    {"timing-allow-origin", "*"},
    {"upgrade-insecure-requests", "1"},
    {"user-agent", ""},
    {"x-forwarded-for", ""},
    {"x-frame-options", "deny"},
    {"x-frame-options", "sameorigin"},
}};

constexpr std::size_t hash(std::string_view name, std::string_view value)
{
    std::size_t result = 0;
    for (unsigned char c : name)
    {
        result = result * 31 + c;
    }
    for (unsigned char c : value)
    {
        result = result * 31 + c;
    }
    return result % 256;
}

constexpr auto static_lookup(bool by_name)
{
    std::array<std::uint8_t, 256> lookup{};
    for (std::size_t i = 0; i < static_table.size(); ++i)
    {
        const auto [name, value] = static_table[i];
        auto slot = hash(name, by_name ? std::string_view{} : value);
        while (lookup[slot] && (!by_name || static_table[lookup[slot] - 1].name != name))
        {
            slot = (slot + 1) % lookup.size();
        }
        if (!lookup[slot])
        {
            lookup[slot] = static_cast<std::uint8_t>(i + 1);
        }
    }
    return lookup;
}

// The regular names in Appendix A are valid by construction. The peer's
// literal names require an additional syntax and connection-specific check.
constexpr bool needs_request_context(std::string_view name)
{
    return name == "host" || name == "cookie" || name == "content-length" || name == "priority" || name == "te";
}

using indexed_kind = qpack::field_sink::known_field;

// RFC 9204 Appendix A. Only :path "/", the seven methods and the
// two schemes have complete, valid request pseudo-field values.
constexpr auto indexed_static = []
{
    std::array<indexed_kind, static_table.size()> result{};
    for (std::size_t i = 0; i < result.size(); ++i)
    {
        const auto name = static_table[i].name;
        result[i] =
            !name.starts_with(':') && !needs_request_context(name) ? indexed_kind::ordinary : indexed_kind::other;
    }
    result[1] = indexed_kind::path;
    for (unsigned i = 15; i <= 21; ++i)
    {
        result[i] = indexed_kind::method;
    }
    result[22] = result[23] = indexed_kind::scheme;
    return result;
}();

constexpr auto static_names = static_lookup(true);
constexpr auto static_fields = static_lookup(false);

std::optional<unsigned> static_index(std::string_view name, std::optional<std::string_view> value)
{
    const auto& lookup = value ? static_fields : static_names;
    auto slot = hash(name, value.value_or(""));
    while (lookup[slot])
    {
        const auto i = static_cast<unsigned>(lookup[slot] - 1);
        if (static_table[i].name == name && (!value || static_table[i].value == *value))
        {
            return i;
        }
        slot = (slot + 1) % lookup.size();
    }
    return {};
}

bool read_integer(std::string_view& input, unsigned prefix, index_type& value, error_code code)
{
    // Most name references and literal lengths fit in the prefix. An
    // all-ones prefix, even for the exact boundary, needs a continuation.
    if (!input.empty())
    {
        const auto mask = (1U << prefix) - 1;
        const auto first = static_cast<unsigned char>(input.front()) & mask;
        if (first != mask)
        {
            value = first;
            input.remove_prefix(1);
            return true;
        }
    }
    const auto result = http::compression::read_integer(input, prefix, value);
    if (result == parse_result::invalid || (result == parse_result::complete && value > max_wire_integer))
    {
        throw qpack::error(code);
    }
    return result == parse_result::complete;
}

// A field section is complete when passed to the decoder. The encoder stream
// can stop between literals, so retain their views until both are present.
struct literal_view
{
    std::string_view encoded;
    bool coded{};

    std::string_view decode(std::string& spill, std::size_t limit, error_code code, std::span<char> scratch = {}) const
    {
        if (!coded)
        {
            return encoded;
        }
        std::string_view output;
        switch (http::compression::decode_huffman_view(encoded, scratch, spill, output, limit))
        {
            case http::compression::string_error::none:
                return output;
            case http::compression::string_error::header_limit:
                throw qpack::error(code == error_code::decompression ? error_code::field_limit : code);
            default:
                throw qpack::error(code);
        }
    }

    void assign(std::string& output, std::size_t limit) const
    {
        const auto view = decode(output, limit, error_code::encoder_stream);
        if (view.data() != output.data())
        {
            output.assign(view);
        }
    }
};

bool read_literal_slow(
    std::string_view& input,
    unsigned prefix,
    std::uint64_t wire_limit,
    error_code code,
    literal_view& literal
)
{
    index_type size = 0;
    if (!read_integer(input, prefix, size, code))
    {
        return false;
    }
    if (size > wire_limit)
    {
        throw qpack::error(code == error_code::decompression ? error_code::field_limit : code);
    }
    if (size > input.size())
    {
        return false;
    }
    literal.encoded = input.substr(0, static_cast<std::size_t>(size));
    input.remove_prefix(literal.encoded.size());
    return true;
}

template <unsigned prefix>
bool read_literal(std::string_view& input, std::size_t limit, error_code code, literal_view& literal)
{
    if (input.empty())
    {
        return false;
    }
    const auto flags = static_cast<unsigned char>(input.front());
    constexpr auto mask = (1U << prefix) - 1;
    literal.coded = (flags & (1U << prefix)) != 0;
    // A symbol takes at most 30 bits. Limit the encoded length before
    // waiting for its payload, and check decoded bytes separately.
    const auto wire_limit = literal.coded ? limit * std::uint64_t{4} : limit;
    const auto size = flags & mask;
    if (size == mask || size > wire_limit || size >= input.size())
    {
        return read_literal_slow(input, prefix, wire_limit, code, literal);
    }
    literal.encoded = input.substr(1, size);
    input.remove_prefix(1 + size);
    return true;
}

template <unsigned prefix>
std::string_view read_field(std::string_view& input, std::size_t limit, std::string& spill, std::span<char> scratch)
{
    constexpr auto code = error_code::decompression;
    literal_view literal;
    if (!read_literal<prefix>(input, limit, code, literal))
    {
        throw qpack::error(code);
    }
    return literal.decode(spill, limit, code, scratch);
}

std::size_t field_size(const auto& field)
{
    return field.name.size() + field.value.size() + 32;
}

} // namespace

bool qpack::sensitive(std::string_view name) noexcept
{
    return name == "authorization" || name == "proxy-authorization" || name == "cookie" || name == "set-cookie";
}

qpack::error::error(error_code value)
    : std::runtime_error("HTTP/3 QPACK error")
    , code(value)
{
}

qpack::qpack(std::size_t capacity)
    : capacity_(capacity)
{
}

void qpack::peer_settings(std::uint64_t capacity, std::uint64_t blocked) noexcept
{
    peer_capacity_ = capacity;
    peer_blocked_ = blocked;
}

qpack::entry* qpack::table::lookup(std::uint64_t index) noexcept
{
    const auto first = count - entries.size();
    return index >= first && index < count ? &entries[static_cast<std::size_t>(index - first)] : nullptr;
}

qpack::entry& qpack::table::at(std::uint64_t index)
{
    return entries[static_cast<std::size_t>(index - (count - entries.size()))];
}

void qpack::table::evict(std::size_t target)
{
    while (size > target)
    {
        size -= field_size(entries.front());
        entries.pop_front();
    }
}

void qpack::table::insert(http::header_field field, bool ordinary)
{
    const auto bytes = field_size(field);
    evict(capacity - bytes);
    entries.push_back({std::move(field.name), std::move(field.value), ordinary});
    size += bytes;
    ++count;
}

bool qpack::table::can_insert(std::size_t bytes, std::uint64_t known) const
{
    if (bytes > capacity || count == max_wire_integer)
    {
        return false;
    }
    const auto target = capacity - bytes;
    auto used = size;
    auto index = count - entries.size();
    for (const auto& e : entries)
    {
        if (used <= target)
        {
            break;
        }
        if (e.references || index++ >= known)
        {
            return false;
        }
        used -= field_size(e);
    }
    return true;
}

bool qpack::read_encoder(std::string_view& input)
{
    if (input.empty())
    {
        return false;
    }
    constexpr auto code = error_code::encoder_stream;
    if (!capacity_)
    {
        throw error(code);
    }
    auto rest = input;
    const auto flags = static_cast<unsigned char>(rest.front());
    const bool with_reference = (flags & 0x80) != 0;
    const bool literal = (flags & 0xc0) == 0x40;
    const bool update = (flags & 0xe0) == 0x20;
    index_type value = 0;
    literal_view name;
    literal_view field_value;
    const bool parsed = literal ? read_literal<5>(rest, decoder_.capacity, code, name)
                                : read_integer(rest, with_reference ? 6 : 5, value, code);
    if (!parsed)
    {
        return false;
    }
    // An incomplete instruction is retried from its start. Decode nothing
    // until the entire value is available, then reuse both literal views.
    if ((literal || with_reference) && !read_literal<7>(rest, decoder_.capacity, code, field_value))
    {
        return false;
    }
    http::header_field field;
    bool ordinary = false;
    if (literal)
    {
        name.assign(field.name, decoder_.capacity);
        ordinary = !needs_request_context(field.name) && http::multiplex_fields::valid_regular_field(field.name, {});
    }
    else
    {
        if (update)
        {
            if (value > capacity_)
            {
                throw error(code);
            }
            decoder_.capacity = static_cast<std::size_t>(value);
            decoder_.evict(decoder_.capacity);
            input = rest;
            return true;
        }
        if (with_reference && (flags & 0x40))
        {
            if (value >= static_table.size())
            {
                throw error(code);
            }
            field.name = static_table[static_cast<std::size_t>(value)].name;
            ordinary = indexed_static[static_cast<std::size_t>(value)] == indexed_kind::ordinary;
        }
        else
        {
            const auto* reference = value < decoder_.count ? decoder_.lookup(decoder_.count - 1 - value) : nullptr;
            if (!reference)
            {
                throw error(code);
            }
            // Copy the name classification before insert can evict the source.
            ordinary = reference->ordinary_name;
            field.name = reference->name;
            if (!with_reference)
            {
                field.value = reference->value;
            }
        }
    }
    if (literal || with_reference)
    {
        field_value.assign(field.value, decoder_.capacity);
    }
    if (field_size(field) > decoder_.capacity || decoder_.count == max_wire_integer)
    {
        throw error(code);
    }
    decoder_.insert(std::move(field), ordinary);
    input = rest;
    return true;
}

bool qpack::read_decoder(std::string_view& input)
{
    if (input.empty())
    {
        return false;
    }
    auto rest = input;
    const auto flags = static_cast<unsigned char>(rest.front());
    const bool ack = (flags & 0x80) != 0;
    const bool cancellation = !ack && (flags & 0x40) != 0;
    index_type value = 0;
    if (!read_integer(rest, ack ? 7 : 6, value, error_code::decoder_stream))
    {
        return false;
    }
    if (ack || cancellation)
    {
        const auto found = pending_.find(value);
        if (found != pending_.end())
        {
            auto& sections = found->second;
            if (ack)
            {
                if (sections.front().required > sent_inserts_)
                {
                    throw error(error_code::decoder_stream);
                }
                known_ = std::max(known_, sections.front().required);
                release(sections.front());
                sections.pop_front();
            }
            else
            {
                for (const auto& section : sections)
                {
                    release(section);
                }
                sections.clear();
            }
            if (sections.empty())
            {
                pending_.erase(found);
            }
        }
        else if (ack)
        {
            throw error(error_code::decoder_stream);
        }
    }
    else
    {
        if (!value || value > sent_inserts_ - known_)
        {
            throw error(error_code::decoder_stream);
        }
        known_ += value;
    }
    input = rest;
    return true;
}

void qpack::advance_encoder(std::size_t bytes)
{
    encoder_bytes_ += bytes;
    if (insert_ends_.empty())
    {
        return;
    }
    // Keep the instruction boundaries of a suffix of the encoder table.
    // The insertion counts locate its first unsent instruction, even after
    // a partial write. Compact only after consuming at least half so the
    // number of moved offsets is bounded by the number already delivered.
    const auto first = encoder_.count - insert_ends_.size();
    auto sent = static_cast<std::size_t>(sent_inserts_ - first);
    while (sent < insert_ends_.size() && insert_ends_[sent] <= encoder_bytes_)
    {
        ++sent;
    }
    sent_inserts_ = first + sent;
    if (sent == insert_ends_.size())
    {
        insert_ends_.clear();
    }
    else if (sent >= insert_ends_.size() - sent)
    {
        insert_ends_.erase(insert_ends_.begin(), insert_ends_.begin() + static_cast<std::ptrdiff_t>(sent));
    }
}

qpack::prefix qpack::read_prefix(std::string_view& input) const
{
    constexpr auto code = error_code::decompression;
    // A static-only field section usually has both counts encoded as zero.
    if (input.size() >= 2 && input[1] == 0)
    {
        const auto first = static_cast<unsigned char>(input[0]);
        if (first == 0)
        {
            input.remove_prefix(2);
            return {};
        }
        // A single-byte, unwrapped reference to the current insertion
        // point has zero delta. Other counts still use the full range below.
        if (first > 1 && first != 255 && first - 1U == decoder_.count && first <= 2 * (capacity_ / 32))
        {
            input.remove_prefix(2);
            return {decoder_.count, decoder_.count};
        }
    }
    index_type encoded = 0;
    if (!read_integer(input, 8, encoded, code) || input.empty())
    {
        throw error(code);
    }
    const bool negative = (static_cast<unsigned char>(input.front()) & 0x80) != 0;
    index_type delta = 0;
    if (!read_integer(input, 7, delta, code))
    {
        throw error(code);
    }
    index_type required = 0;
    if (encoded)
    {
        const auto max_entries = capacity_ / 32;
        const auto range = 2 * static_cast<index_type>(max_entries);
        if (encoded > range)
        {
            throw error(code);
        }
        const auto max_value = decoder_.count + max_entries;
        required = (max_value / range) * range + encoded - 1;
        if (required > max_value)
        {
            if (required <= range)
            {
                throw error(code);
            }
            required -= range;
        }
        if (!required || required > max_wire_integer)
        {
            throw error(code);
        }
    }
    if ((negative && delta >= required) || (!negative && delta > max_wire_integer - required))
    {
        throw error(code);
    }
    return {required, negative ? required - delta - 1 : required + delta};
}

qpack::field_sink::known_field qpack::entry::indexed_kind()
{
    // Only a complete reference needs a value check. Arbitrary bytes in the
    // encoder stream remain legal QPACK inserts, including malformed fields.
    if (!checked)
    {
        if (ordinary_name && http::multiplex_fields::valid_field_value(value))
        {
            checked = field_sink::known_field::ordinary;
        }
        else if (name == ":authority" && http::http_url::is_origin_site(value))
        {
            // A complete indexed name and value pass both the field and
            // single-site checks. Name references must validate their own value.
            checked = field_sink::known_field::site_authority;
        }
        else
        {
            checked = field_sink::known_field::other;
        }
    }
    return *checked;
}

http::header_map qpack::decode(std::string_view input, prefix reference, std::size_t bytes, std::size_t field_count)
{
    struct collect final : field_sink
    {
        http::header_map fields;

        void field(std::string_view name, std::string_view value, bool never_index) override
        {
            fields.push_back({std::string(name), std::string(value), never_index});
        }
    } sink;

    decode(input, reference, bytes, field_count, sink);
    return std::move(sink.fields);
}

void qpack::decode(
    std::string_view input,
    prefix reference,
    std::size_t bytes,
    std::size_t field_count,
    field_sink& sink
)
{
    decode_into(input, reference, bytes, field_count, sink);
}

void qpack::decode(
    std::string_view input,
    prefix reference,
    std::size_t bytes,
    std::size_t field_count,
    wire::detail::request_sink& sink
)
{
    // The decoder already charges every field, including the 32-byte
    // overhead. Publish the totals once all references have been checked.
    const auto [remaining_bytes, remaining_fields] = decode_into(input, reference, bytes, field_count, sink);
    sink.head.count += field_count - remaining_fields;
    sink.head.bytes += bytes - remaining_bytes;
}

template <class Sink>
std::pair<std::size_t, std::size_t> qpack::decode_into(
    std::string_view input,
    prefix reference,
    std::size_t bytes,
    std::size_t field_count,
    Sink& sink
)
{
    constexpr auto code = error_code::decompression;
    if (reference.required > decoder_.count)
    {
        throw error(code);
    }
    // Both views remain valid until the sink call returns.
    // Indexed fields need no scratch. Huffman decoding publishes only the bytes it wrote.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<char, 64> name_scratch;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    std::array<char, 128> value_scratch;
    std::string name_storage;
    std::string value_storage;
    std::uint64_t largest_reference = 0;
    const auto dynamic_field = [&](index_type index, bool relative) -> entry&
    {
        if (relative)
        {
            if (index >= reference.base)
            {
                throw error(code);
            }
            index = reference.base - index - 1;
        }
        else
        {
            index += reference.base;
        }
        auto* entry = index < reference.required ? decoder_.lookup(index) : nullptr;
        if (!entry)
        {
            throw error(code);
        }
        largest_reference = std::max(largest_reference, index + 1);
        return *entry;
    };
    const auto charge = [&]
    {
        if (bytes < 32 || !field_count)
        {
            throw error(error_code::field_limit);
        }
        --field_count;
        bytes -= 32;
    };
    const auto short_index = [](unsigned char value) { return (value & 0x80U) && (value & 0x3fU) != 0x3fU; };
    while (!input.empty())
    {
        auto flags = static_cast<unsigned char>(input.front());
        // Consume adjacent full references without re-entering the
        // literal decoder. Keep the checks in the original field order.
        if (short_index(flags))
        {
            do
            {
                charge();
                auto checked = indexed_kind::other;
                const auto offset = flags & 0x3fU;
                field_view field;
                if (flags & 0x40U)
                {
                    field = static_table[offset];
                    checked = indexed_static[offset];
                }
                else
                {
                    auto& entry = dynamic_field(offset, true);
                    field = {entry.name, entry.value};
                    checked = entry.indexed_kind();
                }
                const auto size = field.name.size() + field.value.size();
                if (size > bytes)
                {
                    throw error(error_code::field_limit);
                }
                input.remove_prefix(1);
                bytes -= size;
                sink.indexed(checked, field.name, field.value);
                if (input.empty())
                {
                    break;
                }
                flags = static_cast<unsigned char>(input.front());
            } while (short_index(flags));
            continue;
        }
        charge();
        auto checked = indexed_kind::other;
        bool ordinary = false;
        const bool indexed = (flags & 0x80) != 0;
        const bool name_reference = (flags & 0xc0) == 0x40;
        const bool literal = (flags & 0xe0) == 0x20;
        const bool post_indexed = (flags & 0xf0) == 0x10;
        std::string_view name;
        std::string_view value;
        bool never_index = false;
        if (literal)
        {
            never_index = (flags & 0x10) != 0;
            name = read_field<3>(input, bytes, name_storage, name_scratch);
        }
        else
        {
            const unsigned bits = indexed ? 6 : name_reference || post_indexed ? 4 : 3;
            const auto mask = (1U << bits) - 1;
            index_type index = flags & mask;
            if (index != mask)
            {
                input.remove_prefix(1);
            }
            else if (!read_integer(input, bits, index, code))
            {
                throw error(code);
            }
            never_index = name_reference ? (flags & 0x20) != 0 : !indexed && !post_indexed && (flags & 8) != 0;
            if ((indexed && (flags & 0x40)) || (name_reference && (flags & 0x10)))
            {
                if (index >= static_table.size())
                {
                    throw error(code);
                }
                const auto& entry = static_table[static_cast<std::size_t>(index)];
                name = entry.name;
                const auto kind = indexed_static[static_cast<std::size_t>(index)];
                ordinary = kind == indexed_kind::ordinary;
                if (indexed)
                {
                    checked = kind;
                    value = entry.value;
                }
            }
            else
            {
                auto& entry = dynamic_field(index, indexed || name_reference);
                name = entry.name;
                ordinary = entry.ordinary_name;
                if (indexed || post_indexed)
                {
                    checked = entry.indexed_kind();
                    value = entry.value;
                }
            }
            if (name.size() > bytes || value.size() > bytes - name.size())
            {
                throw error(error_code::field_limit);
            }
        }
        bytes -= name.size();
        if (!indexed && !post_indexed)
        {
            value = read_field<7>(input, bytes, value_storage, value_scratch);
        }
        if (value.size() > bytes)
        {
            throw error(error_code::field_limit);
        }
        bytes -= value.size();
        if (indexed || post_indexed)
        {
            sink.indexed(checked, name, value);
        }
        else if (ordinary)
        {
            sink.ordinary(name, value, never_index);
        }
        else
        {
            sink.field(name, value, never_index);
        }
    }
    if (largest_reference != reference.required)
    {
        throw error(code);
    }
    return {bytes, field_count};
}

std::optional<std::uint64_t> qpack::find(const http::header_field& field, std::uint64_t allowed) const
{
    auto index = encoder_.count;
    for (const auto& entry : std::views::reverse(encoder_.entries))
    {
        --index;
        if (index < allowed && entry.name == field.name && entry.value == field.value)
        {
            return index;
        }
    }
    return {};
}

std::string qpack::encode(
    std::uint64_t stream,
    const http::header_map& fields,
    std::string& instructions,
    std::size_t output_limit
)
{
    // Leave room for the stream to complete even if the peer withholds QPACK feedback.
    constexpr std::size_t max_pending_sections = 16384;
    const bool use_dynamic = pending_count_ < max_pending_sections && peer_capacity_ >= 32 && capacity_ >= 32;
    const auto existing = pending_.find(stream);
    const bool already_blocked =
        existing != pending_.end()
        && std::ranges::any_of(existing->second, [&](const section& field) { return field.required > known_; });
    const bool may_block = use_dynamic && (already_blocked || (peer_blocked_ && blocked_count() < peer_blocked_));
    const auto base = encoder_.count;

    std::string body;
    section pending;
    for (const auto& field : fields)
    {
        const bool no_index = field.never_index || sensitive(field.name);
        if (!no_index)
        {
            if (const auto exact = static_index(field.name, field.value))
            {
                write_integer(body, *exact, 6, 0xc0);
                continue;
            }
        }
        const auto name = static_index(field.name, {});
        if (use_dynamic && !no_index && field.value.size() >= min_dynamic_value_size)
        {
            if (!encoder_.capacity)
            {
                const auto cap = std::min<std::uint64_t>(capacity_, peer_capacity_);
                std::string capacity;
                write_integer(capacity, cap, 5, 0x20);
                if (instructions.size() + capacity.size() <= output_limit)
                {
                    encoder_.capacity = static_cast<std::size_t>(cap);
                    instructions += capacity;
                }
            }

            auto index = find(field, may_block ? max_wire_integer : known_);
            // Keep short literals and large/rare values out of the dynamic table.
            const auto bytes = field_size(field);
            if (!index && bytes <= encoder_.capacity / 4 && encoder_.can_insert(bytes, known_)
                && (may_block || !find(field, max_wire_integer)))
            {
                std::string instruction;
                if (name)
                {
                    write_integer(instruction, *name, 6, 0xc0);
                }
                else
                {
                    write_string(instruction, field.name, 5, 0x40);
                }
                write_string(instruction, field.value);
                if (instructions.size() + instruction.size() <= output_limit)
                {
                    const auto inserted = encoder_.count;
                    encoder_.insert(field);
                    instructions += instruction;
                    insert_ends_.push_back(encoder_bytes_ + instructions.size());
                    if (may_block)
                    {
                        index = inserted;
                    }
                }
            }
            if (index)
            {
                if (*index < base)
                {
                    write_integer(body, base - *index - 1, 6, 0x80);
                }
                else
                {
                    write_integer(body, *index - base, 4, 0x10);
                }
                ++encoder_.at(*index).references;
                pending.entries.push_back(*index);
                pending.required = std::max(pending.required, *index + 1);
                continue;
            }
        }
        if (name)
        {
            write_integer(body, *name, 4, no_index ? 0x70 : 0x50);
        }
        else
        {
            write_string(body, field.name, 3, no_index ? 0x30 : 0x20);
        }
        write_string(body, field.value);
    }
    if (!pending.required)
    {
        body.insert(0, 2, '\0');
        return body;
    }
    std::string result;
    write_integer(result, (pending.required % (2 * (peer_capacity_ / 32))) + 1, 8, 0);
    if (pending.required > base)
    {
        write_integer(result, pending.required - base - 1, 7, 0x80);
    }
    else
    {
        write_integer(result, base - pending.required, 7, 0);
    }
    pending_[stream].push_back(std::move(pending));
    ++pending_count_;
    result += body;
    return result;
}

void qpack::release(const section& pending)
{
    for (const auto index : pending.entries)
    {
        --encoder_.at(index).references;
    }
    --pending_count_;
}

void qpack::acknowledge(std::uint64_t stream, std::uint64_t required, std::string& instructions)
{
    if (required)
    {
        write_integer(instructions, stream, 7, 0x80);
        reported_ = std::max(reported_, required);
    }
}

void qpack::cancel(std::uint64_t stream, std::string& instructions) const
{
    if (capacity_)
    {
        write_integer(instructions, stream, 6, 0x40);
    }
}

void qpack::report_inserts(std::string& instructions)
{
    if (decoder_.count > reported_)
    {
        write_integer(instructions, decoder_.count - reported_, 6, 0);
        reported_ = decoder_.count;
    }
}

std::uint64_t qpack::insert_count() const noexcept
{
    return decoder_.count;
}

std::size_t qpack::blocked_count() const noexcept
{
    return static_cast<std::size_t>(std::ranges::count_if(
        pending_,
        [&](const auto& stream)
        {
            return std::ranges::any_of(
                stream.second,
                [&](const section& pending) { return pending.required > known_; }
            );
        }
    ));
}
} // namespace pace::http3
