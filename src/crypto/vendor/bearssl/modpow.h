#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    // Fixed-width BearSSL i31 representation, with the encoded bit length in word zero.
    void pace_vendor_i31_modpow(
        uint32_t* x,
        const uint32_t* base_mont,
        const unsigned char* e,
        size_t elen,
        const uint32_t* m,
        uint32_t m0i,
        uint32_t* t1,
        uint32_t* t2
    );
    void pace_vendor_i31_encode(void* dst, size_t len, const uint32_t* x);

#ifdef __cplusplus
}
#endif
