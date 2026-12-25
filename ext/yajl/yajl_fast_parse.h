/*
 * A one-shot parser for a complete JSON text in memory.
 *
 * It reports the same events, in the same order and with the same data, as yajl_parse followed by
 * yajl_parse_complete would for the same text and options, but only for texts that hold exactly one
 * value, with nothing but whitespace (and comments, where allowed) around it. For anything else,
 * including every error, it gives up and returns 0 so that the caller can parse the text with yajl,
 * which then reports exactly what it always did. It may have reported some events by then.
 *
 * It accepts nothing that yajl rejects, so its grammar is a subset of yajl's lexer and parser:
 * the same whitespace and comments, numbers, escapes, and (when checkUTF8 is set) the same loose
 * UTF-8 check as yajl_lex_utf8_char.
 *
 * Before including this file, define:
 *   FP_NULL(ctx), FP_BOOL(ctx, b), FP_NUMBER(ctx, ptr, len), FP_STRING(ctx, ptr, len),
 *   FP_KEY(ctx, ptr, len), FP_START_MAP(ctx), FP_END_MAP(ctx), FP_START_ARRAY(ctx), FP_END_ARRAY(ctx),
 *   FP_IS_MAP(ctx, depth), FP_DEPTH_LIMIT(ctx), FP_VALUE_COUNT(ctx), FP_VALUE_LIMIT(ctx)
 * Optional fast hooks:
 *   FP_INT(ctx, val), FP_DOUBLE(ctx, d), FP_STRING_ASCII(ctx, ptr, len),
 *   FP_EMPTY_MAP(ctx), FP_EMPTY_ARRAY(ctx)
 */
#ifndef __YAJL_FAST_PARSE_H__
#define __YAJL_FAST_PARSE_H__

#include <stdint.h>
#include <string.h>
#include "yajl_buf.h"
#include "yajl_encode.h"
#include "yajl_swar.h"
#include "yajl_utf8.h"
#ifdef FP_DOUBLE
#include "yajl_strtod.h"
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define YAJL_FP_INLINE static inline __attribute__((always_inline))
#  define YAJL_FP_NOINLINE static __attribute__((noinline))
#  define YAJL_FP_LIKELY(x)   __builtin_expect(!!(x), 1)
#  define YAJL_FP_UNLIKELY(x) __builtin_expect(!!(x), 0)
#elif defined(_MSC_VER)
#  define YAJL_FP_INLINE static __forceinline
#  define YAJL_FP_NOINLINE static __declspec(noinline)
#  define YAJL_FP_LIKELY(x)   (x)
#  define YAJL_FP_UNLIKELY(x) (x)
#else
#  define YAJL_FP_INLINE static inline
#  define YAJL_FP_NOINLINE static
#  define YAJL_FP_LIKELY(x)   (x)
#  define YAJL_FP_UNLIKELY(x) (x)
#endif

#ifndef FP_STRING_ASCII
#  define FP_STRING_ASCII(ctx, s, n) FP_STRING(ctx, s, n)
#endif
#ifndef FP_EMPTY_MAP
#  define FP_EMPTY_MAP(ctx) do { FP_START_MAP(ctx); FP_END_MAP(ctx); } while (0)
#endif
#ifndef FP_EMPTY_ARRAY
#  define FP_EMPTY_ARRAY(ctx) do { FP_START_ARRAY(ctx); FP_END_ARRAY(ctx); } while (0)
#endif
#ifndef FP_GET_DECODE_BUF
#  define FP_GET_DECODE_BUF(ctx, fallback) (fallback)
#endif

#define FP_IS_DIGIT(c) ((unsigned int)((c) - '0') < 10U)
#define FP_IS_HEX(c) (FP_IS_DIGIT(c) || ((unsigned int)(((c) | 0x20) - 'a') < 6U))

