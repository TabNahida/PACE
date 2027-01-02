#pragma once

#include <pace/http/header_map.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace pace::http3
{
namespace wire::detail
{
struct request_sink;
} // namespace wire::detail

class qpack
{
public:
    enum class error_code : std::uint64_t
    {
        decompression = 0x200,
        encoder_stream = 0x201,
        decoder_stream = 0x202,
        field_limit = 0x203
    };

    struct error : std::runtime_error
    {
        error_code code;
        explicit error(error_code value);
    };

    struct prefix
    {
        std::uint64_t required;
        std::uint64_t base;
    };

    static constexpr std::size_t min_dynamic_value_size = 32;
    static bool sensitive(std::string_view name) noexcept;

    explicit qpack(std::size_t capacity);
    void peer_settings(std::uint64_t capacity, std::uint64_t blocked) noexcept;

    // A false result leaves the bytes and table untouched, awaiting more input.
    bool read_encoder(std::string_view& input);
    bool read_decoder(std::string_view& input);
    void advance_encoder(std::size_t bytes);
    prefix read_prefix(std::string_view& input) const;
    http::header_map decode(std::string_view input, prefix reference, std::size_t bytes, std::size_t field_count);

    // Receives the fields of a section as decode() reads them.
    class field_sink
    {
    public:
        // The views are valid only during the call.
        virtual void field(std::string_view name, std::string_view value, bool never_index) = 0;

        // A syntactically valid regular name with no request-specific
        // semantics. Its value and position remain untrusted.
        virtual void ordinary(std::string_view name, std::string_view value, bool never_index)
        {
            field(name, value, never_index);
        }

        enum class known_field : std::uint8_t
        {
            method,
            scheme,
            path,
            site_authority,
            ordinary,
            other,
        };

        // Only a complete indexed field can carry a verified value. Name
        // references take the ordinary or general path with the new value.
        virtual void indexed(known_field, std::string_view name, std::string_view value)
        {
            field(name, value, false);
        }

    protected:
        ~field_sink() = default;
    };

    // A section is complete after its last reference is checked.
    void decode(std::string_view input, prefix reference, std::size_t bytes, std::size_t field_count, field_sink& sink);
    void decode(
        std::string_view input,
        prefix reference,
        std::size_t bytes,
        std::size_t field_count,
        wire::detail::request_sink& sink
    );
    std::string encode(
        std::uint64_t stream,
        const http::header_map& fields,
        std::string& instructions,
        std::size_t output_limit
    );
    void acknowledge(std::uint64_t stream, std::uint64_t required, std::string& instructions);
    void cancel(std::uint64_t stream, std::string& instructions) const;
    void report_inserts(std::string& instructions);

    std::uint64_t insert_count() const noexcept;

    std::uint64_t eviction_count() const noexcept
    {
        return decoder_.count - decoder_.entries.size();
    }

    std::size_t blocked_count() const noexcept;

private:
    template <class Sink>
    std::pair<std::size_t, std::size_t> decode_into(
        std::string_view input,
        prefix reference,
        std::size_t bytes,
        std::size_t field_count,
        Sink& sink
    );

    struct entry
    {
        std::string name, value;
        // Never-index is a field representation flag, not table metadata.
        bool ordinary_name = false;
        // A name reference may reuse ordinary_name but never this value check.
        std::optional<field_sink::known_field> checked{};
        std::size_t references = 0;

        field_sink::known_field indexed_kind();
    };

    struct table
    {
        std::deque<entry> entries;
        std::uint64_t count = 0;
        std::size_t size = 0;
        std::size_t capacity = 0;

        entry* lookup(std::uint64_t index) noexcept;
        void evict(std::size_t target);
        void insert(http::header_field field, bool ordinary_name = false);
        bool can_insert(std::size_t bytes, std::uint64_t known) const;
        entry& at(std::uint64_t index);
    };

    struct section
    {
        std::uint64_t required = 0;
        std::vector<std::uint64_t> entries;
    };

    void release(const section& pending);
    std::optional<std::uint64_t> find(const http::header_field& field, std::uint64_t allowed) const;

    table decoder_;
    table encoder_;
    std::size_t capacity_;
    std::uint64_t peer_capacity_ = 0, peer_blocked_ = 0, known_ = 0, reported_ = 0;
    std::map<std::uint64_t, std::deque<section>> pending_;
    std::size_t pending_count_ = 0;
    std::uint64_t encoder_bytes_ = 0, sent_inserts_ = 0;
    std::vector<std::uint64_t> insert_ends_;
};
} // namespace pace::http3
