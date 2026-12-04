#include <pace/crypto/primitives.hpp>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

namespace
{
constexpr std::size_t workers = 4;
constexpr std::size_t count = 4096;
constexpr std::size_t chunk = 8;
constexpr std::size_t small_body = 4096;
constexpr std::size_t large_body = 65536;

struct alignas(64) partition
{
    std::atomic<std::size_t> cursor{0};
    std::uint64_t checksum{};
};

void measure(bool skew, bool steal)
{
    const std::vector<std::byte> body(large_body, std::byte{0x44});
    std::vector<partition> lanes(workers);
    std::vector<std::jthread> threads;
    threads.reserve(workers);
    std::barrier start(static_cast<std::ptrdiff_t>(workers + 1));
    std::barrier finish(static_cast<std::ptrdiff_t>(workers + 1));
    for (std::size_t worker = 0; worker < workers; ++worker)
    {
        threads.emplace_back(
            [&, worker]
            {
                std::uint64_t sum = 0;
                const auto process = [&](std::size_t lane)
                {
                    auto& cursor = lanes[lane].cursor;
                    const auto limit = count / workers;
                    for (auto index = cursor.fetch_add(chunk, std::memory_order_relaxed); index < limit;
                         index = cursor.fetch_add(chunk, std::memory_order_relaxed))
                    {
                        for (std::size_t item = index; item < index + chunk; ++item)
                        {
                            const bool large = skew ? lane == 0 : item % 4 == 0;
                            const auto digest = pace::crypto::digest(
                                pace::crypto::hash::sha256,
                                std::span<const std::byte>(body).first(large ? large_body : small_body)
                            );
                            sum += std::to_integer<std::uint64_t>(digest.front());
                        }
                    }
                };
                start.arrive_and_wait();
                process(worker);
                if (steal)
                {
                    for (std::size_t other = 1; other < workers; ++other)
                    {
                        process((worker + other) % workers);
                    }
                }
                lanes[worker].checksum = sum;
                finish.arrive_and_wait();
            }
        );
    }

    const auto begin = std::chrono::steady_clock::now();
    start.arrive_and_wait();
    finish.arrive_and_wait();
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    std::uint64_t checksum = 0;
    for (const auto& lane : lanes)
    {
        checksum += lane.checksum;
    }
    std::cout << (skew ? "skewed" : "even") << ',' << (steal ? "steal" : "pinned") << ',' << workers << ',' << count
              << ',' << elapsed << ',' << checksum << '\n';
}
} // namespace

int main()
{
    std::cout << "distribution,mode,workers,bodies,ms,checksum\n";
    for (unsigned trial = 0; trial < 6; ++trial)
    {
        for (const bool skew : {false, true})
        {
            measure(skew, trial % 2 != 0);
            measure(skew, trial % 2 == 0);
        }
    }
}