/* Lookup table for whitespace: 1 for ' ', '\t', '\n', '\v', '\f', '\r'; 0 otherwise. */
static const unsigned char yajl_fp_ws_table[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

YAJL_FP_NOINLINE const unsigned char *
yajl_fp_skip_slow(const unsigned char * p, const unsigned char * end, int allowComments)
{
    for (;;) {
        while (p < end && yajl_fp_ws_table[*p]) {
            p++;
#ifdef YAJL_NEON
            while (end - p >= 16) {
                uint8x16_t v = vld1q_u8(p);
                uint8x16_t ne = vmvnq_u8(vceqq_u8(v, vdupq_n_u8(' ')));
                uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(ne), 4)), 0);
                if (mask != 0) {
                    p += (unsigned int)(__builtin_ctzll(mask) >> 2);
                    break;
                }
                p += 16;
            }
#elif defined(YAJL_SSE2)
            while (end - p >= 16) {
                __m128i v = _mm_loadu_si128((const __m128i *)p);
                int eq = _mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(' ')));
                if (eq != 0xFFFF) {
                    p += (unsigned int)__builtin_ctz((unsigned int)(~eq & 0xFFFF));
                    break;
                }
                p += 16;
            }
#else
            while (end - p >= 8 && yajl_swar_load(p) == YAJL_SWAR_ONES * ' ') {
                p += 8;
            }
#endif
        }
        if (p < end && *p == '/') {
            if (!allowComments || end - p < 2) {
                return NULL;
            }
            if (p[1] == '*') {
                const unsigned char * q = p + 2;
                for (;;) {
                    if (end - q < 2) {
                        return NULL;
                    }
                    if (q[0] == '*' && q[1] == '/') {
                        break;
                    }
                    q++;
                }
                p = q + 2;
            } else if (p[1] == '/') {
                const unsigned char * q = (const unsigned char *)memchr(p + 2, '\n', (size_t)(end - (p + 2)));
                if (!q) {
                    return NULL;
                }
                p = q + 1;
            } else {
                return NULL;
            }
            continue;
        }
        return p;
    }
}

/* Skips whitespace and comments with fast paths for compact JSON, single spaces, and indented lines. */
YAJL_FP_INLINE const unsigned char *
yajl_fp_skip(const unsigned char * p, const unsigned char * end, int allowComments)
{
    if (YAJL_FP_LIKELY(p < end)) {
        unsigned char c = *p;
        if (YAJL_FP_LIKELY(c > ' ')) {
            if (YAJL_FP_LIKELY(c != '/')) {
                return p;
            }
            return yajl_fp_skip_slow(p, end, allowComments);
        }
        if (c == ' ') {
            p++;
            if (YAJL_FP_LIKELY(p < end && *p > ' ' && *p != '/')) {
                return p;
            }
        } else if (c == '\n') {
            p++;
#ifdef YAJL_NEON
            if (YAJL_FP_LIKELY(end - p >= 16)) {
                uint8x16_t v = vld1q_u8(p);
                uint8x16_t ne = vmvnq_u8(vceqq_u8(v, vdupq_n_u8(' ')));
                uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(ne), 4)), 0);
                if (YAJL_FP_LIKELY(mask != 0)) {
                    p += (unsigned int)(__builtin_ctzll(mask) >> 2);
                    if (YAJL_FP_LIKELY(*p > ' ' && *p != '/')) {
                        return p;
                    }
                }
            }
#elif defined(YAJL_SSE2)
            if (YAJL_FP_LIKELY(end - p >= 16)) {
                __m128i v = _mm_loadu_si128((const __m128i *)p);
                int eq = _mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(' ')));
                if (YAJL_FP_LIKELY(eq != 0xFFFF)) {
                    p += (unsigned int)__builtin_ctz((unsigned int)(~eq & 0xFFFF));
                    if (YAJL_FP_LIKELY(*p > ' ' && *p != '/')) {
                        return p;
                    }
                }
            }
#endif
        }
        return yajl_fp_skip_slow(p, end, allowComments);
    }
    return p;
}

/* Scans a string body, p just past the opening quote. Returns the closing quote, or NULL.
 * Records the first backslash in *firstBs (NULL if no escapes) and sets *isAscii to 0 if any
 * byte >= 0x80 or any escape is seen. */
