#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace pace::http1
{
// Store end-to-end field lines directly in the downstream connection's buffer.
// Framing and persistence are known only after the final body has been read.
struct forwarded_head
{
    explicit forwarded_head(std::string& buffer)
        : bytes_(buffer)
    {
        bytes_.clear();
    }

    forwarded_head(const forwarded_head&) = delete;
    forwarded_head& operator=(const forwarded_head&) = delete;

    ~forwarded_head()
    {
        if (bytes_.capacity() > 16384)
        {
            std::string{}.swap(bytes_);
        }
    }

    void begin()
    {
        bytes_.resize(prefix_space);
    }

    void append(std::string_view name, std::string_view value)
    {
        bytes_.append(name).append(": ").append(value).append("\r\n");
    }

    std::string_view finish(std::string_view prefix)
    {
        if (!accepted)
        {
            return prefix;
        }
        prefix.remove_suffix(2); // The terminating empty line belongs after the forwarded fields.
        bytes_.append("\r\n");
        if (prefix.size() > prefix_space)
        {
            bytes_.replace(0, prefix_space, prefix);
            return bytes_;
        }
        const auto start = prefix_space - prefix.size();
        std::copy(prefix.begin(), prefix.end(), bytes_.begin() + static_cast<std::ptrdiff_t>(start));
        return std::string_view(bytes_).substr(start);
    }

    // The gateway sets this only after the entire upstream exchange succeeds.
    bool accepted = false;

private:
    static constexpr std::size_t prefix_space = 128;
    std::string& bytes_;
};
} // namespace pace::http1
