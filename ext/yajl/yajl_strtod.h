/*
 * Pure C fast decimal-to-binary64 parser (Clinger fast path + Eisel-Lemire algorithm),
 * sharing yajl_pow10_table.h with Dragonbox.
 *
 * Returns 1 and writes the exact IEEE-754 round-to-nearest-even double to *out when
 * the result is provably exact; returns 0 when the caller should fall back to strtod
 * (e.g., > 19 significant digits, extreme exponents, subnormals, or exact-halfway ties).
 */
#ifndef __YAJL_STRTOD_H__
#define __YAJL_STRTOD_H__

#include <float.h>
#include <stdint.h>
#include <string.h>
#include "yajl_pow10_table.h"

#if defined(__GNUC__) || defined(__clang__)
#  define YAJL_STRTOD_INLINE static inline __attribute__((always_inline))
#  define YAJL_STRTOD_NOINLINE static __attribute__((noinline))
#elif defined(_MSC_VER)
#  define YAJL_STRTOD_INLINE static __forceinline
#  define YAJL_STRTOD_NOINLINE static __declspec(noinline)
#else
#  define YAJL_STRTOD_INLINE static inline
#  define YAJL_STRTOD_NOINLINE static
#endif

#ifndef RB_UNLIKELY
#  if defined(__GNUC__) || defined(__clang__)
#    define RB_UNLIKELY(x) __builtin_expect(!!(x), 0)
#  else
#    define RB_UNLIKELY(x) (x)
#  endif
#endif
#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD == 0
static const double yajl_strtod_exact_pow10[23] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
    1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};
#endif

YAJL_STRTOD_INLINE int yajl_strtod_clz64(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_clzll(x);
#else
    int n = 0;
    if ((x >> 32) == 0) { n += 32; x <<= 32; }
    if ((x >> 48) == 0) { n += 16; x <<= 16; }
    if ((x >> 56) == 0) { n += 8;  x <<= 8;  }
    if ((x >> 60) == 0) { n += 4;  x <<= 4;  }
    if ((x >> 62) == 0) { n += 2;  x <<= 2;  }
    if ((x >> 63) == 0) { n += 1; }
    return n;
#endif
}

YAJL_STRTOD_INLINE int yajl_strtod_floor_div_pow2(int32_t x, int shift)
{
    if (x >= 0) {
        return (int)((uint32_t)x >> shift);
    }
    return (int)(~((~(uint32_t)x) >> shift));
}

YAJL_STRTOD_INLINE yajl_u128_t yajl_strtod_umul128(uint64_t a, uint64_t b)
{
    yajl_u128_t r;
#if defined(__SIZEOF_INT128__) && !defined(YAJL_NO_INT128)
    __uint128_t p = (__uint128_t)a * (__uint128_t)b;
    r.hi = (uint64_t)(p >> 64);
    r.lo = (uint64_t)p;
#else
    uint64_t a_lo = (uint32_t)a, a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b, b_hi = b >> 32;
    uint64_t p00 = a_lo * b_lo;
    uint64_t p01 = a_lo * b_hi;
    uint64_t p10 = a_hi * b_lo;
    uint64_t p11 = a_hi * b_hi;
    uint64_t mid = (p00 >> 32) + (uint32_t)p01 + (uint32_t)p10;
    r.lo = (p00 & UINT64_C(0xFFFFFFFF)) | (mid << 32);
    r.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
#endif
    return r;
}

YAJL_STRTOD_NOINLINE int yajl_eisel_lemire_refine(uint64_t m, uint64_t w_lo, yajl_u128_t prod,
                                                  int q, int lz, int neg, double *out)
{
    yajl_u128_t p_lo = yajl_strtod_umul128(m, w_lo);
    uint64_t new_lo = prod.lo + p_lo.hi;
    uint64_t carry = (new_lo < prod.lo) ? 1ULL : 0ULL;
    uint64_t sig54, low_mask, mant53, bits;
    int upperbit, b_q, ieee_exp;

    prod.lo = new_lo;
    prod.hi += carry;

    upperbit = (int)(prod.hi >> 63);
    sig54 = prod.hi >> (upperbit + 9);
    low_mask = (UINT64_C(1) << (upperbit + 9)) - 1ULL;

    /* P_exact >> 64 is either prod or prod + 1: give up on carry or exact-tie ambiguity. */
    if (((prod.hi & low_mask) == low_mask && prod.lo == UINT64_MAX) ||
        ((prod.hi & low_mask) == 0 && (sig54 & 1ULL) && prod.lo == 0)) {
        return 0;
    }

    b_q = yajl_strtod_floor_div_pow2((int32_t)q * 1741647, 19);
    ieee_exp = b_q - lz + upperbit + 1086;

    mant53 = (sig54 + 1ULL) >> 1;
    if (RB_UNLIKELY(mant53 == (UINT64_C(1) << 53))) {
        mant53 >>= 1;
        ieee_exp++;
    }
    if (RB_UNLIKELY(ieee_exp <= 0 || ieee_exp >= 2047)) {
        return 0;
    }

    bits = ((uint64_t)neg << 63) | ((uint64_t)ieee_exp << 52) | (mant53 & UINT64_C(0x000FFFFFFFFFFFFF));
    memcpy(out, &bits, sizeof(bits));
    return 1;
}

/*
 * Computes (-1)^neg * mant * 10^exp10 as an exact IEEE-754 binary64 double.
 * Returns 1 on success (writing *out), or 0 if strtod fallback is required.
 */
