#pragma once

#include <pace/crypto/key_exchange.hpp>
#include "crypto/bytes.hpp"

namespace pace::crypto::ike_vectors
{
// Fixed private values for known-answer tests of the production exchange path.
exchange_result modp2048(detail::bytes private_value, detail::bytes peer_share);
secret_buffer ecp(ike_group named_group, detail::bytes private_value, detail::bytes peer_share);
} // namespace pace::crypto::ike_vectors
