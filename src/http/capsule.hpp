#pragma once

#include <pace/http/types.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <stdexcept>

namespace pace::http
{
inline constexpr std::size_t capsule_payload_limit = 65528;
inline constexpr std::uint64_t datagram_capsule = 0;
// The largest value a variable-length integer holds (RFC 9000 section 16): 2^62 - 1.
inline constexpr std::uint64_t max_varint = (std::uint64_t{1} << 62) - 1;

struct capsule_error : protocol_error
{
    using protocol_error::protocol_error;
};

inline std::size_t varint_size(std::uint64_t value)
{
    if (value < (1ULL << 6))
    {
        return 1;
    }
    if (value < (1ULL << 14))
    {
        return 2;
    }
    return value < (1ULL << 30) ? 4 : 8;
}

inline std::size_t varint_size(char first)
{
    return std::size_t{1} << (static_cast<unsigned char>(first) >> 6);
}

// Throws std::invalid_argument above max_varint, whose top two bits the length marker would overwrite. Callers that
// take values from an application check them first; values read from the wire always fit.
inline void append_varint(std::string& output, std::uint64_t value)
{
    if (value > max_varint) [[unlikely]]
    {
        throw std::invalid_argument("HTTP variable-length integer out of range");
    }
    const auto size = varint_size(value);
    const auto start = output.size();
    output.resize(start + size);
    for (std::size_t i = size; i > 0; --i)
    {
        output[start + i - 1] = static_cast<char>(value & 0xff);
        value >>= 8;
    }
    output[start] = static_cast<char>(static_cast<unsigned char>(output[start]) | ((std::bit_width(size) - 1) << 6));
}

inline std::optional<std::uint64_t> take_varint(std::string_view& input)
{
    if (input.empty() || input.size() < varint_size(input.front()))
    {
        return {};
    }
    const auto size = varint_size(input.front());
    std::uint64_t result = static_cast<unsigned char>(input.front()) & 0x3f;
    for (std::size_t i = 1; i < size; ++i)
    {
        result = (result << 8) | static_cast<unsigned char>(input[i]);
    }
    input.remove_prefix(size);
    return result;
}

// A known type retains only its own value. Unknown values are skipped incrementally.
class capsule_parser
{
public:
    using type_filter = bool (*)(std::uint64_t);

    explicit capsule_parser(type_filter accepts = is_datagram)
        : accepts_(accepts)
    {
    }

    template <class Dispatch>
    void feed(std::string_view input, Dispatch dispatch)
    {
        while (!input.empty())
        {
            if (phase_ != phase::value)
            {
                const auto size = used_ ? varint_size(header_.front()) : varint_size(input.front());
                const auto count = std::min(size - used_, input.size());
                std::copy_n(input.begin(), count, header_.begin() + static_cast<std::ptrdiff_t>(used_));
                input.remove_prefix(count);
                used_ += count;
                if (used_ != size)
                {
                    break;
                }
                auto encoded = std::string_view(header_.data(), size);
                const auto parsed = take_varint(encoded);
                if (!parsed)
                {
                    throw std::logic_error("incomplete capsule varint"); // Unreachable: header_ holds `size` bytes.
                }
                const auto value = *parsed;
                used_ = 0;
                if (phase_ == phase::type)
                {
                    type_ = value;
                    phase_ = phase::length;
                    continue;
                }
                collect_ = accepts_(type_) || (extra_ && extra_(type_));
                if (collect_ && value > capsule_payload_limit)
                {
                    throw capsule_error("HTTP capsule exceeds the payload limit");
                }
                remaining_ = value;
                phase_ = phase::value;
            }
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, input.size()));
            if (collect_)
            {
                value_.append(input.substr(0, count));
            }
            input.remove_prefix(count);
            remaining_ -= count;
            if (!remaining_)
            {
                phase_ = phase::type;
                if (collect_)
                {
                    dispatch(type_, std::exchange(value_, {}));
                }
            }
        }
    }

    void finish() const
    {
        if (!idle())
        {
            throw capsule_error("truncated HTTP capsule");
        }
    }

    // Between capsules: no part of a capsule is buffered.
    [[nodiscard]] bool idle() const noexcept
    {
        return phase_ == phase::type && !used_;
    }

    // Also collect the capsule types `extra` selects, from the next capsule on.
    void accept(type_filter extra) noexcept
    {
        extra_ = extra;
    }

private:
    static bool is_datagram(std::uint64_t type)
    {
        return type == datagram_capsule;
    }

    type_filter accepts_;
    type_filter extra_ = nullptr;
    bool collect_ = false;
    enum class phase
    {
        type,
        length,
        value
    };
    phase phase_ = phase::type;
    std::array<char, 8> header_{};
    std::size_t used_ = 0;
    std::uint64_t type_ = 0, remaining_ = 0;
    std::string value_;
};
} // namespace pace::http
