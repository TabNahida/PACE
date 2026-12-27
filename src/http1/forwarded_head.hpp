#pragma once

#include <pace/http/body.hpp>
#include <pace/net/tcp.hpp>

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace pace::http1
{
// Store end-to-end field lines directly in the downstream connection's buffer.
// Only a validated final head can start a fixed-length relay.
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
        dated = false;
    }

    void append(std::string_view name, std::string_view value)
    {
        if (name.size() == 4 && (name[0] | 0x20) == 'd' && (name[1] | 0x20) == 'a' && (name[2] | 0x20) == 't'
            && (name[3] | 0x20) == 'e')
        {
            dated = true;
        }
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

    // Accept fields after a successful buffered exchange or at relay commitment.
    bool accepted = false;
    std::size_t relay_threshold = 0;
    std::optional<std::chrono::milliseconds> idle, lifetime;
    std::function<task<void>(tcp::stream&, const http::response&, std::string&, std::size_t)> relay;
    bool relaying = false;
    bool writing_downstream = false;
    // The forwarded fields carry a Date, so the server adds none.
    bool dated = false;
    // The gateway passes the last exchange's hint in and keeps the next one only on success.
    bool compact_read = false;

private:
    static constexpr std::size_t prefix_space = 160;
    std::string& bytes_;
};
} // namespace pace::http1
