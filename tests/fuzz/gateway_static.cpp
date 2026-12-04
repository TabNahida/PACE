// Fuzz input: a request to gateway::static_files as lines of text: "METHOD TARGET", then "Name: value" header
// fields such as Range, If-Range, If-None-Match and If-Modified-Since. The service serves a small directory tree
// under /files/; a file beside that directory and a dotfile inside it must never be served, whatever the target's
// percent-encoding, dot segments or separators.

#include <pace/gateway/services.hpp>
#include <pace/runtime/run.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <system_error>

namespace
{
constexpr std::string_view outside = "OUTSIDE-THE-ROOT";
constexpr std::string_view hidden = "HIDDEN-DOTFILE";

void write_file(const std::filesystem::path& path, std::string_view content)
{
    std::ofstream(path, std::ios::binary) << content;
}

// A directory tree in the temporary directory, created once per process.
struct tree
{
    std::filesystem::path base;
    pace::gateway::static_files service;

    static std::filesystem::path create()
    {
        auto base = std::filesystem::temp_directory_path()
                    / ("pace-fuzz-gateway-static-" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(base / "root" / "sub");
        std::filesystem::create_directories(base / "root" / "empty");
        write_file(base / "secret.txt", outside);
        write_file(base / "root" / ".secret", hidden);
        write_file(base / "root" / "index.html", "<p>index</p>");
        write_file(base / "root" / "a.txt", "0123456789abcdefghijklmnopqrstuvwxyz");
        write_file(base / "root" / "sub" / "index.html", "<p>sub</p>");
        write_file(base / "root" / "sub" / "b.json", "{\"b\": true}");
        return base;
    }

    tree()
        : base(create())
        , service("/files/", base / "root", {.cache = {.max_bytes = 4096}})
    {
    }

    tree(const tree&) = delete;
    tree& operator=(const tree&) = delete;

    ~tree()
    {
        std::error_code ignored;
        std::filesystem::remove_all(base, ignored);
    }
};

std::string_view next_line(std::string_view& text)
{
    const auto end = text.find('\n');
    auto line = text.substr(0, end);
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    if (line.ends_with('\r'))
    {
        line.remove_suffix(1);
    }
    return line;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    static const tree files;
    std::string_view text(reinterpret_cast<const char*>(data), size);
    pace::http::request incoming;
    const auto first = next_line(text);
    const auto space = first.find(' ');
    incoming.method = std::string(first.substr(0, space));
    incoming.target = space == std::string_view::npos ? "/files/" : std::string(first.substr(space + 1));
    incoming.version = "HTTP/1.1";
    while (!text.empty() && incoming.headers.size() < 16)
    {
        const auto line = next_line(text);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos)
        {
            continue;
        }
        auto value = line.substr(colon + 1);
        value.remove_prefix(std::min(value.find_first_not_of(' '), value.size()));
        incoming.headers.push_back({.name = std::string(line.substr(0, colon)), .value = std::string(value)});
    }
    pace::http::response response;
    try
    {
        response = pace::run([&]() { return files.service(std::move(incoming)); });
    }
    catch (const std::system_error&)
    {
        return 0;
    }
    catch (const std::invalid_argument&)
    {
        return 0;
    }
    if (response.body.find(outside) != std::string::npos || response.body.find(hidden) != std::string::npos)
    {
        std::fprintf(stderr, "static_files served a file outside its root or a dotfile\n");
        std::abort();
    }
    if (response.status < 200 || response.status > 599)
    {
        std::abort();
    }
    return 0;
}
