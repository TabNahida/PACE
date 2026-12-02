#include "http_client/upgrade.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    pace::http::upgrade_cache cache;
    const auto origin = pace::http::http_url::parse_url("https://pace.test/");
    cache.observe(origin, {{"alt-svc", std::string(reinterpret_cast<const char*>(data), size)}});
    (void)cache.alternatives(pace::http::upgrade_cache::key(origin));
    return 0;
}