YAJL_STRTOD_INLINE int yajl_eisel_lemire(uint64_t mant, int64_t exp10, int neg, double *out)
{
    uint64_t m, w_hi, w_lo, sig54, low_mask, mant53, bits;
    yajl_u128_t entry, prod;
    int lz, q, b_q, upperbit, ieee_exp;

    if (RB_UNLIKELY(mant == 0)) {
        bits = (uint64_t)neg << 63;
        memcpy(out, &bits, sizeof(bits));
        return 1;
    }

#if defined(FLT_EVAL_METHOD) && FLT_EVAL_METHOD == 0
    /* Clinger's fast path: single exact IEEE-754 multiply or divide. */
    if (mant <= UINT64_C(0x001FFFFFFFFFFFFF) && exp10 >= -22 && exp10 <= 22) {
        double d = (double)mant;
        if (exp10 > 0) {
            d *= yajl_strtod_exact_pow10[exp10];
        } else if (exp10 < 0) {
            d /= yajl_strtod_exact_pow10[-exp10];
        }
        *out = neg ? -d : d;
        return 1;
    }

#endif
    if (RB_UNLIKELY(exp10 < YAJL_POW10_MIN_Q || exp10 > 308)) {
        return 0;
    }

    q = (int)exp10;
    entry = yajl_pow10_table[q - YAJL_POW10_MIN_Q];
    /* Convert ceil(10^q * 2^(127-b_q)) to floor(10^q * 2^(127-b_q)): exact for 0 <= q <= 55. */
    w_hi = entry.hi;
    w_lo = entry.lo;
    if (q < 0 || q > 55) {
        w_hi -= (w_lo == 0) ? 1ULL : 0ULL;
        w_lo -= 1ULL;
    }

    lz = yajl_strtod_clz64(mant);
    m = mant << lz;

    /* First 64x64 -> 128 multiply gives a lower bound on (P_exact >> 64). */
    prod = yajl_strtod_umul128(m, w_hi);
    upperbit = (int)(prod.hi >> 63);
    sig54 = prod.hi >> (upperbit + 9);
    low_mask = (UINT64_C(1) << (upperbit + 9)) - 1ULL;

    /* Refine with the second 64x64 multiply if carry or halfway ambiguity is possible. */
    if (RB_UNLIKELY((prod.hi & low_mask) == low_mask ||
                    ((prod.hi & low_mask) == 0 && (sig54 & 1ULL) && prod.lo == 0))) {
        return yajl_eisel_lemire_refine(m, w_lo, prod, q, lz, neg, out);
    }

    b_q = yajl_strtod_floor_div_pow2((int32_t)q * 1741647, 19);
    ieee_exp = b_q - lz + upperbit + 1086;

    /* Round to nearest (any exact halfway already returned 0 above). */
    mant53 = (sig54 + 1ULL) >> 1;
    if (RB_UNLIKELY(mant53 == (UINT64_C(1) << 53))) {
        mant53 >>= 1;
        ieee_exp++;
    }

    /* Defer subnormals and overflow to strtod. */
    if (RB_UNLIKELY(ieee_exp <= 0 || ieee_exp >= 2047)) {
        return 0;
    }

    bits = ((uint64_t)neg << 63) | ((uint64_t)ieee_exp << 52) | (mant53 & UINT64_C(0x000FFFFFFFFFFFFF));
    memcpy(out, &bits, sizeof(bits));
    return 1;
}

/*
 * Parses a validated JSON float string [s, end) into *out.
 * Returns 1 if parsed exactly, 0 if strtod fallback is needed.
 */
static inline int yajl_fast_strtod(const char *s, const char *end, double *out)
{
    const char *p = s;
    int neg = 0, digits = 0;
    uint64_t mant = 0;
    int64_t exp10 = 0;

    if (p < end && *p == '-') {
        neg = 1;
        p++;
    }

    /* Integer part */
    while (p < end && *p == '0') {
        p++;
    }
    while (p < end && *p >= '0' && *p <= '9') {
        unsigned int d = (unsigned int)(*p - '0');
        if (digits < 19) {
            mant = mant * 10ULL + d;
            digits++;
        } else {
            if (d != 0) return 0;
            exp10++;
        }
        p++;
    }

    /* Fractional part */
    if (p < end && *p == '.') {
        p++;
        if (digits == 0) {
            while (p < end && *p == '0') {
                exp10--;
                p++;
            }
        }
        while (p < end && *p >= '0' && *p <= '9') {
            unsigned int d = (unsigned int)(*p - '0');
            if (digits < 19) {
                mant = mant * 10ULL + d;
                digits++;
                exp10--;
            } else {
                if (d != 0) return 0;
            }
            p++;
        }
    }

    /* Exponent part */
    if (p < end && (*p == 'e' || *p == 'E')) {
        int exp_neg = 0;
        int64_t e = 0;
        p++;
        if (p < end && (*p == '-' || *p == '+')) {
            exp_neg = (*p == '-');
            p++;
        }
        while (p < end && *p >= '0' && *p <= '9') {
            if (e < 100000) {
                e = e * 10 + (*p - '0');
            }
            p++;
        }
        if (e >= 100000 && mant != 0) {
            return 0;
        }
        exp10 += exp_neg ? -e : e;
    }

    return yajl_eisel_lemire(mant, exp10, neg, out);
}

#endif /* __YAJL_STRTOD_H__ */
