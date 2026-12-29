#include <pace/http/header_map.hpp>
#include <pace/http/url.hpp>

#include <cstdint>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http::header_map fields;
    std::vector<pace::http::header_field> expected;
    std::string_view input(reinterpret_cast<const char*>(data), size);
    const auto roundtrip = pace::http::percent_decode(pace::http::percent_encode(input));
    if (!roundtrip || *roundtrip != input)
    {
        std::abort();
    }
    (void)pace::http::percent_decode(input);
    (void)pace::http::parse_query(input, 128);
    (void)pace::http::url::parse(input);
    while (!input.empty() && expected.size() < 128)
    {
        const auto line = input.substr(0, input.find('\n'));
        input.remove_prefix(std::min(line.size() + 1, input.size()));
        const auto colon = line.find(':');
        const auto name = line.substr(0, colon);
        const auto value = colon == line.npos ? std::string_view{} : line.substr(colon + 1);
        fields.push_back({std::string(name), std::string(value)});
        expected.push_back({std::string(name), std::string(value)});
    }
    auto copy = fields;
    if (pace::http::cookie(copy, "session") != pace::http::cookie(fields, "session"))
    {
        std::abort();
    }
    for (const auto& field : expected)
    {
        const auto match = std::find_if(
            expected.begin(),
            expected.end(),
            [&](const auto& candidate) { return pace::ascii::iequals(candidate.name, field.name); }
        );
        if (copy.find(field.name) != copy.begin() + (match - expected.begin()))
        {
            std::abort();
        }
    }
    copy.erase_if([](const auto& field) { return field.value.empty(); });
    std::erase_if(expected, [](const auto& field) { return field.value.empty(); });
    if (!std::equal(
            copy.begin(),
            copy.end(),
            expected.begin(),
            expected.end(),
            [](const auto& a, const auto& b) { return a.name == b.name && a.value == b.value; }
        ))
    {
        std::abort();
    }
    return 0;
}
