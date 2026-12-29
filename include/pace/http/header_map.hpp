#pragma once

#include <pace/runtime/ascii.hpp>

#include <algorithm>
#include <initializer_list>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pace::http
{
/// An owned field with its original name spelling.
struct header_field
{
    std::string name{};
    std::string value{};
    /// Preserve the HPACK/QPACK never-indexed instruction when forwarding this field.
    bool never_index = false;
};

/// Frequently used, pre-folded field names for lookup.
struct header_names
{
    struct folded_name
    {
        std::string_view text;

        constexpr operator std::string_view() const noexcept
        {
            return text;
        }
    };

    static constexpr folded_name host{"host"};
    static constexpr folded_name content_type{"content-type"};
    static constexpr folded_name content_length{"content-length"};
    static constexpr folded_name connection{"connection"};
    static constexpr folded_name transfer_encoding{"transfer-encoding"};
    static constexpr folded_name set_cookie{"set-cookie"};
};

namespace detail
{
struct header_storage;
} // namespace detail

/// Contiguous, ordered fields. The first field fits inside the map.
class header_map
{
    friend struct detail::header_storage;
    using overflow = std::vector<header_field>;
    std::variant<std::monostate, header_field, overflow> storage_;

public:
    header_map() = default;

    header_map(std::initializer_list<header_field> fields)
    {
        reserve(fields.size());
        for (const auto& field : fields)
        {
            push_back(field);
        }
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        if (const auto* fields = std::get_if<overflow>(&storage_))
        {
            return fields->size();
        }
        return std::holds_alternative<header_field>(storage_) ? 1 : 0;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return size() == 0;
    }

    [[nodiscard]] const header_field* begin() const noexcept
    {
        if (const auto* fields = std::get_if<overflow>(&storage_))
        {
            return fields->data();
        }
        return std::get_if<header_field>(&storage_);
    }

    [[nodiscard]] const header_field* end() const noexcept
    {
        return begin() + size();
    }

    [[nodiscard]] header_field* begin() noexcept
    {
        if (auto* fields = std::get_if<overflow>(&storage_))
        {
            return fields->data();
        }
        return std::get_if<header_field>(&storage_);
    }

    [[nodiscard]] header_field* end() noexcept
    {
        return begin() + size();
    }

    [[nodiscard]] const header_field& operator[](std::size_t index) const noexcept
    {
        return begin()[index];
    }

    [[nodiscard]] header_field& operator[](std::size_t index) noexcept
    {
        return begin()[index];
    }

    [[nodiscard]] header_field& front() noexcept
    {
        return *begin();
    }

    [[nodiscard]] const header_field& front() const noexcept
    {
        return *begin();
    }

    [[nodiscard]] const header_field& back() const noexcept
    {
        return end()[-1];
    }

    [[nodiscard]] header_field& back() noexcept
    {
        return end()[-1];
    }

    void clear() noexcept
    {
        storage_.emplace<std::monostate>();
    }

    void reserve(std::size_t capacity)
    {
        if (capacity <= 1)
        {
            return;
        }
        if (auto* fields = std::get_if<overflow>(&storage_))
        {
            fields->reserve(capacity);
            return;
        }
        overflow fields;
        fields.reserve(capacity);
        if (auto* first = std::get_if<header_field>(&storage_))
        {
            fields.push_back(std::move(*first));
        }
        storage_.emplace<overflow>(std::move(fields));
    }

    void push_back(header_field field)
    {
        if (std::holds_alternative<std::monostate>(storage_))
        {
            storage_.emplace<header_field>(std::move(field));
            return;
        }
        if (std::holds_alternative<header_field>(storage_))
        {
            reserve(4);
        }
        std::get<overflow>(storage_).push_back(std::move(field));
    }

    /// Add one more value, preserving the field's spelling and order.
    void append(std::string name, std::string value)
    {
        push_back({std::move(name), std::move(value)});
    }

    /// Keep the first matching position and any never-index instruction.
    void set(std::string name, std::string value)
    {
        auto* first = std::find_if(begin(), end(), [&](const auto& field) { return ascii::iequals(field.name, name); });
        if (first == end())
        {
            append(std::move(name), std::move(value));
            return;
        }
        bool sensitive = first->never_index;
        if (auto* fields = std::get_if<overflow>(&storage_))
        {
            auto rest = fields->begin() + (first - fields->data()) + 1;
            auto last = std::remove_if(
                rest,
                fields->end(),
                [&](const auto& field)
                {
                    if (!ascii::iequals(field.name, name))
                    {
                        return false;
                    }
                    sensitive |= field.never_index;
                    return true;
                }
            );
            fields->erase(last, fields->end());
        }
        *first = {std::move(name), std::move(value), sensitive};
    }

    /// Remove every matching field. The lookup key may refer to a field in this map.
    std::size_t remove(std::string_view name) noexcept
    {
        const auto* first = find(name);
        if (first == end())
        {
            return 0;
        }
        auto* fields = std::get_if<overflow>(&storage_);
        if (!fields)
        {
            clear();
            return 1;
        }
        auto out = fields->begin() + (first - fields->data());
        const auto key = std::move(out->name);
        for (auto it = out + 1; it != fields->end(); ++it)
        {
            if (!ascii::iequals(it->name, key))
            {
                *out++ = std::move(*it);
            }
        }
        const auto count = static_cast<std::size_t>(fields->end() - out);
        fields->erase(out, fields->end());
        return count;
    }

    [[nodiscard]] bool contains(std::string_view name) const noexcept
    {
        const auto* match = find(name);
        return match != end();
    }

    /// Borrow every matching value separately. Only the map must outlive the view.
    [[nodiscard]] auto get_all(std::string_view name) const noexcept
    {
        const auto* first = find(name);
        // Borrow the key from the first hit so the caller may pass a temporary.
        const auto key = first == end() ? std::string_view{} : std::string_view(first->name);
        return std::ranges::subrange(first, end())
               | std::views::filter([key](const auto& field) { return ascii::iequals(field.name, key); })
               | std::views::transform([](const auto& field) { return std::string_view(field.value); });
    }

    template <class Predicate>
    void erase_if(Predicate predicate)
    {
        if (auto* fields = std::get_if<overflow>(&storage_))
        {
            std::erase_if(*fields, std::move(predicate));
        }
        else if (const auto* first = std::get_if<header_field>(&storage_); first && predicate(*first))
        {
            clear();
        }
    }

    /// First matching field (including an empty value), or end().
    [[nodiscard]] const header_field* find(std::string_view name) const noexcept
    {
        return std::find_if(begin(), end(), [name](const auto& field) { return ascii::iequals(field.name, name); });
    }

    /// Lookup with the comparison key already folded to lowercase.
    [[nodiscard]] const header_field* find(header_names::folded_name name) const noexcept
    {
        return std::find_if(
            begin(),
            end(),
            [name](const auto& field)
            {
                return field.name.size() == name.text.size()
                       && std::equal(
                           field.name.begin(),
                           field.name.end(),
                           name.text.begin(),
                           [](char a, char b) { return ascii::to_lower(a) == b; }
                       );
            }
        );
    }

    /// Borrow the first value for name, or an empty view for a missing field.
    [[nodiscard]] std::string_view get(std::string_view name) const noexcept
    {
        const auto* field = find(name);
        return field == end() ? std::string_view{} : std::string_view(field->value);
    }
};
} // namespace pace::http
