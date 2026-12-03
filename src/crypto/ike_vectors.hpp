#pragma once

#include <pace/crypto/key_exchange.hpp>

namespace pace::crypto::ike_vectors
{
// Fixed private values for known-answer tests of the production exchange path.
exchange_result modp2048(bytes private_value, bytes peer_share);
secret_buffer ecp(ike_group named_group, bytes private_value, bytes peer_share);
} // namespace pace::crypto::ike_vectors
