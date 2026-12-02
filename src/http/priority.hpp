#pragma once

#include <algorithm>
#include <string_view>

namespace pace::http
{
struct priority_parameters
{
    unsigned urgency = 3;
    bool incremental = false;
};

inline priority_parameters parse_priority(std::string_view value)
{
    priority_parameters result;
    while (!value.empty())
    {
        const auto begin = value.find_first_not_of(" \t");
        if (begin == std::string_view::npos)
        {
            break;
        }
        value.remove_prefix(begin);
        bool quoted = false;
        std::size_t end = 0;
        for (; end < value.size(); ++end)
        {
            const auto c = value[end];
            if (quoted && c == '\\' && end + 1 < value.size())
            {
                ++end;
            }
            else if (c == '"')
            {
                quoted = !quoted;
            }
            else if (c == ',' && !quoted)
            {
                break;
            }
        }
        auto member = value.substr(0, end);
        member = member.substr(0, member.find(';'));
        const auto last = member.find_last_not_of(" \t");
        member = member.substr(0, last == std::string_view::npos ? 0 : last + 1);
        if (member.size() == 3 && member.starts_with("u=") && member[2] >= '0' && member[2] <= '7')
        {
            result.urgency = static_cast<unsigned>(member[2] - '0');
        }
        else if (member == "i" || member == "i=?1")
        {
            result.incremental = true;
        }
        else if (member == "i=?0")
        {
            result.incremental = false;
        }
        value.remove_prefix(std::min(end + 1, value.size()));
    }
    return result;
}

} // namespace pace::http
