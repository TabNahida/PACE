/*
 * Copyright (c) 2016 Thomas Pornin <pornin@bolet.org>
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/* PACE adaptation of BearSSL 0.6's fixed-width i31 exponentiation and export.
 * Source: https://bearssl.org/bearssl-0.6.tar.gz
 * See LICENSE.txt. The public base is supplied already in Montgomery form.
 */
#include "modpow.h"

#include <string.h>

#define MUL31(x, y) ((uint64_t)(x) * (uint64_t)(y))
#define MUL31_lo(x, y) (((uint32_t)(x) * (uint32_t)(y)) & (uint32_t)0x7FFFFFFF)

static inline uint32_t NOT(uint32_t ctl)
{
    return ctl ^ 1;
}

/* PACE: prevent the compiler from turning an all-or-nothing mask into a branch. */
static inline uint32_t selection_mask(uint32_t ctl)
{
    volatile uint32_t mask = -ctl;
    return mask;
}

static inline uint32_t NEQ(uint32_t x, uint32_t y)
{
    uint32_t q;

    q = x ^ y;
    return (q | -q) >> 31;
}

static inline void br_i31_zero(uint32_t* x, uint32_t bit_len)
{
    *x++ = bit_len;
    memset(x, 0, ((bit_len + 31) >> 5) * sizeof *x);
}

static inline void br_enc32be(void* dst, uint32_t x)
{
    unsigned char* buf;

    buf = dst;
    buf[0] = (unsigned char)(x >> 24);
    buf[1] = (unsigned char)(x >> 16);
    buf[2] = (unsigned char)(x >> 8);
    buf[3] = (unsigned char)x;
}

static void br_ccopy(uint32_t ctl, void* dst, const void* src, size_t len)
{
    unsigned char* d;
    const unsigned char* s;

    d = dst;
    s = src;
    uint32_t mask = selection_mask(ctl);
    while (len-- > 0)
    {
        uint32_t x, y;

        x = *s++;
        y = *d;
        *d = (unsigned char)(y ^ (mask & (x ^ y)));
        d++;
    }
}

static uint32_t br_i31_sub(uint32_t* a, const uint32_t* b, uint32_t ctl)
{
    uint32_t cc;
    size_t u, m;

    uint32_t mask = selection_mask(ctl);
    cc = 0;
    m = (a[0] + 63) >> 5;
    for (u = 1; u < m; u++)
    {
        uint32_t aw, bw, naw;

        aw = a[u];
        bw = b[u];
        naw = aw - bw - cc;
        cc = naw >> 31;
        a[u] = aw ^ (mask & ((naw & 0x7FFFFFFF) ^ aw));
    }
    return cc;
}

static void br_i31_montymul(uint32_t* d, const uint32_t* x, const uint32_t* y, const uint32_t* m, uint32_t m0i)
{
    size_t len, len4, u, v;
    uint64_t dh;

    len = (m[0] + 31) >> 5;
    len4 = len & ~(size_t)3;
    br_i31_zero(d, m[0]);
    dh = 0;
    for (u = 0; u < len; u++)
    {
        uint32_t f, xu;
        uint64_t r, zh;

        xu = x[u + 1];
        f = MUL31_lo((d[1] + MUL31_lo(x[u + 1], y[1])), m0i);

        r = 0;
        for (v = 0; v < len4; v += 4)
        {
            uint64_t z;

            z = (uint64_t)d[v + 1] + MUL31(xu, y[v + 1]) + MUL31(f, m[v + 1]) + r;
            r = z >> 31;
            d[v + 0] = (uint32_t)z & 0x7FFFFFFF;
            z = (uint64_t)d[v + 2] + MUL31(xu, y[v + 2]) + MUL31(f, m[v + 2]) + r;
            r = z >> 31;
            d[v + 1] = (uint32_t)z & 0x7FFFFFFF;
            z = (uint64_t)d[v + 3] + MUL31(xu, y[v + 3]) + MUL31(f, m[v + 3]) + r;
            r = z >> 31;
            d[v + 2] = (uint32_t)z & 0x7FFFFFFF;
            z = (uint64_t)d[v + 4] + MUL31(xu, y[v + 4]) + MUL31(f, m[v + 4]) + r;
            r = z >> 31;
            d[v + 3] = (uint32_t)z & 0x7FFFFFFF;
        }
        for (; v < len; v++)
        {
            uint64_t z;

            z = (uint64_t)d[v + 1] + MUL31(xu, y[v + 1]) + MUL31(f, m[v + 1]) + r;
            r = z >> 31;
            d[v] = (uint32_t)z & 0x7FFFFFFF;
        }

        zh = dh + r;
        d[len] = (uint32_t)zh & 0x7FFFFFFF;
        dh = zh >> 31;
    }

    /*
     * We must write back the bit length because it was overwritten in
     * the loop (not overwriting it would require a test in the loop,
     * which would yield bigger and slower code).
     */
    d[0] = m[0];

    /*
     * d[] may still be greater than m[] at that point; notably, the
     * 'dh' word may be non-zero.
     */
    br_i31_sub(d, m, NEQ(dh, 0) | NOT(br_i31_sub(d, m, 0)));
}

