#pragma once

#include <pace/http/header_map.hpp>

#include <deque>
#include <optional>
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

class hpack
{
public:
    explicit hpack(std::size_t table_limit = 4096);
    ~hpack() = default;
    hpack(const hpack&) = delete;
    hpack& operator=(const hpack&) = delete;
    void require_table_update();
    void decoder_limit(std::size_t limit);
    void encoder_limit(std::size_t limit);
    hpack_result decode(
        std::string_view input,
        std::size_t list_limit,
        std::size_t decoded_limit,
        std::size_t field_limit,
        bool keep_fields = true
    );
    std::string encode(const http::header_map& fields);

private:
    struct field_key
    {
        std::string_view name;
        std::string_view value;
        bool operator==(const field_key&) const = default;
    };

    std::optional<field_key> lookup(std::size_t index) const;
    void resize(std::size_t capacity);

    struct field_hash
    {
        std::size_t operator()(const field_key& key) const noexcept;
    };

    void evict();
    void insert(const http::header_field& field, bool encoding = false);
    std::deque<http::header_field> entries_;
    std::unordered_map<field_key, std::size_t, field_hash> encoded_entries_;
    std::size_t inserted_ = 0;
    std::size_t size_ = 0;
    std::size_t capacity_ = 4096;
    std::size_t limit_ = 4096;
    std::size_t signaled_capacity_ = 4096;
    std::optional<std::size_t> minimum_update_;
    bool require_update_ = false;
};
} // namespace pace::http2