YAJL_FP_INLINE const unsigned char *
yajl_fp_string(const unsigned char * p, const unsigned char * end, const int checkUTF8,
               const unsigned char ** firstBs, int * isAscii)
{
    *firstBs = NULL;
    *isAscii = checkUTF8 ? 1 : 0;

    for (;;) {
        unsigned char c;

#ifdef YAJL_NEON
        if (checkUTF8) {
            const int8x16_t v_low  = vdupq_n_s8(0x20);
            const uint8x16_t v_quot = vdupq_n_u8('"');
            const uint8x16_t v_bslh = vdupq_n_u8('\\');
            while (end - p >= 16) {
                uint8x16_t v = vld1q_u8(p);
                /* Signed < 0x20 catches both 0x00..0x1f and 0x80..0xff in one op. */
                uint8x16_t any = vorrq_u8(vorrq_u8(vcltq_s8(vreinterpretq_s8_u8(v), v_low),
                                                   vceqq_u8(v, v_quot)),
                                          vceqq_u8(v, v_bslh));
                uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(any), 4)), 0);
                if (mask != 0) {
                    p += (unsigned int)(__builtin_ctzll(mask) >> 2);
                    goto handle_byte;
                }
                p += 16;
            }
        } else {
            const uint8x16_t v_low  = vdupq_n_u8(0x20);
            const uint8x16_t v_quot = vdupq_n_u8('"');
            const uint8x16_t v_bslh = vdupq_n_u8('\\');
            while (end - p >= 16) {
                uint8x16_t v = vld1q_u8(p);
                uint8x16_t any = vorrq_u8(vorrq_u8(vcltq_u8(v, v_low), vceqq_u8(v, v_quot)),
                                          vceqq_u8(v, v_bslh));
                uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(any), 4)), 0);
                if (mask != 0) {
                    p += (unsigned int)(__builtin_ctzll(mask) >> 2);
                    goto handle_byte;
                }
                p += 16;
            }
        }
#elif defined(YAJL_SSE2)
        if (checkUTF8) {
            const __m128i v_low  = _mm_set1_epi8(0x20);
            const __m128i v_quot = _mm_set1_epi8('"');
            const __m128i v_bslh = _mm_set1_epi8('\\');
            while (end - p >= 16) {
                __m128i v = _mm_loadu_si128((const __m128i *)p);
                __m128i any = _mm_or_si128(_mm_or_si128(_mm_cmplt_epi8(v, v_low),
                                                        _mm_cmpeq_epi8(v, v_quot)),
                                           _mm_cmpeq_epi8(v, v_bslh));
                int mask = _mm_movemask_epi8(any);
                if (mask != 0) {
                    p += (unsigned int)__builtin_ctz((unsigned int)mask);
                    goto handle_byte;
                }
                p += 16;
            }
        } else {
            const __m128i v_zero = _mm_setzero_si128();
            const __m128i v_e0   = _mm_set1_epi8((char)0xe0);
            const __m128i v_quot = _mm_set1_epi8('"');
            const __m128i v_bslh = _mm_set1_epi8('\\');
            while (end - p >= 16) {
                __m128i v = _mm_loadu_si128((const __m128i *)p);
                __m128i c1 = _mm_cmpeq_epi8(_mm_and_si128(v, v_e0), v_zero);
                __m128i any = _mm_or_si128(_mm_or_si128(c1, _mm_cmpeq_epi8(v, v_quot)),
                                           _mm_cmpeq_epi8(v, v_bslh));
                int mask = _mm_movemask_epi8(any);
                if (mask != 0) {
                    p += (unsigned int)__builtin_ctz((unsigned int)mask);
                    goto handle_byte;
                }
                p += 16;
            }
        }
