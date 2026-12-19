#pragma once
#include <pace/p2p.hpp>

namespace pace::p2p::detail
{
// One reader drives all transactions, including renewal. Application sends
// can continue using Send indications while a refresh is outstanding.
class turn_path
{
public:
    explicit turn_path(turn_server);
    udp::endpoint server, relay;
    std::vector<udp::endpoint> peers;
    task<void> allocate(udp::socket&, deadline);
    task<void> permit(udp::socket&, deadline);
    task<void> release(udp::socket&);
    task<deadline> maintain(udp::socket&);
    bool valid() const noexcept;
    std::string wrap(const udp::endpoint&, std::string_view) const;
    bool unwrap(udp::endpoint&, std::string_view&);

private:
    std::string user_, password_, realm_, nonce_, key_, id_, packet_;
    unsigned method_ = 0, retries_ = 0, challenges_ = 0;
    deadline renew_, permit_again_, expires_, permission_end_, retry_;
    deadline::clock::time_point started_{};
    void begin(unsigned method);
    std::string request(unsigned method, std::string_view id, bool remove = false) const;
    void response(std::string_view packet);
    task<void> transact(udp::socket&, deadline);
    task<void> submit(udp::socket&);
};
} // namespace pace::p2p::detail
