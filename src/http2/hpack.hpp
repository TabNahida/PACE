#pragma once

#include <pace/http/header_map.hpp>
#include <pace/http/types.hpp>
#include "http/request_cache.hpp"
#include "runtime/inline.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace pace::http2
{
enum class hpack_error
{
    none,
    invalid_encoding,
    header_limit
};

struct hpack_result
{
    http::header_map fields;
    hpack_error error = hpack_error::none;
    std::size_t list_size = 0;
};

// A speculative initial request owns all of its strings. Only a completed
// section may be published. Discard partial rows on a preflight miss.
struct hpack_request
{
    std::uint16_t port = 0;
    bool site = false;
    std::uint8_t fields = 0;
    std::size_t list_size = 0;
    http::request request;

    static void prepare_headers(http::header_map& headers, std::size_t count);

    // Fresh and independently recycled fields are empty. A cache-enabled
    // worker may supply a populated slot, so replace both strings there.
    PACE_ALWAYS_INLINE static void append_header(
        http::header_field*& next,
        std::string_view name,
        std::string_view value
    )
    {
        if constexpr (http::detail::cache_request_fields)
        {
            next->name = name;
            next->value = value;
        }
        else
        {
            next->name.append(name);
            next->value.append(value);
        }
        next->never_index = false;
        ++next;
    }
};

struct indexed_field
{
    std::string_view name;
    std::string_view value;
    static constexpr bool never_index = false;
    bool operator==(const indexed_field&) const = default;
};

// Exact HPACK names can be classified with the table entry. Their values,
// ordering and use in each field section still need independent validation.
struct hpack_name
{
    static constexpr std::array<std::string_view, 6>
        pseudo{":method", ":scheme", ":path", ":authority", ":protocol", ":status"};
    static constexpr std::uint8_t regular = pseudo.size();
    static constexpr std::uint8_t other = regular + 1;
    static constexpr std::uint8_t method = 0;
    static constexpr std::uint8_t scheme = 1;
    static constexpr std::uint8_t path = 2;
    static constexpr std::uint8_t authority = 3;
    static constexpr std::uint8_t checked = 0x80;
    // A site name and port are a strict subset of URI authorities.
    static constexpr std::uint8_t site = 0x40;
    static constexpr std::uint8_t value_flags = checked | site;
    static_assert(
        pseudo[method] == ":method" && pseudo[scheme] == ":scheme" && pseudo[path] == ":path"
        && pseudo[authority] == ":authority"
    );

    // A simple request has one of each role, in any order. Only static
    // GET, POST, http and https are checked methods and schemes.
    static constexpr unsigned method_role = 1;
    static constexpr unsigned scheme_role = 2;
    static constexpr unsigned path_role = 4;
    static constexpr unsigned authority_role = 8;
    static constexpr unsigned required = method_role | scheme_role | path_role | authority_role;
    static constexpr auto roles = []
    {
        std::array<std::uint8_t, 256> result{};
        result[method | checked] = method_role;
        result[scheme | checked] = scheme_role;
        result[path | checked] = path_role;
        result[path] = path_role;
        result[authority | checked] = authority_role;
        result[authority | value_flags] = authority_role | site;
        return result;
    }();

    static constexpr std::uint8_t classify(std::string_view name)
    {
        if (name.starts_with(':'))
        {
            for (std::size_t i = 0; i < pseudo.size(); ++i)
            {
                if (name == pseudo[i])
                {
                    return static_cast<std::uint8_t>(i);
                }
            }
        }
        else if (name == "user-agent" || name == "content-type" || name == "accept-encoding")
        {
            return regular;
        }
        return other;
    }
};

template <class Text>
struct hpack_entry
{
    Text name;
    Text value;
    std::uint8_t kind = hpack_name::classify(name);
};

// Views remain valid until the decoder table or the literal storage changes.
struct hpack_field_block
{
    static constexpr std::size_t capacity = 16;
    std::array<indexed_field, capacity> entries;
    // Parallel to entries. Keep each pair of views at its original size.
    std::array<std::uint8_t, capacity> kinds{};
    std::string literals;
    std::size_t count = 0;
    std::size_t list_size = 0;
};

// Tied to one encoder and an unchanged field list. Discard when either is replaced.
struct hpack_encoding
{
    std::string bytes;
    std::optional<std::uint64_t> revision;
    // Only the server's own timestamp is eligible for dynamic indexing.
    bool generated_date = false;
};

// A hint for the four standard response fields in independent mode.
// Positions are valid only for the same fields and encoder revision. No
// literal or serialized field block is kept between submissions.
struct hpack_indices
{
    std::array<std::uint8_t, 4> positions{};
    std::uint8_t count = 0;
    bool generated_date = false;
    bool seen = false;
    std::uint64_t revision = 0;
};

class hpack
{
public:
    explicit hpack(std::size_t table_limit = 4096);
    // Header names have already been validated and folded to lowercase.
    static bool sensitive(std::string_view name) noexcept;
    ~hpack() = default;
    hpack(const hpack&) = delete;
    hpack& operator=(const hpack&) = delete;
    void require_table_update();
    void decoder_limit(std::size_t limit);
    void encoder_limit(std::size_t limit);
    // Compact, read-only blocks borrow indexed fields and names. Unindexed
    // values share one buffer, including combinations such as :path and content-length.
    bool decode_views(
        std::string_view input,
        std::size_t list_limit,
        std::size_t decoded_limit,
        std::size_t field_limit,
        hpack_field_block& block
    ) const;
    // Fill a fresh or cleared row without changing HPACK. On failure the
    // caller can decode the original bytes normally, including HPACK updates.
    bool decode_request(
        std::string_view input,
        std::size_t list_limit,
        std::size_t decoded_limit,
        std::size_t field_limit,
        hpack_request& row
    ) const;
    hpack_result decode(
        std::string_view input,
        std::size_t list_limit,
        std::size_t decoded_limit,
        std::size_t field_limit,
        bool keep_fields = true
    );
    std::string encode(const http::header_map& fields);
    std::string_view encode(const http::header_map& fields, hpack_encoding& cached);

    std::string encode(const http::header_map& fields, hpack_indices& hints);

private:
    template <bool multiple>
    hpack_result decode_fields(
        std::string_view input,
        std::size_t list_limit,
        std::size_t decoded_limit,
        std::size_t field_limit,
        bool keep_single = false
    );
    std::string encode_fields(
        const http::header_map& fields,
        bool index_date,
        hpack_indices* hints = nullptr,
        bool preserve_table = false
    );
    std::optional<indexed_field> lookup(std::size_t index, std::uint8_t* kind = nullptr) const;
    bool compact_section(std::string_view input) const;
    inline std::optional<indexed_field> read_reference(
        std::string_view& input,
        std::uint8_t& kind,
        bool& literal
    ) const;
    void resize(std::size_t capacity);

    struct field_hash
    {
        std::size_t operator()(const indexed_field& key) const noexcept;
    };

    void evict();
    void insert(const http::header_field& field, bool encoding = false);
    std::deque<hpack_entry<std::string>> entries_;
    std::unordered_map<indexed_field, std::size_t, field_hash> encoded_entries_;
    std::size_t inserted_ = 0;
    std::uint64_t revision_ = 0;
    std::size_t size_ = 0;
    std::size_t capacity_ = 4096;
    std::size_t limit_ = 4096;
    std::size_t signaled_capacity_ = 4096;
    std::optional<std::size_t> minimum_update_;
    bool require_update_ = false;
};
} // namespace pace::http2