#endif

        /* 8-byte SWAR for tails and non-SIMD targets. */
        if (checkUTF8) {
            while (end - p >= 8) {
                uint64_t v = yajl_swar_load(p);
                uint64_t m = yajl_swar_json_special(v) | (v & YAJL_SWAR_HIGHS);
                if (m != 0) {
#if defined(YAJL_LITTLE_ENDIAN) && (defined(__GNUC__) || defined(__clang__))
                    p += (unsigned int)(__builtin_ctzll(m) >> 3);
#endif
                    break;
                }
                p += 8;
            }
        } else {
            while (end - p >= 8) {
                uint64_t m = yajl_swar_json_special(yajl_swar_load(p));
                if (m != 0) {
#if defined(YAJL_LITTLE_ENDIAN) && (defined(__GNUC__) || defined(__clang__))
                    p += (unsigned int)(__builtin_ctzll(m) >> 3);
#endif
                    break;
                }
                p += 8;
            }
        }

      handle_byte:
        if (YAJL_FP_UNLIKELY(p >= end)) {
            return NULL;
        }
        c = *p;
        if (YAJL_FP_LIKELY(c == '"')) {
            return p;
        } else if (c == '\\') {
            if (!*firstBs) {
                *firstBs = p;
            }
            if (end - p < 2) {
                return NULL;
            }
            c = p[1];
            if (c == 'u') {
                if (end - p < 6 || !FP_IS_HEX(p[2]) || !FP_IS_HEX(p[3]) || !FP_IS_HEX(p[4]) || !FP_IS_HEX(p[5])) {
                    return NULL;
                }
                p += 6;
            } else if (c == '"' || c == '\\' || c == '/' || c == 'b' || c == 'f' || c == 'n' || c == 'r' || c == 't') {
                p += 2;
            } else {
                return NULL;
            }
            *isAscii = 0;
            /* Escapes come in runs and often end a string: look before scanning a whole block. */
            if (p < end && (*p == '\\' || *p == '"')) goto handle_byte;
        } else if (c < 0x20) {
            return NULL;
        } else if (c >= 0x80 && checkUTF8) {
            *isAscii = 0;
            p = yajl_utf8_run(p, end);
            if (p >= end || *p >= 0x80) return NULL;
            c = *p;
            if (c == '"') return p;
            if (c == '\\' || c < 0x20) goto handle_byte;
            p++;
        } else {
            p++;
        }
    }
}

static inline unsigned int yajl_fp_hex4(const unsigned char *h)
{
    unsigned int val = 0, i;
    for (i = 0; i < 4; i++) {
        unsigned char c = h[i];
        if (c >= 'A') c = (unsigned char)((c & ~0x20) - 7);
        val = (val << 4) | (unsigned int)(c - '0');
    }
    return val;
}

/* Fast string unescaper matching yajl_string_decode byte-for-byte.
 * Copies the unescaped prefix [s, firstBs) in one shot, then fuses SIMD scan-and-copy for '\\'
 * from firstBs onward without calling libc memchr/memcpy per escape. */
YAJL_FP_NOINLINE int
yajl_fp_decode_and_emit(void * ctx, const unsigned char * s, const unsigned char * e,
                        const unsigned char * firstBs, yajl_buf decodeBuf, int isKey)
{
    /* +16 slack bytes for 16-byte SIMD stores inside the fused scan-and-copy loop. */
    unsigned char stackBuf[1024 + 16];
    size_t slen = (size_t)(e - s);
    unsigned char * out;
    unsigned char * dst;
    const unsigned char * p;

    if (slen > 1024) {
        yajl_buf db = FP_GET_DECODE_BUF(ctx, decodeBuf);
        if (!db) {
            return 0;
        }
        yajl_buf_clear(db);
        yajl_string_decode(db, s, (unsigned int)slen);
        if (yajl_buf_err(db)) {
            return 0;
        }
        if (isKey) {
            FP_KEY(ctx, yajl_buf_data(db), yajl_buf_len(db));
        } else {
            FP_STRING(ctx, yajl_buf_data(db), yajl_buf_len(db));
        }
        return 1;
    }

    out = stackBuf;
    dst = out;
    /* Prefix [s, firstBs) has zero escapes: copy directly. */
    if (firstBs > s) {
        size_t pre = (size_t)(firstBs - s);
        memcpy(dst, s, pre);
        dst += pre;
    }
    p = firstBs;

    for (;;) {
        if (p < e && *p == '\\') {
          decode_escape:
            p++;
            switch (*p++) {
                case '"':  *dst++ = '"';  break;
                case '\\': *dst++ = '\\'; break;
                case '/':  *dst++ = '/';  break;
                case 'b':  *dst++ = '\b'; break;
                case 'f':  *dst++ = '\f'; break;
                case 'n':  *dst++ = '\n'; break;
                case 'r':  *dst++ = '\r'; break;
                case 't':  *dst++ = '\t'; break;
                case 'u': {
                    unsigned int cp = yajl_fp_hex4(p);
                    p += 4;
                    if ((cp & 0xFC00U) == 0xD800U) {
                        if (e - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                            unsigned int sur = yajl_fp_hex4(p + 2);
                            cp = (((cp & 0x3FU) << 10) |
                                  ((((cp >> 6) & 0xFU) + 1U) << 16) |
                                  (sur & 0x3FFU));
                            p += 6;
                        } else {
                            *dst++ = '?';
                            break;
                        }
                    }
                    if (cp < 0x80U) {
                        *dst++ = (unsigned char)cp;
                    } else if (cp < 0x800U) {
                        *dst++ = (unsigned char)((cp >> 6) | 0xC0U);
                        *dst++ = (unsigned char)((cp & 0x3FU) | 0x80U);
                    } else if (cp < 0x10000U) {
                        *dst++ = (unsigned char)((cp >> 12) | 0xE0U);
                        *dst++ = (unsigned char)(((cp >> 6) & 0x3FU) | 0x80U);
                        *dst++ = (unsigned char)((cp & 0x3FU) | 0x80U);
                    } else if (cp < 0x200000U) {
                        *dst++ = (unsigned char)((cp >> 18) | 0xF0U);
                        *dst++ = (unsigned char)(((cp >> 12) & 0x3FU) | 0x80U);
                        *dst++ = (unsigned char)(((cp >> 6) & 0x3FU) | 0x80U);
                        *dst++ = (unsigned char)((cp & 0x3FU) | 0x80U);
                    } else {
                        *dst++ = '?';
                    }
                    break;
                }
                default:
                    return 0;
            }
            if (p < e && *p == '\\') goto decode_escape;
        }
#ifdef YAJL_NEON
        while (e - p >= 16) {
            uint8x16_t v = vld1q_u8(p);
            uint8x16_t eq = vceqq_u8(v, vdupq_n_u8('\\'));
            uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            vst1q_u8(dst, v);
            if (mask != 0) {
                unsigned int pos = (unsigned int)(__builtin_ctzll(mask) >> 2);
                p += pos;
                dst += pos;
                goto decode_escape;
            }
            p += 16;
            dst += 16;
        }
#elif defined(YAJL_SSE2)
        while (e - p >= 16) {
            __m128i v = _mm_loadu_si128((const __m128i *)p);
            int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8('\\')));
            _mm_storeu_si128((__m128i *)dst, v);
            if (mask != 0) {
                unsigned int pos = (unsigned int)__builtin_ctz((unsigned int)mask);
                p += pos;
                dst += pos;
                goto decode_escape;
            }
            p += 16;
            dst += 16;
        }
