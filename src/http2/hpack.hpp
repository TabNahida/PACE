#pragma once

#include <pace/http/header_map.hpp>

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

struct indexed_field
{
    std::string_view name;
    std::string_view value;
    static constexpr bool never_index = false;
    bool operator==(const indexed_field&) const = default;
};

// Views remain valid until the decoder table or the literal storage changes.
struct hpack_field_block
{
    std::array<indexed_field, 16> entries;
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
    std::string encode_fields(const http::header_map& fields, bool index_date, hpack_indices* hints = nullptr);
    std::optional<indexed_field> lookup(std::size_t index) const;
    void resize(std::size_t capacity);

    struct field_hash
    {
        std::size_t operator()(const indexed_field& key) const noexcept;
    };

    void evict();
    void insert(const http::header_field& field, bool encoding = false);
    std::deque<http::header_field> entries_;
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
