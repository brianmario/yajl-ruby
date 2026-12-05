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
 *   FP_KEY(ctx, ptr, len), FP_START_MAP(ctx), FP_END_MAP(ctx), FP_START_ARRAY(ctx), FP_END_ARRAY(ctx)
 * with ptr a const unsigned char * (const char * for FP_NUMBER) and len an unsigned int.
 */
#ifndef __YAJL_FAST_PARSE_H__
#define __YAJL_FAST_PARSE_H__

#include <stdint.h>
#include <string.h>
#include "yajl_buf.h"
#include "yajl_encode.h"
#include "yajl_swar.h"
#ifdef FP_DOUBLE
#include "yajl_strtod.h"
#endif

#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || \
    defined(__aarch64__) || defined(__x86_64__) || defined(_M_X64) || defined(_M_ARM64)
#  define YAJL_FP_LE 1
#endif

/* Deeper nesting is left to yajl, so the container stack needs no allocation. */
#define FP_MAX_DEPTH 4096

#define FP_IS_WS(c) ((c) == ' ' || (c) == '\n' || (c) == '\r' || (c) == '\t' || (c) == '\v' || (c) == '\f')
#define FP_IS_DIGIT(c) ((c) >= '0' && (c) <= '9')
#define FP_IS_HEX(c) (FP_IS_DIGIT(c) || ((c) >= 'a' && (c) <= 'f') || ((c) >= 'A' && (c) <= 'F'))

/* Skips whitespace and comments. Returns NULL where yajl would report an error, or wait for more
 * input (a comment that doesn't end). */