void pace_vendor_i31_modpow(
    uint32_t* x,
    const uint32_t* base_mont,
    const unsigned char* e,
    size_t elen,
    const uint32_t* m,
    uint32_t m0i,
    uint32_t* t1,
    uint32_t* t2
)
{
    size_t mlen;
    uint32_t k;

    /*
     * 'mlen' is the length of m[] expressed in bytes (including
     * the "bit length" first field).
     */
    mlen = ((m[0] + 63) >> 5) * sizeof m[0];

    /*
     * Throughout the algorithm:
     * -- t1[] is in Montgomery representation; it contains x, x^2,
     * x^4, x^8...
     * -- The result is accumulated, in normal representation, in
     * the x[] array.
     * -- t2[] is used as destination buffer for each multiplication.
     *
     * Note that there is no need to call br_i31_from_monty().
     */
    /* PACE: the base is public and was converted by the caller. */
    memcpy(t1, base_mont, mlen);
    br_i31_zero(x, m[0]);
    x[1] = 1;
    for (k = 0; k < ((uint32_t)elen << 3); k++)
    {
        uint32_t ctl;

        ctl = (e[elen - 1 - (k >> 3)] >> (k & 7)) & 1;
        br_i31_montymul(t2, x, t1, m, m0i);
        br_ccopy(ctl, x, t2, mlen);
        br_i31_montymul(t2, t1, t1, m, m0i);
        memcpy(t1, t2, mlen);
    }
}

void pace_vendor_i31_encode(void* dst, size_t len, const uint32_t* x)
{
    unsigned char* buf;
    size_t k, xlen;
    uint32_t acc;
    int acc_len;

    xlen = (x[0] + 31) >> 5;
    if (xlen == 0)
    {
        memset(dst, 0, len);
        return;
    }
    buf = (unsigned char*)dst + len;
    k = 1;
    acc = 0;
    acc_len = 0;
    while (len != 0)
    {
        uint32_t w;

        w = (k <= xlen) ? x[k] : 0;
        k++;
        if (acc_len == 0)
        {
            acc = w;
            acc_len = 31;
        }
        else
        {
            uint32_t z;

            z = acc | (w << acc_len);
            acc_len--;
            acc = w >> (31 - acc_len);
            if (len >= 4)
            {
                buf -= 4;
                len -= 4;
                br_enc32be(buf, z);
            }
            else
            {
                switch (len)
                {
                    case 3:
                        buf[-3] = (unsigned char)(z >> 16);
                        /* fall through */
                    case 2:
                        buf[-2] = (unsigned char)(z >> 8);
                        /* fall through */
                    case 1:
                        buf[-1] = (unsigned char)z;
                        break;
                }
                return;
            }
        }
    }
}
