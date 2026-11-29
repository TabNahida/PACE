#include "dns/configuration.hpp"

#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    std::istringstream input(std::string(reinterpret_cast<const char*>(data), size));
    (void)pace::dns::read_hosts(input, "fixture.test", pace::dns::family::any);
    return 0;
}
