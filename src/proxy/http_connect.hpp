#pragma once

#include <algorithm>
#include <string_view>
#include <system_error>

namespace pace::proxy
{
[[noreturn]] inline void invalid_connect_head()
{
    throw std::system_error(std::make_error_code(std::errc::protocol_error), "invalid CONNECT response");
}

inline unsigned connect_status(std::string_view head)
{
    auto field_byte = [](unsigned char c) { return c == '\t' || (c >= 0x20 && c != 0x7f); };
    auto token_byte = [](unsigned char c)
    {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
               || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
    };
    auto line = head.substr(0, head.find("\r\n"));
    if ((!line.starts_with("HTTP/1.1 ") && !line.starts_with("HTTP/1.0 ")) || line.size() < 12 || line[9] < '1'
        || line[9] > '5' || line[10] < '0' || line[10] > '9' || line[11] < '0' || line[11] > '9'
        || (line.size() > 12 && (line[12] != ' ' || !std::all_of(line.begin() + 13, line.end(), field_byte)))
        || !head.ends_with("\r\n\r\n"))
    {
        invalid_connect_head();
    }
    const auto status = static_cast<unsigned>((line[9] - '0') * 100 + (line[10] - '0') * 10 + line[11] - '0');
    head.remove_prefix(line.size() + 2);
    while (head != "\r\n")
    {
        const auto end = head.find("\r\n");
        line = head.substr(0, end);
        const auto colon = line.find(':');
        if (end == std::string_view::npos || colon == 0 || colon == std::string_view::npos
            || !std::all_of(line.begin(), line.begin() + colon, token_byte)
            || !std::all_of(line.begin() + colon + 1, line.end(), field_byte))
        {
            invalid_connect_head();
        }
        head.remove_prefix(end + 2);
    }
    return status;
}
} // namespace pace::proxy