#endif
        while (p < e) {
            unsigned char c = *p;
            if (c == '\\') {
                goto decode_escape;
            }
            *dst++ = c;
            p++;
        }
        break;
    }

    if (isKey) {
        FP_KEY(ctx, out, (unsigned int)(dst - out));
    } else {
        FP_STRING(ctx, out, (unsigned int)(dst - out));
    }
    return 1;
}

#ifdef YAJL_LITTLE_ENDIAN
YAJL_FP_INLINE int yajl_fp_is_8digits(uint64_t v)
{
    return ((v & UINT64_C(0xF0F0F0F0F0F0F0F0)) == UINT64_C(0x3030303030303030)) &&
           (((v + UINT64_C(0x0606060606060606)) & UINT64_C(0xF0F0F0F0F0F0F0F0)) == UINT64_C(0x3030303030303030));
}

YAJL_FP_INLINE uint32_t yajl_fp_parse_8digits(uint64_t v)
{
    uint64_t mask = UINT64_C(0x000000FF000000FF);
    uint64_t mul1 = UINT64_C(0x000F424000000064);
    uint64_t mul2 = UINT64_C(0x0000271000000001);
    v -= UINT64_C(0x3030303030303030);
    v = (v * 10ULL) + (v >> 8);
    return (uint32_t)((((v & mask) * mul1) + (((v >> 16) & mask) * mul2)) >> 32);
}

YAJL_FP_INLINE int yajl_fp_is_4digits(uint32_t v)
{
    return ((v & UINT32_C(0xF0F0F0F0)) == UINT32_C(0x30303030)) &&
           (((v + UINT32_C(0x06060606)) & UINT32_C(0xF0F0F0F0)) == UINT32_C(0x30303030));
}

YAJL_FP_INLINE uint32_t yajl_fp_parse_4digits(uint32_t v)
{
    v -= UINT32_C(0x30303030);
    v = (v * 10U) + (v >> 8);
    return ((v & 0xFFU) * 100U) + ((v >> 16) & 0xFFU);
}
#endif

