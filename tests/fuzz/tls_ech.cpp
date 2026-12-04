#include "tls/ech_client.hpp"

#include <system_error>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    using namespace pace::tls;
    const std::span<const std::byte> input(reinterpret_cast<const std::byte*>(data), size);
    static const ech_keys keys{std::make_shared<ech_key>(1, "public.example", 64, std::array<std::byte, 32>{})};
    try
    {
        (void)select_ech(input);
    }
    catch (const std::system_error&)
    {
    }
    try
    {
        ech_frontend frontend(keys);
        (void)frontend.open(input);
    }
    catch (const std::runtime_error&)
    {
    }
    return 0;
}
