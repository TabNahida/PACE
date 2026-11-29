#pragma once
#include "quic/driver.hpp"
#ifdef PACE_QUIC_DUAL_DRIVER
namespace pace::quic_ossl
{
using quic::role;
using quic::stream_type;
struct quic_driver;
#include <pace/quic/detail/handles.inc>

struct quic_driver
{
    static void wake(connection&);
};
} // namespace pace::quic_ossl

namespace pace::quic_ng
{
using quic::role;
using quic::stream_type;
struct quic_driver;
// The same declarations again, for the second backend namespace.
#include <pace/quic/detail/handles.inc> // NOLINT(readability-duplicate-include)

struct quic_driver
{
    static void wake(connection&);
};
} // namespace pace::quic_ng
#endif
