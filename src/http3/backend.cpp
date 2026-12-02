#include "http3/backend.hpp"

namespace pace::http3::wire
{
connection_error::connection_error(std::uint64_t value, const char* message)
    : http::protocol_error(message)
    , code(value)
{
}
} // namespace pace::http3::wire
