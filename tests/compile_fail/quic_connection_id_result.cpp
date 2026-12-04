// A QUIC connection ID generator that returns text.
// expect: QUIC connection_id: needs a const operator() returning std::vector<std::byte>
#include <pace/quic.hpp>
#include <pace/quic/custom_policies.hpp>

namespace quic = pace::quic;

struct sequential
{
#ifdef PACE_FIXED
    std::vector<std::byte> operator()() const
    {
        return std::vector<std::byte>(8, std::byte{1});
    }
#else
    std::string operator()() const
    {
        return "12345678";
    }
#endif
};

struct policies : quic::default_policies
{
    using connection_id = sequential;
};

void use(pace::io_context& io, const pace::tls::config& config)
{
    quic::basic_listener<policies> listener(io, {"127.0.0.1", 0}, config);
}