/* Scans and parses a number in one pass by yajl's grammar. Emits FP_INT / FP_DOUBLE when
 * available and exact, otherwise FP_NUMBER. Returns the byte after the number, or NULL on error. */
YAJL_FP_INLINE const unsigned char *
yajl_fp_number(void * ctx, const unsigned char * p, const unsigned char * end)
{
    const unsigned char * start = p;
    int neg = 0, isFloat = 0, truncated = 0, digits = 0;
    uint64_t mant = 0;
    int64_t exp10 = 0;

    if (*p == '-') {
        neg = 1;
        p++;
        if (YAJL_FP_UNLIKELY(p >= end)) return NULL;
    }

    if (*p == '0') {
        p++;
    } else if ((unsigned int)(*p - '1') < 9U) {
        const unsigned char * int_start = p;
        const unsigned char * limit = (end - p > 19) ? (p + 19) : end;
        mant = (uint64_t)(*p++ - '0');
        while (p < limit && FP_IS_DIGIT(*p)) {
            mant = mant * 10ULL + (uint64_t)(*p++ - '0');
        }
        digits = (int)(p - int_start);
        if (YAJL_FP_UNLIKELY(p < end && FP_IS_DIGIT(*p))) {
            do {
                if (*p != '0') truncated = 1;
                exp10++;
                p++;
            } while (p < end && FP_IS_DIGIT(*p));
        }
    } else {
        return NULL;
    }

#ifdef FP_INT
    /* Up to 18 digits fit in a signed long long and cannot have been
     * truncated. Only a decimal point or exponent can extend the number. */
    if (YAJL_FP_LIKELY(digits <= 18 && (p == end || (*p != '.' && (*p | 0x20) != 'e')))) {
        FP_INT(ctx, neg ? -(long long)mant : (long long)mant);
        return p;
    }
#endif
    if (p < end && *p == '.') {
        const unsigned char * frac_start;
        isFloat = 1;
        p++;
        frac_start = p;
        if (digits == 0) {
            while (p < end && *p == '0') {
                exp10--;
                p++;
            }
            if (p < end && FP_IS_DIGIT(*p)) {
                mant = (uint64_t)(*p - '0');
                digits = 1;
                exp10--;
                p++;
            }
        }
#ifdef YAJL_LITTLE_ENDIAN
        if (end - p >= 8 && digits <= 11 && digits > 0) {
            uint64_t w = yajl_swar_load(p);
            if (yajl_fp_is_8digits(w)) {
                mant = mant * UINT64_C(100000000) + yajl_fp_parse_8digits(w);
                digits += 8;
                exp10 -= 8;
                p += 8;
            }
        }
        if (end - p >= 4 && digits <= 15 && digits > 0) {
            uint32_t w;
            memcpy(&w, p, sizeof(w));
            if (yajl_fp_is_4digits(w)) {
                mant = mant * UINT64_C(10000) + yajl_fp_parse_4digits(w);
                digits += 4;
                exp10 -= 4;
                p += 4;
            }
        }
#endif
        {
            const unsigned char * rem_start = p;
            int room = 19 - digits;
            const unsigned char * limit = (end - p > room) ? (p + room) : end;
            while (p < limit && FP_IS_DIGIT(*p)) {
                mant = mant * 10ULL + (uint64_t)(*p++ - '0');
            }
            {
                int got = (int)(p - rem_start);
                digits += got;
                exp10 -= got;
            }
            if (YAJL_FP_UNLIKELY(p < end && FP_IS_DIGIT(*p))) {
                do {
                    if (*p != '0') truncated = 1;
                    p++;
                } while (p < end && FP_IS_DIGIT(*p));
            }
        }
        if (YAJL_FP_UNLIKELY(p == frac_start)) return NULL;
    }

    if (YAJL_FP_UNLIKELY(p < end && (*p == 'e' || *p == 'E'))) {
        int exp_neg = 0;
        int64_t e = 0;
        isFloat = 1;
        p++;
        if (p < end && (*p == '+' || *p == '-')) {
            exp_neg = (*p == '-');
            p++;
        }
        if (p >= end || !FP_IS_DIGIT(*p)) return NULL;
        do {
            if (e < 100000) {
                e = e * 10 + (*p - '0');
            }
            p++;
        } while (p < end && FP_IS_DIGIT(*p));
        if (e >= 100000 && mant != 0) {
            truncated = 1;
        }
        exp10 += exp_neg ? -e : e;
    }

#ifdef FP_DOUBLE
    if (isFloat && YAJL_FP_LIKELY(!truncated)) {
        double d;
        if (YAJL_FP_LIKELY(yajl_eisel_lemire(mant, exp10, neg, &d))) {
            FP_DOUBLE(ctx, d);
            return p;
        }
    }
#endif
    FP_NUMBER(ctx, (const char *)start, (unsigned int)(p - start));
    return p;
}

