#pragma once

#include <array>
#include <cstddef>
#include <ctime>
#include <string>
#include <string_view>

namespace pace::http
{
// The Date field of a server response (RFC 9110 section 6.6.1), formatted once per second and thread. A response
// costs one read of the coarse wall clock and a comparison.
class date_field
{
public:
    /// "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n" for the current second. Valid until the thread's next call.
    [[nodiscard]] static std::string_view line() noexcept
    {
        auto& cache = current();
        return {cache.text_.data(), cache.text_.size()};
    }

    // Record the exact second of the line appended to an HTTP/1 head.
    static std::time_t append(std::string& head, std::time_t now = std::time(nullptr))
    {
        const auto& cache = current(now);
        head.append(cache.text_.data(), cache.text_.size());
        return now;
    }

    // A cached HTTP/1 head ends in our Date line and a blank line. Replace
    // only the fixed-width value, including when the wall clock goes back.
    static std::string_view refresh_http1(
        std::string& head,
        std::time_t& second,
        std::time_t now = std::time(nullptr)
    ) noexcept
    {
        constexpr auto suffix = length + 4; // IMF-fixdate and two CRLFs
        if (now != second && head.size() >= prefix + suffix)
        {
            const auto& cache = current(now);
            std::char_traits<char>::copy(head.data() + (head.size() - suffix), cache.text_.data() + prefix, length);
            second = now;
        }
        return head;
    }

    /// The field value alone, an IMF-fixdate. Pass the same second used to
    /// validate a response head. Valid until the thread's next call.
    [[nodiscard]] static std::string_view value(std::time_t now = std::time(nullptr)) noexcept
    {
        return {current(now).text_.data() + prefix, length};
    }

    /// Writes the IMF-fixdate of `seconds` since the Unix epoch into the 29 bytes at `out`.
    static void format(std::time_t seconds, char* out) noexcept
    {
        constexpr std::string_view days = "ThuFriSatSunMonTueWed";
        constexpr std::string_view months = "JanFebMarAprMayJunJulAugSepOctNovDec";
        const auto total = static_cast<long long>(seconds);
        auto day = total / 86400;
        auto second = total % 86400;
        if (second < 0)
        {
            second += 86400;
            --day;
        }
        const auto weekday = static_cast<std::size_t>(((day % 7) + 7) % 7);
        // Days since the epoch to a civil date (the proleptic Gregorian calendar, eras of 400 years).
        const auto shifted = day + 719468;
        const auto era = (shifted >= 0 ? shifted : shifted - 146096) / 146097;
        const auto day_of_era = shifted - era * 146097;
        const auto year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
        const auto day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
        const auto shifted_month = (5 * day_of_year + 2) / 153;
        const auto day_of_month = day_of_year - (153 * shifted_month + 2) / 5 + 1;
        const auto month = shifted_month < 10 ? shifted_month + 3 : shifted_month - 9;
        const auto year = year_of_era + era * 400 + (month <= 2 ? 1 : 0);
        const auto digits = [&out](long long number, int count)
        {
            for (int index = count - 1; index >= 0; --index)
            {
                out[index] = static_cast<char>('0' + number % 10);
                number /= 10;
            }
            out += count;
        };
        const auto text = [&out](std::string_view part)
        {
            for (const char c : part)
            {
                *out++ = c;
            }
        };
        text(days.substr(weekday * 3, 3));
        text(", ");
        digits(day_of_month, 2);
        text(" ");
        text(months.substr(static_cast<std::size_t>(month - 1) * 3, 3));
        text(" ");
        digits(year, 4);
        text(" ");
        digits(second / 3600, 2);
        text(":");
        digits(second / 60 % 60, 2);
        text(":");
        digits(second % 60, 2);
        text(" GMT");
    }

private:
    static constexpr std::size_t prefix = 6, length = 29;

    static date_field& current(std::time_t now = std::time(nullptr)) noexcept
    {
        thread_local date_field cache;
        if (now != cache.second_)
        {
            cache.second_ = now;
            format(now, cache.text_.data() + prefix);
        }
        return cache;
    }

    std::time_t second_ = -1;
    std::array<char, prefix + length + 2> text_{'D', 'a', 't', 'e', ':', ' ', 'T', 'h', 'u', ',',  ' ', '0', '1',
                                                ' ', 'J', 'a', 'n', ' ', '1', '9', '7', '0', ' ',  '0', '0', ':',
                                                '0', '0', ':', '0', '0', ' ', 'G', 'M', 'T', '\r', '\n'};
};
} // namespace pace::http