static inline const unsigned char *
yajl_fp_skip(const unsigned char * p, const unsigned char * end, int allowComments)
{
    for (;;) {
        while (p < end && FP_IS_WS(*p)) {
            p++;
            while (end - p >= 8 && yajl_swar_load(p) == YAJL_SWAR_ONES * ' ') {
                p += 8;
            }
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
                const unsigned char * q = memchr(p + 2, '\n', (size_t)(end - (p + 2)));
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

/* Scans a string body, p just past the opening quote. Returns the closing quote, or NULL. */
static inline const unsigned char *
yajl_fp_string(const unsigned char * p, const unsigned char * end, int checkUTF8, int * hasEscapes)
{
    for (;;) {
        unsigned char c;

        if (checkUTF8) {
            while (end - p >= 8) {
                uint64_t v = yajl_swar_load(p);
                if (yajl_swar_json_special(v) | (v & YAJL_SWAR_HIGHS)) break;
                p += 8;
            }
        } else {
            while (end - p >= 8 && !yajl_swar_json_special(yajl_swar_load(p))) {
                p += 8;
            }
        }
        if (p >= end) {
            return NULL;
        }
        c = *p;
        if (c == '"') {
            return p;
        } else if (c == '\\') {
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
            *hasEscapes = 1;
        } else if (c < 0x20) {
            return NULL;
        } else if (c >= 0x80 && checkUTF8) {
            long n;
            if ((c >> 5) == 0x6) n = 2;
            else if ((c >> 4) == 0x0e) n = 3;
            else if ((c >> 3) == 0x1e) n = 4;
            else return NULL;
            if (end - p < n || (p[1] >> 6) != 0x2 ||
                (n > 2 && (p[2] >> 6) != 0x2) || (n > 3 && (p[3] >> 6) != 0x2)) {
                return NULL;
            }
            p += n;
        } else {
            p++;
        }
    }
}

#ifdef YAJL_FP_LE
static inline int yajl_fp_is_8digits(uint64_t v)
{
    return ((v & UINT64_C(0xF0F0F0F0F0F0F0F0)) == UINT64_C(0x3030303030303030)) &&
           (((v + UINT64_C(0x0606060606060606)) & UINT64_C(0xF0F0F0F0F0F0F0F0)) == UINT64_C(0x3030303030303030));
}

static inline uint32_t yajl_fp_parse_8digits(uint64_t v)
{
    uint64_t mask = UINT64_C(0x000000FF000000FF);
    uint64_t mul1 = UINT64_C(0x000F424000000064);
    uint64_t mul2 = UINT64_C(0x0000271000000001);
    v -= UINT64_C(0x3030303030303030);
    v = (v * 10ULL) + (v >> 8);
    return (uint32_t)((((v & mask) * mul1) + (((v >> 16) & mask) * mul2)) >> 32);
}
#endif

/* Scans and parses a number in one pass by yajl's grammar. Emits FP_INT / FP_DOUBLE when
 * available and exact, otherwise FP_NUMBER. Returns the byte after the number, or NULL on error. */
static inline const unsigned char *
yajl_fp_number(void * ctx, const unsigned char * p, const unsigned char * end)
{
    const unsigned char * start = p;
    int neg = 0, isFloat = 0, truncated = 0, digits = 0;
    uint64_t mant = 0;
    int64_t exp10 = 0;

    if (p < end && *p == '-') {
        neg = 1;
        p++;
    }
    if (p >= end) return NULL;

    if (*p == '0') {
        p++;
    } else if (*p >= '1' && *p <= '9') {
        mant = (uint64_t)(*p - '0');
        digits = 1;
        p++;
#ifdef YAJL_FP_LE
        while (end - p >= 8 && digits <= 11) {
            uint64_t w = yajl_swar_load(p);
            if (!yajl_fp_is_8digits(w)) break;
            mant = mant * UINT64_C(100000000) + yajl_fp_parse_8digits(w);
            digits += 8;
            p += 8;
        }
#endif
        while (p < end && FP_IS_DIGIT(*p)) {
            unsigned int d = (unsigned int)(*p - '0');
            if (digits < 19) {
                mant = mant * 10ULL + d;
                digits++;
            } else {
                if (d != 0) truncated = 1;
                exp10++;
            }
            p++;
        }
    } else {
        return NULL;
    }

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
#ifdef YAJL_FP_LE
        while (end - p >= 8 && digits <= 11 && digits > 0) {
            uint64_t w = yajl_swar_load(p);
            if (!yajl_fp_is_8digits(w)) break;
            mant = mant * UINT64_C(100000000) + yajl_fp_parse_8digits(w);
            digits += 8;
            exp10 -= 8;
            p += 8;
        }
#endif
        while (p < end && FP_IS_DIGIT(*p)) {
            unsigned int d = (unsigned int)(*p - '0');
            if (digits < 19) {
                mant = mant * 10ULL + d;
                digits++;
                exp10--;
            } else {
                if (d != 0) truncated = 1;
            }
            p++;
        }
        if (p == frac_start) return NULL;
    }

    if (p < end && (*p == 'e' || *p == 'E')) {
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

#ifdef FP_INT
    if (!isFloat && digits <= 18 && !truncated) {
        FP_INT(ctx, neg ? -(long long)mant : (long long)mant);
        return p;
    }
#endif
#ifdef FP_DOUBLE
    if (isFloat && !truncated) {
        double d;
        if (yajl_eisel_lemire(mant, exp10, neg, &d)) {
            FP_DOUBLE(ctx, d);
            return p;
        }
    }
#endif
    FP_NUMBER(ctx, (const char *)start, (unsigned int)(p - start));
    return p;
}

/* Reports a scanned string (s to e, without quotes) through HOOK, decoding escapes into decodeBuf.
 * Gives up if the buffer fails. */
#define FP_EMIT_STRING(HOOK, s, e, hasEscapes)                                          \
    do {                                                                                \
        if (hasEscapes) {                                                               \
            yajl_buf_clear(decodeBuf);                                                  \
            yajl_string_decode(decodeBuf, (s), (unsigned int)((e) - (s)));              \
            if (yajl_buf_err(decodeBuf)) return 0;                                      \
            HOOK(ctx, yajl_buf_data(decodeBuf), yajl_buf_len(decodeBuf));               \
        } else {                                                                        \
            HOOK(ctx, (s), (unsigned int)((e) - (s)));                                  \
        }                                                                               \
    } while (0)

#define FP_LITERAL(word, n)                                                             \
    (end - p >= (n) && memcmp(p, (word), (n)) == 0)

/* Returns 1 if the text was one complete value and every event for it was reported, else 0. */
static int
yajl_fast_parse(void * ctx, const unsigned char * p, const unsigned char * end,
                int allowComments, int checkUTF8, yajl_buf decodeBuf)
{
    uint64_t isMap[FP_MAX_DEPTH / 64];
    long depth = 0;
    const unsigned char * s;
    int hasEscapes;

  value:
    p = yajl_fp_skip(p, end, allowComments);
    if (!p || p >= end) return 0;
    switch (*p) {
        case '{':
            if (depth >= FP_MAX_DEPTH) return 0;
            isMap[depth / 64] |= (uint64_t)1 << (depth % 64);
            depth++;
            FP_START_MAP(ctx);
            p = yajl_fp_skip(p + 1, end, allowComments);
            if (!p || p >= end) return 0;
            if (*p == '}') {
                p++;
                depth--;
                FP_END_MAP(ctx);
                goto after_value;
            }
            goto key;
        case '[':
            if (depth >= FP_MAX_DEPTH) return 0;
            isMap[depth / 64] &= ~((uint64_t)1 << (depth % 64));
            depth++;
            FP_START_ARRAY(ctx);
            p = yajl_fp_skip(p + 1, end, allowComments);
            if (!p || p >= end) return 0;
            if (*p == ']') {
                p++;
                depth--;
                FP_END_ARRAY(ctx);
                goto after_value;
            }
            goto value;
        case '"':
            s = p + 1;
            hasEscapes = 0;
            p = yajl_fp_string(s, end, checkUTF8, &hasEscapes);
            if (!p) return 0;
            FP_EMIT_STRING(FP_STRING, s, p, hasEscapes);
            p++;
            goto after_value;
        case 't':
            if (!FP_LITERAL("true", 4)) return 0;
            p += 4;
            FP_BOOL(ctx, 1);
            goto after_value;
        case 'f':
            if (!FP_LITERAL("false", 5)) return 0;
            p += 5;
            FP_BOOL(ctx, 0);
            goto after_value;
        case 'n':
            if (!FP_LITERAL("null", 4)) return 0;
            p += 4;
            FP_NULL(ctx);
            goto after_value;
        case '-': case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9':
            p = yajl_fp_number(ctx, p, end);
            if (!p) return 0;
            goto after_value;
        default:
            return 0;
    }

  key:
    /* p is at a non-space byte in an open object, where a key must be. */
    if (*p != '"') return 0;
    s = p + 1;
    hasEscapes = 0;
    p = yajl_fp_string(s, end, checkUTF8, &hasEscapes);
    if (!p) return 0;
    FP_EMIT_STRING(FP_KEY, s, p, hasEscapes);
    p = yajl_fp_skip(p + 1, end, allowComments);
    if (!p || p >= end || *p != ':') return 0;
    p++;
    goto value;

  after_value:
    if (depth == 0) {
        p = yajl_fp_skip(p, end, allowComments);
        return p == end;
    }
    p = yajl_fp_skip(p, end, allowComments);
    if (!p || p >= end) return 0;
    if (isMap[(depth - 1) / 64] & ((uint64_t)1 << ((depth - 1) % 64))) {
        if (*p == ',') {
            p = yajl_fp_skip(p + 1, end, allowComments);
            if (!p || p >= end) return 0;
            goto key;
        }
        if (*p == '}') {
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
        p++;
        depth--;
        FP_END_ARRAY(ctx);
        goto after_value;
    }
    return 0;
}

#endif