#define FP_LITERAL(word, n)                                                             \
    (end - p >= (n) && memcmp(p, (word), (n)) == 0)

#ifdef FP_INT
/* Read a run of small unsigned integers at the start of an array. Only
 * commit a value when a comma proves the token is complete. The regular
 * parser handles the first other token, the last value and the closing ']'. */
YAJL_FP_NOINLINE const unsigned char *
yajl_fp_array_integers(void * ctx, const unsigned char * p, const unsigned char * end,
                       long valueLimit)
{
    /* Nine digits fit in a 32-bit Ruby Fixnum. Leave room to inspect the
     * comma and the byte after it without a bounds check on each digit. */
    while (end - p >= 11 && FP_VALUE_COUNT(ctx) < valueLimit) {
        const unsigned char * q = p + 1;
        unsigned int n = *p - '0';
        if (n > 9) break;
        if (n) {
            while (q < p + 9 && FP_IS_DIGIT(*q)) {
                n = n * 10 + (*q++ - '0');
            }
        }
        if (*q != ',') break;
        FP_INT(ctx, n);
        p = q + 1;
        if (YAJL_FP_UNLIKELY(*p == ' ')) p++;
    }
    return p;
}
#endif

/* When close is supplied, the caller has already lexed a root '[' or '{'.
 * Stop before its closing token so no top-level callback can fire speculatively.
 * The whole-string entry points pass NULL and still require end of input. */
