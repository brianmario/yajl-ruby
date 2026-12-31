#ifndef YAJL_UTF8_H
#define YAJL_UTF8_H

#include "yajl_swar.h"

#if defined(YAJL_NEON) || defined(YAJL_SSE2)
/* Start on a character boundary. A byte >= C0 requires a continuation in
 * the next lane, >= E0 also two lanes ahead and >= F0 three lanes ahead.
 * Compare that pattern with the actual 80..BF bytes. Preserve YAJL's
 * structural check, including its acceptance of overlong encodings.
 *
 * Stop before a block with JSON syntax, controls, or an invalid sequence.
 * The caller handles that block normally, preserving lexer error offsets. */
static __attribute__((noinline)) const unsigned char *
yajl_utf8_blocks(const unsigned char *p, const unsigned char *end)
{
    const unsigned char *start = p;
#ifdef YAJL_NEON
    uint8x16_t prev = vdupq_n_u8(0);
    while (end - p >= 16) {
        uint8x16_t v = vld1q_u8(p);
        uint8x16_t one = vcgeq_u8(vextq_u8(prev, v, 15), vdupq_n_u8(0xc0));
        uint8x16_t two = vcgeq_u8(vextq_u8(prev, v, 14), vdupq_n_u8(0xe0));
        uint8x16_t three = vcgeq_u8(vextq_u8(prev, v, 13), vdupq_n_u8(0xf0));
        uint8x16_t need = vorrq_u8(one, vorrq_u8(two, three));
        uint8x16_t cont = vcltq_s8(vreinterpretq_s8_u8(v), vdupq_n_s8(-64));
        /* Adding 8 maps F8..FF and 00..1F to a single unsigned range. */
        uint8x16_t bad = vcltq_u8(vaddq_u8(v, vdupq_n_u8(8)), vdupq_n_u8(40));
        uint8x16_t syntax = vorrq_u8(vceqq_u8(v, vdupq_n_u8('"')),
                                    vceqq_u8(v, vdupq_n_u8('\\')));
        if (vmaxvq_u8(vorrq_u8(veorq_u8(need, cont), vorrq_u8(syntax, bad)))) break;
        prev = v;
        p += 16;
    }
#else
    unsigned int carry = 0;
    while (end - p >= 16) {
        __m128i v = _mm_loadu_si128((const __m128i *)p);
        /* Signed comparisons select the high bytes below each threshold.
         * XOR with the high bits to get the corresponding lead byte masks. */
        unsigned int high = _mm_movemask_epi8(v);
        unsigned int cont = _mm_movemask_epi8(_mm_cmplt_epi8(v, _mm_set1_epi8(-64)));
        unsigned int one = high ^ cont;
        unsigned int two = high ^ _mm_movemask_epi8(_mm_cmplt_epi8(v, _mm_set1_epi8(-32)));
        unsigned int three = high ^ _mm_movemask_epi8(_mm_cmplt_epi8(v, _mm_set1_epi8(-16)));
        unsigned int need = carry | (one << 1) | (two << 2) | (three << 3);
        /* Same range check as NEON, biased by -128 for signed comparison. */
        __m128i bad = _mm_cmplt_epi8(_mm_add_epi8(v, _mm_set1_epi8(8 - 128)),
                                     _mm_set1_epi8(40 - 128));
        __m128i syntax = _mm_or_si128(_mm_cmpeq_epi8(v, _mm_set1_epi8('"')),
                                      _mm_cmpeq_epi8(v, _mm_set1_epi8('\\')));
        if (((need ^ cont) & 0xffff) | _mm_movemask_epi8(_mm_or_si128(syntax, bad))) break;
        carry = need >> 16;
        p += 16;
    }
#endif
    /* A character can straddle the last accepted block. Leave all of it
     * for the scalar check, even when the next block had a bad byte. */
    if (p != start) {
        if (p[-1] >= 0xc0) p--;
        else if (p[-2] >= 0xe0) p -= 2;
        else if (p[-3] >= 0xf0) p -= 3;
    }
    return p;
}
#endif

/* Skip complete UTF-8 characters. Return the start of any invalid or
 * unfinished character so the streaming lexer can buffer a split token. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
static inline const unsigned char *
yajl_utf8_run(const unsigned char *p, const unsigned char *end)
{
#if defined(YAJL_NEON) || defined(YAJL_SSE2)
    /* Avoid starting the vector loop for short strings and isolated
     * characters. A high bit in bytes 4..7 is past the first character. */
    if (end - p >= 16) {
        uint64_t word = yajl_swar_load(p);
        if ((word & (YAJL_SWAR_HIGHS << 32)) && !yajl_swar_has_byte(word, '"')) {
            p = yajl_utf8_blocks(p, end);
        }
    }
#endif
    while (p < end && *p >= 0x80) {
        int n;
        if ((*p >> 5) == 0x6) n = 2;
        else if ((*p >> 4) == 0x0e) n = 3;
        else if ((*p >> 3) == 0x1e) n = 4;
        else break;
        if (end - p < n || (p[1] >> 6) != 2 ||
            (n > 2 && (p[2] >> 6) != 2) || (n > 3 && (p[3] >> 6) != 2)) break;
        p += n;
    }
    return p;
}

#endif
