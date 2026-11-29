#include "dns/configuration.hpp"

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    std::istringstream input(std::string(reinterpret_cast<const char*>(data), size));
    pace::dns::system_config config;
    pace::dns::read_resolv_conf(input, config);
    return 0;
}
