#include <pace/http/header_map.hpp>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <stdexcept>

namespace
{
thread_local std::size_t allocations = 0;
thread_local bool counting = false;
} // namespace

void* operator new(std::size_t size)
{
    if (auto* memory = std::malloc(size ? size : 1))
    {
        allocations += counting;
        return memory;
    }
    throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

namespace
{
using namespace pace::http;
using clock_type = std::chrono::steady_clock;

struct parse_failure
{
    unsigned status;
};

std::string_view trim(std::string_view text) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
    {
        text.remove_suffix(1);
    }
    return text;
}

bool token_char(unsigned char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
           || std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
}

bool valid_token(std::string_view text) noexcept
{
    return !text.empty() && std::all_of(text.begin(), text.end(), token_char);
}

bool valid_value(std::string_view text) noexcept
{
    return std::all_of(text.begin(), text.end(), [](unsigned char c) { return c == '\t' || (c >= 0x20 && c != 0x7f); });
}

header_field parse_field(std::string_view line)
{
    const auto colon = line.find(':');
    if (colon == std::string_view::npos)
    {
        throw parse_failure{400};
    }
    const auto name = line.substr(0, colon);
    const auto value = trim(line.substr(colon + 1));
    if (!valid_token(name) || !valid_value(value))
    {
        throw parse_failure{400};
    }
    return {std::string(name), std::string(value)};
}

void parse_fields(header_map& fields, std::string_view text, std::size_t maximum)
{
    // Count delimiters once instead of repeatedly growing and moving owned fields.
    fields.reserve(std::min(maximum, static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'))));
    while (!text.empty())
    {
        const auto end = text.find("\r\n");
        if (end == std::string_view::npos || end == 0)
        {
            throw parse_failure{400};
        }
        if (fields.size() >= maximum)
        {
            throw parse_failure{431};
        }
        fields.push_back(parse_field(text.substr(0, end)));
        text.remove_prefix(end + 2);
    }
}

template <class Work>
void measure(std::string_view name, std::size_t size, Work work)
{
    constexpr unsigned warmup = 2048;
    constexpr unsigned iterations = 65536;
    std::size_t checksum = 0;
    for (unsigned i = 0; i < warmup; ++i)
    {
        checksum += work(i);
    }
    const auto start = clock_type::now();
    for (unsigned i = warmup; i < warmup + iterations; ++i)
    {
        checksum += work(i);
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(clock_type::now() - start).count();
    std::cout << name << ',' << size << ',' << iterations << ',' << elapsed / iterations << ',' << checksum << '\n';
}

void http_headers()
{
    const std::string small = "Host: localhost\r\nAccept: */*\r\n";
    const std::string typical =
        small
        + "Connection: keep-alive\r\n"
          "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Safari/537.36\r\n"
          "Accept-Encoding: gzip, deflate, br\r\nAccept-Language: en-US,en;q=0.9\r\n"
          "Cache-Control: no-cache\r\nCookie: session=abcdefghijklmnopqrstuvwxyz0123456789\r\n";
    auto many = typical;
    for (unsigned i = 0; i < 56; ++i)
    {
        many += "X-Benchmark-" + std::to_string(i) + ": abcdefghijklmnopqrstuvwxyz0123456789\r\n";
    }
    for (const auto& [count, text] : {std::pair{2U, small}, {8U, typical}, {64U, many}})
    {
        allocations = 0;
        {
            counting = true;
            header_map fields;
            parse_fields(fields, text, count);
            counting = false;
        }
        std::cout << "storage," << count << ',' << sizeof(header_map) << ',' << allocations << '\n';
        measure(
            "http1-fields",
            count,
            [&](unsigned)
            {
                header_map fields;
                parse_fields(fields, text, count);
                if (fields.size() != count)
                {
                    throw std::runtime_error("wrong number of HTTP/1 fields");
                }
                return fields.back().value.size();
            }
        );
    }
}
} // namespace

int main()
{
    http_headers();
}
