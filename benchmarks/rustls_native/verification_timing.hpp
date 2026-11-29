#pragma once
#include <chrono>

namespace verification_timing
{
using clock = std::chrono::steady_clock;
inline clock::duration leaf{}, chain{}, hostname{}, issuer{}, signature{}, kx{}, agreement{}, kem{}, transcript{};
inline bool client_finish = false;

struct timer
{
    clock::duration& total;
    clock::time_point start = clock::now();

    ~timer()
    {
        if (client_finish)
        {
            total += clock::now() - start;
        }
    }
};
} // namespace verification_timing
