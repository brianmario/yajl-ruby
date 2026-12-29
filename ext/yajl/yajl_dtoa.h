/*
 * Pure C IEEE-754 binary64 shortest round-trip formatter (Dragonbox, kappa = 2),
 * producing output byte-for-byte identical to Ruby's Float#to_s for every finite double.
 *
 * No heap allocation, no stack char buffer (avoids stack-protector overhead), and
 * no fallback to snprintf/dtoa. Uses 128-bit multiply via __uint128_t where available
 * and a portable 64-bit fallback otherwise.
 */
#ifndef __YAJL_DTOA_H__
#define __YAJL_DTOA_H__

#include <stdint.h>
#include <string.h>
#include "yajl_pow10_table.h"

#if defined(__GNUC__) || defined(__clang__)
#  define YAJL_DTOA_INLINE static inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#  define YAJL_DTOA_INLINE static __forceinline
#else
#  define YAJL_DTOA_INLINE static inline
#endif

static const char yajl_dtoa_pairs[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

static const uint64_t yajl_dtoa_pow10[19] = {
    UINT64_C(1),
    UINT64_C(10),
    UINT64_C(100),
    UINT64_C(1000),
    UINT64_C(10000),
    UINT64_C(100000),
    UINT64_C(1000000),
    UINT64_C(10000000),
    UINT64_C(100000000),
    UINT64_C(1000000000),
    UINT64_C(10000000000),
    UINT64_C(100000000000),
    UINT64_C(1000000000000),
    UINT64_C(10000000000000),
    UINT64_C(100000000000000),
    UINT64_C(1000000000000000),
    UINT64_C(10000000000000000),
    UINT64_C(100000000000000000),
    UINT64_C(1000000000000000000)
};

/* Arithmetic floor division by 2^shift, portable and UBSan-clean for negative x. */
YAJL_DTOA_INLINE int yajl_dtoa_floor_div_pow2(int32_t x, int shift)
{
    if (x >= 0) {
        return (int)((uint32_t)x >> shift);
    }
    return (int)(~((~(uint32_t)x) >> shift));
}

YAJL_DTOA_INLINE int yajl_dtoa_bit_length(uint64_t x)
{
#if defined(__GNUC__) || defined(__clang__)
    return 64 - __builtin_clzll(x);
#else
    int n = 0;
    if (x >> 32) { n += 32; x >>= 32; }
    if (x >> 16) { n += 16; x >>= 16; }
    if (x >> 8)  { n += 8;  x >>= 8;  }
    if (x >> 4)  { n += 4;  x >>= 4;  }
    if (x >> 2)  { n += 2;  x >>= 2;  }
    if (x >> 1)  { n += 1;  x >>= 1;  }
    return n + (int)x;
#endif
}

/* Portable 64x64 -> 128-bit unsigned multiplication. */
YAJL_DTOA_INLINE yajl_u128_t yajl_dtoa_umul128(uint64_t a, uint64_t b)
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

YAJL_DTOA_INLINE yajl_u128_t yajl_dtoa_add128(yajl_u128_t a, yajl_u128_t b, uint64_t carry_in)
{
    yajl_u128_t r;
    uint64_t lo1 = a.lo + b.lo;
    uint64_t c1 = (lo1 < a.lo) ? 1ULL : 0ULL;
    uint64_t lo2 = lo1 + carry_in;
    uint64_t c2 = (lo2 < lo1) ? 1ULL : 0ULL;
    r.lo = lo2;
    r.hi = a.hi + b.hi + c1 + c2;
    return r;
}

YAJL_DTOA_INLINE yajl_u128_t yajl_dtoa_sub128(yajl_u128_t a, yajl_u128_t b, uint64_t borrow_in)
{
    yajl_u128_t r;
    uint64_t lo1 = a.lo - b.lo;
    uint64_t b1 = (a.lo < b.lo) ? 1ULL : 0ULL;
    uint64_t lo2 = lo1 - borrow_in;
    uint64_t b2 = (lo1 < borrow_in) ? 1ULL : 0ULL;
    r.lo = lo2;
    r.hi = a.hi - b.hi - b1 - b2;
    return r;
}

/* Extracts (top >> 63) and ((top & ((1<<63)-1)) == 0) from a 128-bit upper product. */
YAJL_DTOA_INLINE uint64_t yajl_dtoa_top_int(yajl_u128_t top)
{
    return (top.hi << 1) | (top.lo >> 63);
}

YAJL_DTOA_INLINE int yajl_dtoa_top_frac_zero(yajl_u128_t top)
{
    return (top.lo & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0;
}

YAJL_DTOA_INLINE char *yajl_dtoa_write_u4(char *dst, uint32_t v)
{
    uint32_t hi = v / 100U;
    uint32_t lo = v - hi * 100U;
    memcpy(dst, yajl_dtoa_pairs + hi * 2, 2);
    memcpy(dst + 2, yajl_dtoa_pairs + lo * 2, 2);
    return dst + 4;
}

YAJL_DTOA_INLINE char *yajl_dtoa_write_u4_trim(char *dst, uint32_t v)
{
    if (v < 10U) {
        *dst++ = (char)('0' + v);
        return dst;
    }
    if (v < 100U) {
        memcpy(dst, yajl_dtoa_pairs + v * 2, 2);
        return dst + 2;
    }
    {
        uint32_t hi = v / 100U;
        uint32_t lo = v - hi * 100U;
        if (hi >= 10U) {
            memcpy(dst, yajl_dtoa_pairs + hi * 2, 2);
            dst += 2;
        } else {
            *dst++ = (char)('0' + hi);
        }
        memcpy(dst, yajl_dtoa_pairs + lo * 2, 2);
        return dst + 2;
    }
}

YAJL_DTOA_INLINE char *yajl_dtoa_write_u8(char *dst, uint32_t v)
{
    uint32_t hi = v / 10000U;
    uint32_t lo = v - hi * 10000U;
    dst = yajl_dtoa_write_u4(dst, hi);
    return yajl_dtoa_write_u4(dst, lo);
}

YAJL_DTOA_INLINE char *yajl_dtoa_write_u8_trim(char *dst, uint32_t v)
{
    if (v < 10000U) {
        return yajl_dtoa_write_u4_trim(dst, v);
    }
    {
        uint32_t hi = v / 10000U;
        uint32_t lo = v - hi * 10000U;
        dst = yajl_dtoa_write_u4_trim(dst, hi);
        return yajl_dtoa_write_u4(dst, lo);
    }
}

/* Writes 1..17 significant decimal digits of sig (1 <= sig < 10^17). */
YAJL_DTOA_INLINE char *yajl_dtoa_write_sig(char *dst, uint64_t sig)
{
    if (sig < UINT64_C(100000000)) {
        return yajl_dtoa_write_u8_trim(dst, (uint32_t)sig);
    }
    if (sig < UINT64_C(10000000000000000)) {
        uint32_t hi = (uint32_t)(sig / UINT64_C(100000000));
        uint32_t lo = (uint32_t)(sig - (uint64_t)hi * UINT64_C(100000000));
        dst = yajl_dtoa_write_u8_trim(dst, hi);
        return yajl_dtoa_write_u8(dst, lo);
    }
    {
        uint32_t top = (uint32_t)(sig / UINT64_C(10000000000000000));
        uint64_t rem = sig - (uint64_t)top * UINT64_C(10000000000000000);
        uint32_t mid = (uint32_t)(rem / UINT64_C(100000000));
        uint32_t lo  = (uint32_t)(rem - (uint64_t)mid * UINT64_C(100000000));
        *dst++ = (char)('0' + top);
        dst = yajl_dtoa_write_u8(dst, mid);
        return yajl_dtoa_write_u8(dst, lo);
    }
}

/*
 * Formats a finite IEEE-754 double into dst matching Ruby's Float#to_s exactly.
 * Caller must ensure at least 32 bytes are writable at dst.
 * Returns pointer to one past the last written character (not NUL-terminated).
 */
static char *yajl_dtoa_ruby(char *dst, double d)
{
    uint64_t bits, abs_bits, raw_sig, m, fm, sig;
    unsigned int raw_exp;
    int e, irr, is_even, q, b_q, beta, can_int, exp10;
    yajl_u128_t cache, p0, p1, tm, tl, tr, d_top;
    uint64_t bm, d_bot, zr_int, yr, s1000, cand1000, zl_int, yl;
    int n, e10, est;

    memcpy(&bits, &d, sizeof(bits));
    if (bits >> 63) {
        *dst++ = '-';
    }
    abs_bits = bits & UINT64_C(0x7FFFFFFFFFFFFFFF);
    if (abs_bits == 0) {
        dst[0] = '0';
        dst[1] = '.';
        dst[2] = '0';
        return dst + 3;
    }

    raw_exp = (unsigned int)(abs_bits >> 52);
    raw_sig = abs_bits & UINT64_C(0x000FFFFFFFFFFFFF);

    if (raw_exp != 0) {
        m = UINT64_C(0x0010000000000000) | raw_sig;
        e = (int)raw_exp - 1075;
        irr = (raw_sig == 0 && raw_exp > 1);
    } else {
        m = raw_sig;
        e = -1074;
        irr = 0;
    }

    is_even = ((m & 1ULL) == 0);
    if (!irr) {
        q = 2 - yajl_dtoa_floor_div_pow2((int32_t)e * 315653, 20);
        b_q = yajl_dtoa_floor_div_pow2((int32_t)q * 1741647, 19);
        beta = (e - 1) + b_q;
        fm = (m << 1) << beta;
    } else {
        q = 2 - yajl_dtoa_floor_div_pow2((int32_t)e * 315653 - 131008, 20);
        b_q = yajl_dtoa_floor_div_pow2((int32_t)q * 1741647, 19);
        beta = (e - 2) + b_q;
        fm = (m << 2) << beta;
    }

    cache = yajl_pow10_table[q - YAJL_POW10_MIN_Q];
    /* Whether an endpoint or midpoint can be a whole number. Past 27 there are never enough factors of
     * 2 for that, and what yajl_dtoa_top_frac_zero doesn't look at may not be zero. */
    can_int = (q >= -23 && q <= 27);

    /* Single 192-bit multiply: fm * cache -> (tm : 128 bits, bm : 64 bits). */
    p0 = yajl_dtoa_umul128(fm, cache.lo);
    p1 = yajl_dtoa_umul128(fm, cache.hi);
    bm = p0.lo;
    tm.lo = p1.lo + p0.hi;
    tm.hi = p1.hi + (tm.lo < p1.lo ? 1ULL : 0ULL);

    /* Derive left and right endpoint products via cache << beta (and beta + 1 if irregular). */
    d_top.hi = cache.hi >> (64 - beta);
    d_top.lo = (cache.hi << beta) | (cache.lo >> (64 - beta));
    d_bot = cache.lo << beta;

    tl = yajl_dtoa_sub128(tm, d_top, bm < d_bot ? 1ULL : 0ULL);
    if (!irr) {
        tr = yajl_dtoa_add128(tm, d_top, (bm + d_bot) < bm ? 1ULL : 0ULL);
    } else {
        yajl_u128_t dr_top;
        uint64_t dr_bot;
        int b1 = beta + 1;
        dr_top.hi = cache.hi >> (64 - b1);
        dr_top.lo = (cache.hi << b1) | (cache.lo >> (64 - b1));
        dr_bot = cache.lo << b1;
        tr = yajl_dtoa_add128(tm, dr_top, (bm + dr_bot) < bm ? 1ULL : 0ULL);
    }

    zr_int = yajl_dtoa_top_int(tr);
    yr = zr_int - ((!is_even && can_int && yajl_dtoa_top_frac_zero(tr)) ? 1ULL : 0ULL);
    s1000 = yr / 1000ULL;
    cand1000 = s1000 * 1000ULL;

    zl_int = yajl_dtoa_top_int(tl);
    yl = (is_even && can_int && yajl_dtoa_top_frac_zero(tl)) ? zl_int : (zl_int + 1ULL);

    if (cand1000 >= yl) {
        sig = s1000;
        exp10 = -q + 3;
        /* Strip all remaining trailing zeros (at most 15 since s1000 < 10^16). */
        if (sig >= UINT64_C(100000000) && (sig % UINT64_C(100000000)) == 0) {
            sig /= UINT64_C(100000000);
            exp10 += 8;
        }
        if (sig >= UINT64_C(10000) && (sig % UINT64_C(10000)) == 0) {
            sig /= UINT64_C(10000);
            exp10 += 4;
        }
        if (sig >= UINT64_C(100) && (sig % UINT64_C(100)) == 0) {
            sig /= UINT64_C(100);
            exp10 += 2;
        }
        if ((sig % UINT64_C(10)) == 0) {
            sig /= UINT64_C(10);
            exp10 += 1;
        }
    } else {
        uint64_t zm_int = yajl_dtoa_top_int(tm);
        int zm_exact = can_int && yajl_dtoa_top_frac_zero(tm);
        uint64_t q100 = zm_int / 100ULL;
        uint64_t r100 = zm_int - q100 * 100ULL;
        uint64_t s100;
        if (r100 > 50ULL || (r100 == 50ULL && (!zm_exact || (q100 & 1ULL)))) {
            s100 = q100 + 1ULL;
        } else {
            s100 = q100;
        }
        if (irr) {
            if (s100 * 100ULL < yl) {
                s100++;
            } else if (s100 * 100ULL > yr) {
                s100--;
            }
        }
        sig = s100;
        exp10 = -q + 2;
    }

    /* Exact decimal digit count n in 1..17. */
    est = (yajl_dtoa_bit_length(sig) * 1233) >> 12;
    n = est + (sig >= yajl_dtoa_pow10[est] ? 1 : 0);
    e10 = exp10 + n - 1;

    /* Ruby Float#to_s formatting (matching CRuby numeric.c flo_to_s):
     * decpt = e10 + 1; fixed-point when decpt > -4 and either decpt <= 15 or decpt < n. */
    if (e10 >= -4 && (e10 <= 14 || e10 + 1 < n)) {
        if (e10 < 0) {
            int zeros = -e10 - 1;
            *dst++ = '0';
            *dst++ = '.';
            while (zeros-- > 0) {
                *dst++ = '0';
            }
            return yajl_dtoa_write_sig(dst, sig);
        } else {
            int decpt = e10 + 1;
            if (decpt < n) {
                int i;
                yajl_dtoa_write_sig(dst + 1, sig);
                for (i = 0; i < decpt; i++) {
                    dst[i] = dst[i + 1];
                }
                dst[decpt] = '.';
                return dst + n + 1;
            } else {
                int zeros = decpt - n;
                dst = yajl_dtoa_write_sig(dst, sig);
                while (zeros-- > 0) {
                    *dst++ = '0';
                }
                dst[0] = '.';
                dst[1] = '0';
                return dst + 2;
            }
        }
    } else {
        int ae;
        if (n == 1) {
            dst[0] = (char)('0' + sig);
            dst[1] = '.';
            dst[2] = '0';
            dst += 3;
        } else {
            yajl_dtoa_write_sig(dst + 1, sig);
            dst[0] = dst[1];
            dst[1] = '.';
            dst += n + 1;
        }
        *dst++ = 'e';
        if (e10 >= 0) {
            *dst++ = '+';
            ae = e10;
        } else {
            *dst++ = '-';
            ae = -e10;
        }
        if (ae >= 100) {
            int h = ae / 100;
            int r = ae - h * 100;
            *dst++ = (char)('0' + h);
            memcpy(dst, yajl_dtoa_pairs + r * 2, 2);
            return dst + 2;
        }
        memcpy(dst, yajl_dtoa_pairs + ae * 2, 2);
        return dst + 2;
    }
}

#endif /* __YAJL_DTOA_H__ */