YAJL_FP_INLINE int
yajl_fast_parse_impl(void * ctx, const unsigned char * p, const unsigned char * end,
                     int allowComments, const int checkUTF8, yajl_buf decodeBuf,
                     const unsigned char **close)
{
    const long limit = FP_DEPTH_LIMIT(ctx);
    const long valueLimit = FP_VALUE_LIMIT(ctx);
    long depth = 0;
    const unsigned char * s;
    const unsigned char * firstBs;
    int isAscii;

  value:
    /* Reserve a slot before each scalar or empty container. Closing a
     * nonempty container replaces at least one child with one value. */
    if (YAJL_FP_UNLIKELY(FP_VALUE_COUNT(ctx) >= valueLimit)) return 0;
    p = yajl_fp_skip(p, end, allowComments);
    if (YAJL_FP_UNLIKELY(!p || p >= end)) return 0;
    switch (*p) {
        case '{':
            p = yajl_fp_skip(p + 1, end, allowComments);
            if (YAJL_FP_UNLIKELY(!p || p >= end)) return 0;
            if (*p == '}') {
                if (close && !depth) return 0;
                p++;
                FP_EMPTY_MAP(ctx);
                goto after_value;
            }
            if (YAJL_FP_UNLIKELY(depth >= limit)) return 0;
            depth++;
            FP_START_MAP(ctx);
            goto key;
        case '[':
            p = yajl_fp_skip(p + 1, end, allowComments);
            if (YAJL_FP_UNLIKELY(!p || p >= end)) return 0;
            if (*p == ']') {
                if (close && !depth) return 0;
                p++;
                FP_EMPTY_ARRAY(ctx);
                goto after_value;
            }
            if (YAJL_FP_UNLIKELY(depth >= limit)) return 0;
            depth++;
            FP_START_ARRAY(ctx);
#ifdef FP_INT
            if (FP_IS_DIGIT(*p)) p = yajl_fp_array_integers(ctx, p, end, valueLimit);
#endif
            goto value;
        case '"':
            s = p + 1;
            p = yajl_fp_string(s, end, checkUTF8, &firstBs, &isAscii);
            if (YAJL_FP_UNLIKELY(!p)) return 0;
            if (YAJL_FP_UNLIKELY(firstBs != NULL)) {
                if (!yajl_fp_decode_and_emit(ctx, s, p, firstBs, decodeBuf, 0)) return 0;
            } else if (isAscii) {
                FP_STRING_ASCII(ctx, s, (unsigned int)(p - s));
            } else {
                FP_STRING(ctx, s, (unsigned int)(p - s));
            }
            p++;
            goto after_value;
        case 't':
            if (YAJL_FP_UNLIKELY(!FP_LITERAL("true", 4))) return 0;
            p += 4;
            FP_BOOL(ctx, 1);
            goto after_value;
        case 'f':
            if (YAJL_FP_UNLIKELY(!FP_LITERAL("false", 5))) return 0;
            p += 5;
            FP_BOOL(ctx, 0);
            goto after_value;
        case 'n':
            if (YAJL_FP_UNLIKELY(!FP_LITERAL("null", 4))) return 0;
            p += 4;
            FP_NULL(ctx);
            goto after_value;
        case '-': case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9':
            p = yajl_fp_number(ctx, p, end);
            if (YAJL_FP_UNLIKELY(!p)) return 0;
            goto after_value;
        default:
            return 0;
    }

  key:
    if (YAJL_FP_UNLIKELY(FP_VALUE_COUNT(ctx) >= valueLimit)) return 0;
    /* p is at a non-space byte in an open object, where a key must be. */
    if (YAJL_FP_UNLIKELY(*p != '"')) return 0;
    s = p + 1;
    p = yajl_fp_string(s, end, checkUTF8, &firstBs, &isAscii);
    if (YAJL_FP_UNLIKELY(!p)) return 0;
    if (YAJL_FP_UNLIKELY(firstBs != NULL)) {
        if (!yajl_fp_decode_and_emit(ctx, s, p, firstBs, decodeBuf, 1)) return 0;
    } else {
        FP_KEY(ctx, s, (unsigned int)(p - s));
    }
    p = yajl_fp_skip(p + 1, end, allowComments);
    if (YAJL_FP_UNLIKELY(!p || p >= end || *p != ':')) return 0;
    p++;
    goto value;

  after_value:
    if (YAJL_FP_UNLIKELY(depth == 0)) {
        /* A streamed container can only succeed where we set *close below. */
        if (close) return 0;
        p = yajl_fp_skip(p, end, allowComments);
        return p == end;
    }
    p = yajl_fp_skip(p, end, allowComments);
    if (YAJL_FP_UNLIKELY(!p || p >= end)) return 0;
    if (FP_IS_MAP(ctx, depth)) {
        if (*p == ',') {
            p = yajl_fp_skip(p + 1, end, allowComments);
            if (YAJL_FP_UNLIKELY(!p || p >= end)) return 0;
            goto key;
        }
        if (*p == '}') {
            if (close && depth == 1) {
                *close = p;
                return 1;
            }
            p++;
            depth--;
            FP_END_MAP(ctx);
            goto after_value;
        }
        return 0;
    }
    if (*p == ',') {
        p++;
        goto value;
    }
    if (*p == ']') {
        if (close && depth == 1) {
            *close = p;
            return 1;
        }
        p++;
        depth--;
        FP_END_ARRAY(ctx);
        goto after_value;
    }
    return 0;
}

YAJL_FP_NOINLINE int
yajl_fast_parse_utf8(void * ctx, const unsigned char * p, const unsigned char * end,
                     int allowComments, yajl_buf decodeBuf)
{
    return yajl_fast_parse_impl(ctx, p, end, allowComments, 1, decodeBuf, NULL);
}

YAJL_FP_NOINLINE int
yajl_fast_parse_raw(void * ctx, const unsigned char * p, const unsigned char * end,
                    int allowComments, yajl_buf decodeBuf)
{
    return yajl_fast_parse_impl(ctx, p, end, allowComments, 0, decodeBuf, NULL);
}

/* Returns 1 if the text was one complete value and every event for it was reported, else 0. */
static int
yajl_fast_parse(void * ctx, const unsigned char * p, const unsigned char * end,
                int allowComments, int checkUTF8, yajl_buf decodeBuf)
{
    if (YAJL_FP_LIKELY(checkUTF8)) {
        return yajl_fast_parse_utf8(ctx, p, end, allowComments, decodeBuf);
    }
    return yajl_fast_parse_raw(ctx, p, end, allowComments, decodeBuf);
}

#endif
