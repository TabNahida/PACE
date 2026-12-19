#pragma once

#include "p2p/stun.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <string_view>

namespace pace::p2p::detail
{
// RFC 7675 section 5.1. Only an authenticated response matching a still-live
// request can renew consent. Never reuse a transaction or extend on a request.
class consent
{
public:
    using time_point = deadline::clock::time_point;

    explicit consent(time_point confirmed)
        : expires_(confirmed + lifetime)
        , next_(confirmed + interval())
    {
    }

    [[nodiscard]] bool valid(time_point now) const noexcept
    {
        return now < expires_;
    }

    [[nodiscard]] deadline wake() const noexcept
    {
        return deadline(std::min(next_, expires_));
    }

    std::string issue(time_point now)
    {
        if (now < next_ || !valid(now))
        {
            return {};
        }
        auto id = random_id(12);
        pending_[cursor_] = {id, now + lifetime};
        cursor_ = (cursor_ + 1) % pending_.size();
        next_ = now + interval();
        return id;
    }

    bool confirm(std::string_view id, time_point now, bool forbidden)
    {
        if (!valid(now) || id.size() != 12)
        {
            return false;
        }
        for (auto& entry : pending_)
        {
            if (entry.id == id && now < entry.until)
            {
                entry.id.clear();
                expires_ = forbidden ? now : now + lifetime;
                return true;
            }
        }
        return false;
    }

private:
    static std::chrono::milliseconds interval()
    {
        const auto bytes = random_id(2);
        const auto n = static_cast<unsigned char>(bytes[0]) * 256u + static_cast<unsigned char>(bytes[1]);
        return std::chrono::milliseconds(4000 + (n * 2001u >> 16));
    }

    struct transaction
    {
        std::string id;
        time_point until{};
    };

    static constexpr auto lifetime = std::chrono::seconds(30);
    // At most eight live transactions at the four-second minimum interval.
    std::array<transaction, 8> pending_{};
    std::size_t cursor_ = 0;
    time_point expires_, next_;
};
} // namespace pace::p2p::detail
