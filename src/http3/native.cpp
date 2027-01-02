#include "http3/native.hpp"

#include "http/header_storage.hpp"
#include "http/multiplex_fields.hpp"

namespace pace::http3::wire
{
namespace
{
// Check each value once against its grammar. The path may precede the
// method, so the caller still checks the asterisk against OPTIONS.
bool valid_request_pseudo(std::size_t index, std::string_view value)
{
    namespace validation = http::multiplex_fields;
    switch (index)
    {
        case pseudo_index(":method"):
            return value == "GET" || value == "POST" || validation::valid_token(value);
        case pseudo_index(":authority"):
            return validation::valid_authority_field(value);
        case pseudo_index(":protocol"):
            return validation::valid_token(value);
        case pseudo_index(":scheme"):
            return value == "https" || value == "http" || validation::valid_scheme(value);
        case pseudo_index(":path"):
            return value == "*" || validation::valid_path(value, {});
        default:
            return false;
    }
}
} // namespace

void detail::engine_state::remembered_request::copy_to(decoded_request& head) const
{
    // An authority and one non-Host field already use an array to make
    // room for Host. Reuse a retired request's capacity for the copy.
    const auto& headers = fields.fields;
    if (head.fields.empty()
        && (headers.size() > 1
            || (!headers.empty() && !fields.pseudo[pseudo_index(":authority")].empty()
                && headers.front().name != "host")))
    {
        auto& pool = http::detail::idle_headers::local();
        if (pool.count)
        {
            pool.take(head.fields, headers.size());
        }
    }
    // Copy the whole section, including sensitivity and validation state.
    head = fields;
}

void decoded_request::append_regular(std::string_view name, std::string_view value, bool never_index)
{
    constexpr auto authority = pseudo_index(":authority");
    // A nonempty :authority also becomes Host. When two fields are
    // certain, reuse the first pair of string buffers. Overwrite every
    // field member before publishing it, even on repeated input.
    if (fields.empty() && !pseudo[authority].empty() && name != "host")
    {
        auto& pool = http::detail::idle_headers::local();
        if (pool.count)
        {
            pool.take(fields, 1);
            auto& field = fields.front();
            field.name = name;
            field.value = value;
            field.never_index = never_index;
            return;
        }
        fields.reserve(4);
    }
    fields.push_back({std::string(name), std::string(value), never_index});
}

void decoded_request::append_ordinary(
    std::string_view name,
    std::string_view value,
    bool never_index,
    bool checked_value
)
{
    // A verified complete index covers both strings. A name reference
    // requires a fresh value check before it can extend the prefix.
    if (checked == fields.size() && checked != std::numeric_limits<std::uint8_t>::max()
        && (checked_value || http::multiplex_fields::valid_field_value(value)))
    {
        ++checked;
    }
    append_regular(name, value, never_index);
}

void decoded_request::add(std::string_view name, std::string_view value, bool never_index)
{
    ++count;
    bytes += name.size() + value.size() + 32;
    append(name, value, never_index);
}

void decoded_request::append(std::string_view name, std::string_view value, bool never_index)
{
    constexpr auto authority = pseudo_index(":authority");
    if (!name.starts_with(':'))
    {
        append_regular(name, value, never_index);
        return;
    }
    const auto index = pseudo_index(name);
    if (!fields.empty() || index >= pseudo.size() || (seen & (1U << index)) || !valid_request_pseudo(index, value))
    {
        // Finish decompressing and acknowledging the section before reporting an HTTP message error.
        invalid = true;
        return;
    }
    seen |= 1U << index;
    if (index == pseudo_index(":path"))
    {
        http::detail::idle_targets::assign(pseudo[index], value);
    }
    else
    {
        pseudo[index] = value;
    }
    if (index == authority)
    {
        never_index_host = never_index;
    }
}

http::header_map response_head::fields() const
{
    http::header_map result{{":status", std::to_string(status)}};
    if (length)
    {
        result.push_back({"content-length", std::to_string(*length)});
    }
    if (date.front() != 0)
    {
        result.push_back({"date", std::string(date.data(), date.size())});
    }
    if (!content_type.empty())
    {
        result.push_back({"content-type", content_type});
    }
    return result;
}
} // namespace pace::http3::wire
