#pragma once

#include <pace/http/types.hpp>
#include "http/hop_fields.hpp"
#include "http/multiplex_fields.hpp"

#include <algorithm>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace pace::http::detail
{
// Use the same set of editable fields for a buffered response, a stream and a
// tunnel handshake. Transport-owned fields are restored only after validation.
template <auto managed = hop_field>
inline void validate_edited_fields(const header_map& fields, std::span<const std::string> nominated = {})
{
    for (const auto& field : fields)
    {
        if (!multiplex_fields::valid_token(field.name) || !multiplex_fields::valid_field_value(field.value)
            || managed(field.name)
            || std::ranges::any_of(nominated, [&](const auto& token) { return ascii::iequals(token, field.name); }))
        {
            throw std::invalid_argument("invalid or managed HTTP field");
        }
    }
}

template <class Edit>
void edit_response_fields(response& head, const Edit& edit, std::span<const std::string> nominated = {})
{
    auto& fields = head.headers;
    if (!head.content_type.empty() && head.status != 204 && !fields.contains("Content-Type"))
    {
        fields.append("Content-Type", std::move(head.content_type));
    }
    head.content_type.clear();
    std::string upgrade;
    std::string accept;
    if (head.status == 101)
    {
        upgrade = fields.get("Upgrade");
        accept = fields.get("Sec-WebSocket-Accept");
        fields.remove("Upgrade");
        fields.remove("Sec-WebSocket-Accept");
    }
    edit(head.status, fields);
    validate_edited_fields(fields, nominated);
    if (head.status == 101)
    {
        if (fields.contains("Sec-WebSocket-Accept"))
        {
            throw std::invalid_argument("managed WebSocket challenge");
        }
        if (!upgrade.empty())
        {
            fields.append("Upgrade", std::move(upgrade));
        }
        if (!accept.empty())
        {
            fields.append("Sec-WebSocket-Accept", std::move(accept));
        }
    }
    const auto type = std::find_if(
        fields.begin(),
        fields.end(),
        [](const header_field& field) { return ascii::iequals(field.name, header_names::content_type); }
    );
    if (type != fields.end())
    {
        head.content_type = std::move(type->value);
        fields.remove("Content-Type");
    }
}
} // namespace pace::http::detail
