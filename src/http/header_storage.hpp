#pragma once
#include <pace/http/header_map.hpp>

#include <cstddef>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pace::http::detail
{
// Transfer ownership without exposing storage mutators on the public container.
struct header_storage
{
    // Both views refer to the protocol decoder, never to the destination.
    static void append(header_map& fields, std::string_view name, std::string_view value)
    {
        if (std::holds_alternative<header_field>(fields.storage_))
        {
            fields.reserve(4);
        }
        auto& field = std::holds_alternative<std::monostate>(fields.storage_)
                          ? fields.storage_.emplace<header_field>()
                          : std::get<header_map::overflow>(fields.storage_).emplace_back();
        field.name = name;
        field.value = value;
    }

    static void take(header_map& fields, std::vector<header_field>& buffer) noexcept
    {
        fields.storage_.emplace<header_map::overflow>(std::move(buffer));
    }

    static void recycle(header_map& fields, std::vector<header_field>& buffer) noexcept
    {
        // Charge the reserved descriptor array as well as both strings. A
        // large number of small fields can fit within the same worker budget.
        // Fit one 16 KiB head plus descriptors, even with a large Cookie field.
        constexpr std::size_t budget = std::size_t{24} * 1024;
        if (auto* entries = std::get_if<header_map::overflow>(&fields.storage_);
            entries && entries->capacity() <= budget / sizeof(header_field))
        {
            std::size_t remaining = budget - entries->capacity() * sizeof(header_field);
            for (const auto& field : *entries)
            {
                if (field.name.capacity() > remaining || field.value.capacity() > remaining - field.name.capacity())
                {
                    return;
                }
                remaining -= field.name.capacity() + field.value.capacity();
            }
            buffer.swap(*entries);
        }
    }
};
} // namespace pace::http::detail
