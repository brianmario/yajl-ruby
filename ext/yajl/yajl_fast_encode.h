/*
 * Direct JSON encoder for Ruby objects.
 *
 * Writes straight into a stack buffer (spilling to a growable Ruby UTF-8 String when output
 * exceeds YAJL_ENC_STACK_SIZE), bypassing yajl_gen's state machine and avoiding the extra final
 * copy into a Ruby String. Supports plain, pretty, html_safe, entities, IO streaming, and
 * on_progress callbacks with byte-for-byte identical output to yajl_gen.
 */
#ifndef __YAJL_FAST_ENCODE_H__
#define __YAJL_FAST_ENCODE_H__

#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include "yajl_swar.h"
#include "yajl_dtoa.h"

#if defined(__aarch64__) || defined(_M_ARM64)
#  define YAJL_ENC_NEON 1
#  include <arm_neon.h>
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#  define YAJL_ENC_SSE2 1
#  include <emmintrin.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define YAJL_ENC_ALWAYS_INLINE static inline __attribute__((always_inline))
#  define YAJL_ENC_NOINLINE static __attribute__((noinline))
#  define YAJL_ENC_NORETURN __attribute__((noreturn))
#elif defined(_MSC_VER)
#  define YAJL_ENC_ALWAYS_INLINE static __forceinline
#  define YAJL_ENC_NOINLINE static __declspec(noinline)
#  define YAJL_ENC_NORETURN __declspec(noreturn)
#else
#  define YAJL_ENC_ALWAYS_INLINE static inline
#  define YAJL_ENC_NOINLINE static
#  define YAJL_ENC_NORETURN
#endif

#define YAJL_ENC_STACK_SIZE 4096

/* Two-digit decimal lookup table ("00".."99"). */
static const char yajl_enc_digit_pairs[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

/* Escape bitmask matching yajl_encode.c:
 *   bit 0 (1): always escaped ('"', '\\', 0x00..0x1f)
 *   bit 1 (2): escaped when html_safe >= 1 ('/')
 *   bit 2 (4): inspected when html_safe == 2 ('<', '>', '&', 0xe2 for U+2028/U+2029)
 */
#define YAJL_ENC_ESC_ALWAYS  1
#define YAJL_ENC_ESC_SOLIDUS 2
#define YAJL_ENC_ESC_HTML    4

static const unsigned char yajl_enc_esc_table[256] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    0, 0, 1, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 2,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 4, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

static const char yajl_enc_hex_upper[17] = "0123456789ABCDEF";

typedef struct {
    char *buf;
    char *ptr;
    char *end;
    VALUE out;
    VALUE io;
    VALUE on_progress;
    const char *indent;
    size_t indent_len;
    unsigned int depth;
    int pretty;
    int html_safe;
    char stack_buf[YAJL_ENC_STACK_SIZE];
} yajl_enc_ctx;

static inline void yajl_enc_init(yajl_enc_ctx *ctx, int pretty, const char *indent,
                                 size_t indent_len, int html_safe, VALUE io, VALUE on_progress)
{
    ctx->buf = ctx->stack_buf;
    ctx->ptr = ctx->stack_buf;
    ctx->end = ctx->stack_buf + YAJL_ENC_STACK_SIZE;
    ctx->out = Qnil;
    ctx->io = io;
    ctx->on_progress = on_progress;
    ctx->indent = indent;
    ctx->indent_len = indent_len;
    ctx->depth = 0;
    ctx->pretty = pretty;
    ctx->html_safe = html_safe;
}

YAJL_ENC_NOINLINE void yajl_enc_grow(yajl_enc_ctx *ctx, size_t need)
{
    size_t used = (size_t)(ctx->ptr - ctx->buf);
    size_t cur_capa = (size_t)(ctx->end - ctx->buf);
    size_t new_capa;

    if (need > (size_t)LONG_MAX - used) {
        rb_raise(cEncodeError, "YAJL internal error: failed to allocate memory");
    }
    new_capa = cur_capa * 2;
    if (new_capa < 8192) {
        new_capa = 8192;
    }
    if (new_capa < used + need) {
        new_capa = used + need;
        /* Round up slightly to avoid repeated reallocs on sequential large strings. */
        if (new_capa < (size_t)LONG_MAX / 2) {
            new_capa += new_capa >> 2;
        }
    }
    if (ctx->out == Qnil) {
        ctx->out = rb_str_buf_new((long)new_capa);
        rb_enc_associate(ctx->out, utf8Encoding);
        ctx->buf = RSTRING_PTR(ctx->out);
        if (used > 0) {
            memcpy(ctx->buf, ctx->stack_buf, used);
        }
        ctx->ptr = ctx->buf + used;
        ctx->end = ctx->buf + new_capa;
    } else {
        rb_str_set_len(ctx->out, (long)used);
        rb_str_modify_expand(ctx->out, (long)(new_capa - used));
        ctx->buf = RSTRING_PTR(ctx->out);
        ctx->ptr = ctx->buf + used;
        ctx->end = ctx->buf + new_capa;
    }
}

static inline void yajl_enc_ensure(yajl_enc_ctx *ctx, size_t need)
{
    if (RB_UNLIKELY((size_t)(ctx->end - ctx->ptr) < need)) {
        yajl_enc_grow(ctx, need);
    }
}

/* Save/restore buffer pointers around Ruby calls that could trigger GC/compaction. */
static inline size_t yajl_enc_sync_before_ruby(yajl_enc_ctx *ctx)
{
    size_t used = (size_t)(ctx->ptr - ctx->buf);
    if (ctx->out != Qnil) {
        rb_str_set_len(ctx->out, (long)used);
    }
    return used;
}

static inline void yajl_enc_sync_after_ruby(yajl_enc_ctx *ctx, size_t used)
{
    if (ctx->out != Qnil) {
        size_t capa = (size_t)(ctx->end - ctx->buf);
        ctx->buf = RSTRING_PTR(ctx->out);
        ctx->ptr = ctx->buf + used;
        ctx->end = ctx->buf + capa;
    }
}

YAJL_ENC_NOINLINE void yajl_enc_flush_chunk(yajl_enc_ctx *ctx)
{
    size_t used = (size_t)(ctx->ptr - ctx->buf);
    VALUE chunk = rb_str_new(ctx->buf, (long)used);
    /* Reset buffer before calling into Ruby so re-entrant writes start clean. */
    ctx->ptr = ctx->buf;
    if (ctx->out != Qnil) {
        rb_str_set_len(ctx->out, 0);
    }
    if (ctx->io != Qnil) {
        rb_io_write(ctx->io, chunk);
    } else if (ctx->on_progress != Qnil) {
        rb_funcall(ctx->on_progress, intern_call, 1, chunk);
    }
    if (ctx->out != Qnil) {
        size_t capa = (size_t)(ctx->end - ctx->buf);
        ctx->buf = RSTRING_PTR(ctx->out);
        ctx->ptr = ctx->buf;
        ctx->end = ctx->buf + capa;
    }
}

static inline void yajl_enc_maybe_flush(yajl_enc_ctx *ctx)
{
    if (RB_UNLIKELY((size_t)(ctx->ptr - ctx->buf) >= WRITE_BUFSIZE)) {
        yajl_enc_flush_chunk(ctx);
    }
}

static inline void yajl_enc_write_indent(yajl_enc_ctx *ctx, unsigned int depth)
{
    size_t total = ctx->indent_len * depth;
    unsigned int i;
    if (total == 0) return;
    yajl_enc_ensure(ctx, total);
    if (ctx->indent_len == 2 && ctx->indent[0] == ' ' && ctx->indent[1] == ' ') {
        memset(ctx->ptr, ' ', total);
        ctx->ptr += total;
    } else if (ctx->indent_len == 1) {
        memset(ctx->ptr, ctx->indent[0], total);
        ctx->ptr += total;
    } else {
        for (i = 0; i < depth; i++) {
            memcpy(ctx->ptr, ctx->indent, ctx->indent_len);
            ctx->ptr += ctx->indent_len;
        }
    }
}

/* Writes exactly 4 zero-padded decimal digits for v in 0..9999. */
YAJL_ENC_ALWAYS_INLINE char *yajl_enc_write_u4(char *dst, uint32_t v)
{
    uint32_t hi = v / 100U;
    uint32_t lo = v - hi * 100U;
    memcpy(dst, yajl_enc_digit_pairs + hi * 2, 2);
    memcpy(dst + 2, yajl_enc_digit_pairs + lo * 2, 2);
    return dst + 4;
}

/* Writes 1..4 decimal digits (no leading zeros) for v in 0..9999. */
YAJL_ENC_ALWAYS_INLINE char *yajl_enc_write_u4_trim(char *dst, uint32_t v)
{
    if (v < 10U) {
        *dst++ = (char)('0' + v);
        return dst;
    }
    if (v < 100U) {
        memcpy(dst, yajl_enc_digit_pairs + v * 2, 2);
        return dst + 2;
    }
    {
        uint32_t hi = v / 100U;
        uint32_t lo = v - hi * 100U;
        if (hi >= 10U) {
            memcpy(dst, yajl_enc_digit_pairs + hi * 2, 2);
            dst += 2;
        } else {
            *dst++ = (char)('0' + hi);
        }
        memcpy(dst, yajl_enc_digit_pairs + lo * 2, 2);
        return dst + 2;
    }
}

/* Writes 1..8 decimal digits (no leading zeros) for v in 0..99999999. */
YAJL_ENC_ALWAYS_INLINE char *yajl_enc_write_u8_trim(char *dst, uint32_t v)
{
    if (v < 10000U) {
        return yajl_enc_write_u4_trim(dst, v);
    }
    {
        uint32_t hi = v / 10000U;
        uint32_t lo = v - hi * 10000U;
        dst = yajl_enc_write_u4_trim(dst, hi);
        return yajl_enc_write_u4(dst, lo);
    }
}

/* Writes exactly 8 zero-padded decimal digits for v in 0..99999999. */
YAJL_ENC_ALWAYS_INLINE char *yajl_enc_write_u8(char *dst, uint32_t v)
{
    uint32_t hi = v / 10000U;
    uint32_t lo = v - hi * 10000U;
    dst = yajl_enc_write_u4(dst, hi);
    return yajl_enc_write_u4(dst, lo);
}

/* Slow path for unsigned integers >= 10^8 (9..20 digits). No stack buffer, no stack canary. */
YAJL_ENC_NOINLINE char *yajl_enc_write_u64_big(char *dst, uint64_t u)
{
    if (u < UINT64_C(10000000000000000)) {
        uint32_t hi = (uint32_t)(u / UINT64_C(100000000));
        uint32_t lo = (uint32_t)(u - (uint64_t)hi * UINT64_C(100000000));
        dst = yajl_enc_write_u8_trim(dst, hi);
        return yajl_enc_write_u8(dst, lo);
    }
    {
        uint32_t top = (uint32_t)(u / UINT64_C(10000000000000000));
        uint64_t rem = u - (uint64_t)top * UINT64_C(10000000000000000);
        uint32_t mid = (uint32_t)(rem / UINT64_C(100000000));
        uint32_t lo  = (uint32_t)(rem - (uint64_t)mid * UINT64_C(100000000));
        dst = yajl_enc_write_u4_trim(dst, top);
        dst = yajl_enc_write_u8(dst, mid);
        return yajl_enc_write_u8(dst, lo);
    }
}

/* Writes a signed long directly into dst (caller must ensure >= 24 bytes free). */
YAJL_ENC_ALWAYS_INLINE char *yajl_enc_write_long(char *dst, long val)
{
    uint64_t u;
    if (val < 0) {
        *dst++ = '-';
        u = 1ULL + (uint64_t)(unsigned long)(-(val + 1));
    } else {
        u = (uint64_t)(unsigned long)val;
    }
    if (RB_LIKELY(u < UINT64_C(100000000))) {
        return yajl_enc_write_u8_trim(dst, (uint32_t)u);
    }
    return yajl_enc_write_u64_big(dst, u);
}

/* Writes a single escape sequence for byte c (html_safe == 0). Caller must ensure >= 6 bytes. */
static inline char *yajl_enc_write_escape_plain(char *dst, unsigned char c)
{
    switch (c) {
        case '"':  dst[0] = '\\'; dst[1] = '"';  return dst + 2;
        case '\\': dst[0] = '\\'; dst[1] = '\\'; return dst + 2;
        case '\n': dst[0] = '\\'; dst[1] = 'n';  return dst + 2;
        case '\r': dst[0] = '\\'; dst[1] = 'r';  return dst + 2;
        case '\t': dst[0] = '\\'; dst[1] = 't';  return dst + 2;
        case '\b': dst[0] = '\\'; dst[1] = 'b';  return dst + 2;
        case '\f': dst[0] = '\\'; dst[1] = 'f';  return dst + 2;
        default:
            dst[0] = '\\';
            dst[1] = 'u';
            dst[2] = '0';
            dst[3] = '0';
            dst[4] = yajl_enc_hex_upper[c >> 4];
            dst[5] = yajl_enc_hex_upper[c & 0x0F];
            return dst + 6;
    }
}

/* Encodes a quoted JSON string with fused SIMD scan-and-copy for the plain (html_safe == 0) mode. */
static inline void yajl_enc_string_plain(yajl_enc_ctx *ctx, const unsigned char *s, size_t len)
{
    const unsigned char *end = s + len;
    char *dst;

    /* Reserve room for opening/closing quotes, all raw bytes, and 16-byte SIMD store slack. */
    yajl_enc_ensure(ctx, len + 2 + 16);
    dst = ctx->ptr;
    *dst++ = '"';

#ifdef YAJL_ENC_NEON
    {
        const uint8x16_t v_ctrl = vdupq_n_u8(0x20);
        const uint8x16_t v_quot = vdupq_n_u8('"');
        const uint8x16_t v_bslh = vdupq_n_u8('\\');
        while (end - s >= 16) {
            uint8x16_t v = vld1q_u8(s);
            uint8x16_t any = vorrq_u8(vorrq_u8(vcltq_u8(v, v_ctrl), vceqq_u8(v, v_quot)),
                                      vceqq_u8(v, v_bslh));
            vst1q_u8((uint8_t *)dst, v);
            if (RB_LIKELY(vmaxvq_u8(any) == 0)) {
                s += 16;
                dst += 16;
                continue;
            }
            {
                /* Narrow 16 byte masks (0x00/0xff) to 16 nibbles (4 bits/lane) and find first set. */
                uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(any), 4)), 0);
                unsigned int pos = (unsigned int)(__builtin_ctzll(mask) >> 2);
                s += pos;
                dst += pos;
                /* Ensure room for this escape (<=6) + remaining bytes + closing quote + SIMD slack. */
                ctx->ptr = dst;
                yajl_enc_ensure(ctx, (size_t)(end - s) + 24);
                dst = yajl_enc_write_escape_plain(ctx->ptr, *s++);
            }
        }
    }
#elif defined(YAJL_ENC_SSE2)
    {
        const __m128i v_zero = _mm_setzero_si128();
        const __m128i v_e0   = _mm_set1_epi8((char)0xe0);
        const __m128i v_quot = _mm_set1_epi8('"');
        const __m128i v_bslh = _mm_set1_epi8('\\');
        while (end - s >= 16) {
            __m128i v = _mm_loadu_si128((const __m128i *)s);
            __m128i c1 = _mm_cmpeq_epi8(_mm_and_si128(v, v_e0), v_zero);
            __m128i c2 = _mm_cmpeq_epi8(v, v_quot);
            __m128i c3 = _mm_cmpeq_epi8(v, v_bslh);
            int mask = _mm_movemask_epi8(_mm_or_si128(_mm_or_si128(c1, c2), c3));
            _mm_storeu_si128((__m128i *)dst, v);
            if (RB_LIKELY(mask == 0)) {
                s += 16;
                dst += 16;
                continue;
            }
            {
                unsigned int pos = (unsigned int)__builtin_ctz((unsigned int)mask);
                s += pos;
                dst += pos;
                ctx->ptr = dst;
                yajl_enc_ensure(ctx, (size_t)(end - s) + 24);
                dst = yajl_enc_write_escape_plain(ctx->ptr, *s++);
            }
        }
    }
#endif

    /* 8-byte SWAR for 8..15 byte strings and tails. */
    while (end - s >= 8) {
        uint64_t w = yajl_swar_load(s);
        if (RB_LIKELY(!yajl_swar_json_special(w))) {
            memcpy(dst, &w, 8);
            s += 8;
            dst += 8;
            continue;
        }
        break;
    }

    while (s < end) {
        unsigned char c = *s++;
        if (RB_LIKELY(!(yajl_enc_esc_table[c] & YAJL_ENC_ESC_ALWAYS))) {
            *dst++ = (char)c;
        } else {
            ctx->ptr = dst;
            yajl_enc_ensure(ctx, (size_t)(end - s) + 8);
            dst = yajl_enc_write_escape_plain(ctx->ptr, c);
        }
    }

    *dst++ = '"';
    ctx->ptr = dst;
}

/* Encodes a quoted JSON string with html_safe (1) or entities (2) escaping. */
YAJL_ENC_NOINLINE void yajl_enc_string_html(yajl_enc_ctx *ctx, const unsigned char *s, size_t len, int html_safe)
{
    const unsigned char mask = YAJL_ENC_ESC_ALWAYS
        | ((html_safe == 1 || html_safe == 2) ? YAJL_ENC_ESC_SOLIDUS : 0)
        | (html_safe == 2 ? YAJL_ENC_ESC_HTML : 0);
    size_t i = 0;
    char *dst;

    yajl_enc_ensure(ctx, len + 2 + 8);
    dst = ctx->ptr;
    *dst++ = '"';

    while (i < len) {
        unsigned char c = s[i];
        if (RB_LIKELY(!(yajl_enc_esc_table[c] & mask))) {
            *dst++ = (char)c;
            i++;
            continue;
        }
        ctx->ptr = dst;
        yajl_enc_ensure(ctx, (len - i) + 8);
        dst = ctx->ptr;
        if (c == '/') {
            dst[0] = '\\'; dst[1] = '/';
            dst += 2;
            i++;
        } else if (c == 0xe2) {
            if (len - i >= 3 && s[i + 1] == 0x80 && (s[i + 2] == 0xa8 || s[i + 2] == 0xa9)) {
                dst[0] = '\\'; dst[1] = 'u'; dst[2] = '2'; dst[3] = '0';
                dst[4] = '2'; dst[5] = (s[i + 2] == 0xa8) ? '8' : '9';
                dst += 6;
                i += 3;
            } else {
                *dst++ = (char)c;
                i++;
            }
        } else if (c == '<' || c == '>' || c == '&') {
            dst[0] = '\\'; dst[1] = 'u'; dst[2] = '0'; dst[3] = '0';
            dst[4] = yajl_enc_hex_upper[c >> 4];
            dst[5] = yajl_enc_hex_upper[c & 0x0F];
            dst += 6;
            i++;
        } else {
            dst = yajl_enc_write_escape_plain(dst, c);
            i++;
        }
    }

    *dst++ = '"';
    ctx->ptr = dst;
}

static inline void yajl_enc_string(yajl_enc_ctx *ctx, const unsigned char *s, size_t len, const int html_safe_mode)
{
    if (html_safe_mode == 0) {
        yajl_enc_string_plain(ctx, s, len);
    } else {
        yajl_enc_string_html(ctx, s, len, ctx->html_safe);
    }
}

/* Forward declarations for mutually recursive container/value encoders. */
static void yajl_enc_value_fast(yajl_enc_ctx *ctx, VALUE obj);
static void yajl_enc_value_full(yajl_enc_ctx *ctx, VALUE obj);

typedef struct {
    yajl_enc_ctx *ctx;
    int first;
} yajl_enc_hash_iter;

YAJL_ENC_ALWAYS_INLINE void yajl_enc_write_raw(yajl_enc_ctx *ctx, const char *s, size_t len)
{
    yajl_enc_ensure(ctx, len);
    if (len > 0) {
        memcpy(ctx->ptr, s, len);
        ctx->ptr += len;
    }
}

YAJL_ENC_NOINLINE YAJL_ENC_NORETURN void yajl_enc_raise_invalid_float(double d)
{
    if (isnan(d)) {
        rb_raise(cEncodeError, "'NaN' is an invalid number");
    }
    rb_raise(cEncodeError, "'%sInfinity' is an invalid number", d < 0 ? "-" : "");
}

static inline void yajl_enc_float(yajl_enc_ctx *ctx, VALUE obj)
{
    double d = RFLOAT_VALUE(obj);
    if (RB_UNLIKELY(isnan(d) || isinf(d))) {
        yajl_enc_raise_invalid_float(d);
    }
    yajl_enc_ensure(ctx, 32);
    ctx->ptr = yajl_dtoa_ruby(ctx->ptr, d);
}

/* Encodes a Ruby Bignum using #to_s. */
YAJL_ENC_NOINLINE void yajl_enc_bignum(yajl_enc_ctx *ctx, VALUE obj)
{
    size_t used = yajl_enc_sync_before_ruby(ctx);
    VALUE str = rb_funcall(obj, intern_to_s, 0);
    yajl_enc_sync_after_ruby(ctx, used);
    yajl_enc_write_raw(ctx, RSTRING_PTR(str), (size_t)RSTRING_LEN(str));
    RB_GC_GUARD(str);
}

YAJL_ENC_NOINLINE void yajl_enc_custom_object(yajl_enc_ctx *ctx, VALUE obj, int html_safe_mode)
{
    size_t used = yajl_enc_sync_before_ruby(ctx);
    VALUE str;

    if (rb_respond_to(obj, intern_to_json)) {
        str = rb_funcall(obj, intern_to_json, 0);
        Check_Type(str, T_STRING);
        yajl_enc_sync_after_ruby(ctx, used);
        yajl_enc_write_raw(ctx, RSTRING_PTR(str), (size_t)RSTRING_LEN(str));
    } else {
        str = rb_funcall(obj, intern_to_s, 0);
        Check_Type(str, T_STRING);
        yajl_enc_sync_after_ruby(ctx, used);
        yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(str), (size_t)RSTRING_LEN(str), html_safe_mode);
    }
    RB_GC_GUARD(str);
}

YAJL_ENC_NOINLINE void yajl_enc_non_string_key(yajl_enc_ctx *ctx, VALUE key, int html_safe_mode)
{
    if (RB_TYPE_P(key, T_SYMBOL)) {
        VALUE str = rb_sym2str(key);
        yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(str), (size_t)RSTRING_LEN(str), html_safe_mode);
        RB_GC_GUARD(str);
    } else {
        size_t used = yajl_enc_sync_before_ruby(ctx);
        VALUE keyStr = rb_funcall(key, intern_to_s, 0);
        yajl_enc_sync_after_ruby(ctx, used);
        if (RB_LIKELY(RB_TYPE_P(keyStr, T_STRING))) {
            yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(keyStr), (size_t)RSTRING_LEN(keyStr), html_safe_mode);
        } else if (RB_TYPE_P(keyStr, T_SYMBOL)) {
            VALUE s = rb_sym2str(keyStr);
            yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(s), (size_t)RSTRING_LEN(s), html_safe_mode);
            RB_GC_GUARD(s);
        } else {
            /* Match yajl_gen_keys_must_be_strings for non-string key#to_s results. */
            rb_raise(cEncodeError, "YAJL internal error: attempted use of non-string object as key");
        }
        RB_GC_GUARD(keyStr);
    }
}

/* ---- Specialized fast path: plain (!pretty, html_safe == 0, no streaming) ---- */

static int yajl_enc_hash_fast_i(VALUE key, VALUE val, VALUE arg)
{
    yajl_enc_hash_iter *it = (yajl_enc_hash_iter *)arg;
    yajl_enc_ctx *ctx = it->ctx;

    if (!it->first) {
        yajl_enc_ensure(ctx, 1);
        *ctx->ptr++ = ',';
    } else {
        it->first = 0;
    }

    if (RB_LIKELY(RB_TYPE_P(key, T_STRING))) {
        yajl_enc_string_plain(ctx, (const unsigned char *)RSTRING_PTR(key), (size_t)RSTRING_LEN(key));
        RB_GC_GUARD(key);
    } else {
        yajl_enc_non_string_key(ctx, key, 0);
    }
    yajl_enc_ensure(ctx, 1);
    *ctx->ptr++ = ':';

    /* Inline the most frequent scalar value types to avoid an extra call frame. */
    if (RB_TYPE_P(val, T_STRING)) {
        yajl_enc_string_plain(ctx, (const unsigned char *)RSTRING_PTR(val), (size_t)RSTRING_LEN(val));
        RB_GC_GUARD(val);
    } else if (FIXNUM_P(val)) {
        yajl_enc_ensure(ctx, 24);
        ctx->ptr = yajl_enc_write_long(ctx->ptr, FIX2LONG(val));
    } else if (val == Qnil) {
        yajl_enc_ensure(ctx, 4);
        memcpy(ctx->ptr, "null", 4);
        ctx->ptr += 4;
    } else if (val == Qtrue) {
        yajl_enc_ensure(ctx, 4);
        memcpy(ctx->ptr, "true", 4);
        ctx->ptr += 4;
    } else if (val == Qfalse) {
        yajl_enc_ensure(ctx, 5);
        memcpy(ctx->ptr, "false", 5);
        ctx->ptr += 5;
    } else {
        yajl_enc_value_fast(ctx, val);
    }
    return ST_CONTINUE;
}

static void yajl_enc_value_fast(yajl_enc_ctx *ctx, VALUE obj)
{
    switch (TYPE(obj)) {
        case T_HASH: {
            size_t hlen;
            if (RB_UNLIKELY(++ctx->depth >= YAJL_MAX_DEPTH)) {
                rb_raise(cEncodeError, "Max nesting depth of %d exceeded", YAJL_MAX_DEPTH);
            }
            hlen = RHASH_SIZE(obj);
            if (hlen == 0) {
                yajl_enc_ensure(ctx, 2);
                ctx->ptr[0] = '{';
                ctx->ptr[1] = '}';
                ctx->ptr += 2;
                ctx->depth--;
                return;
            }
            if (hlen > 32 && hlen < (size_t)LONG_MAX / 8) {
                /* Each entry needs at least 5 bytes ("" + : + 0 + ,). */
                yajl_enc_ensure(ctx, hlen * 5 + 2);
            } else {
                yajl_enc_ensure(ctx, 1);
            }
            *ctx->ptr++ = '{';
            {
                yajl_enc_hash_iter it;
                it.ctx = ctx;
                it.first = 1;
                rb_hash_foreach(obj, yajl_enc_hash_fast_i, (VALUE)&it);
            }
            yajl_enc_ensure(ctx, 1);
            *ctx->ptr++ = '}';
            ctx->depth--;
            return;
        }
        case T_ARRAY: {
            long idx, len;
            const VALUE *elems;
            if (RB_UNLIKELY(++ctx->depth >= YAJL_MAX_DEPTH)) {
                rb_raise(cEncodeError, "Max nesting depth of %d exceeded", YAJL_MAX_DEPTH);
            }
            len = RARRAY_LEN(obj);
            if (len == 0) {
                yajl_enc_ensure(ctx, 2);
                ctx->ptr[0] = '[';
                ctx->ptr[1] = ']';
                ctx->ptr += 2;
                ctx->depth--;
                return;
            }
            if (len > 64 && (size_t)len < (size_t)LONG_MAX / 4) {
                /* Each element needs at least 2 bytes (value + comma). */
                yajl_enc_ensure(ctx, (size_t)len * 2 + 2);
            } else {
                yajl_enc_ensure(ctx, 1);
            }
            *ctx->ptr++ = '[';
            elems = RARRAY_CONST_PTR(obj);
            for (idx = 0; idx < len; idx++) {
                VALUE elem = elems[idx];
                if (FIXNUM_P(elem)) {
                    /* Tight register-resident run for contiguous Fixnums (e.g. integer arrays). */
                    char *dst = ctx->ptr;
                    char *end = ctx->end;
                    for (;;) {
                        if (RB_UNLIKELY((size_t)(end - dst) < 26)) {
                            ctx->ptr = dst;
                            yajl_enc_grow(ctx, 26);
                            dst = ctx->ptr;
                            end = ctx->end;
                            elems = RARRAY_CONST_PTR(obj);
                        }
                        if (idx > 0) *dst++ = ',';
                        dst = yajl_enc_write_long(dst, FIX2LONG(elem));
                        if (++idx >= len) {
                            ctx->ptr = dst;
                            goto array_done;
                        }
                        elem = elems[idx];
                        if (!FIXNUM_P(elem)) {
                            ctx->ptr = dst;
                            break;
                        }
                    }
                }
                if (RB_TYPE_P(elem, T_FLOAT)) {
                    /* Tight register-resident run for contiguous Floats (e.g. GeoJSON coordinate pairs). */
                    char *dst = ctx->ptr;
                    char *end = ctx->end;
                    for (;;) {
                        double d = RFLOAT_VALUE(elem);
                        if (RB_UNLIKELY(isnan(d) || isinf(d))) {
                            ctx->ptr = dst;
                            yajl_enc_raise_invalid_float(d);
                        }
                        if (RB_UNLIKELY((size_t)(end - dst) < 34)) {
                            ctx->ptr = dst;
                            yajl_enc_grow(ctx, 34);
                            dst = ctx->ptr;
                            end = ctx->end;
                            elems = RARRAY_CONST_PTR(obj);
                        }
                        if (idx > 0) *dst++ = ',';
                        dst = yajl_dtoa_ruby(dst, d);
                        if (++idx >= len) {
                            ctx->ptr = dst;
                            goto array_done;
                        }
                        elem = elems[idx];
                        if (!RB_TYPE_P(elem, T_FLOAT)) {
                            ctx->ptr = dst;
                            break;
                        }
                    }
                }
                if (RB_TYPE_P(elem, T_STRING)) {
                    if (idx > 0) {
                        yajl_enc_ensure(ctx, 1);
                        *ctx->ptr++ = ',';
                    }
                    yajl_enc_string_plain(ctx, (const unsigned char *)RSTRING_PTR(elem), (size_t)RSTRING_LEN(elem));
                    RB_GC_GUARD(elem);
                } else if (elem == Qnil) {
                    yajl_enc_ensure(ctx, 5);
                    if (idx > 0) *ctx->ptr++ = ',';
                    memcpy(ctx->ptr, "null", 4);
                    ctx->ptr += 4;
                } else if (elem == Qtrue) {
                    yajl_enc_ensure(ctx, 5);
                    if (idx > 0) *ctx->ptr++ = ',';
                    memcpy(ctx->ptr, "true", 4);
                    ctx->ptr += 4;
                } else if (elem == Qfalse) {
                    yajl_enc_ensure(ctx, 6);
                    if (idx > 0) *ctx->ptr++ = ',';
                    memcpy(ctx->ptr, "false", 5);
                    ctx->ptr += 5;
                } else {
                    if (idx > 0) {
                        yajl_enc_ensure(ctx, 1);
                        *ctx->ptr++ = ',';
                    }
                    yajl_enc_value_fast(ctx, elem);
                    /* A custom #to_s / #to_json may have mutated or grown the array. */
                    len = RARRAY_LEN(obj);
                    elems = RARRAY_CONST_PTR(obj);
                }
            }
          array_done:
            RB_GC_GUARD(obj);
            yajl_enc_ensure(ctx, 1);
            *ctx->ptr++ = ']';
            ctx->depth--;
            return;
        }
        case T_STRING:
            yajl_enc_string_plain(ctx, (const unsigned char *)RSTRING_PTR(obj), (size_t)RSTRING_LEN(obj));
            RB_GC_GUARD(obj);
            return;
        case T_FIXNUM:
            yajl_enc_ensure(ctx, 24);
            ctx->ptr = yajl_enc_write_long(ctx->ptr, FIX2LONG(obj));
            return;
        case T_NIL:
            yajl_enc_ensure(ctx, 4);
            memcpy(ctx->ptr, "null", 4);
            ctx->ptr += 4;
            return;
        case T_TRUE:
            yajl_enc_ensure(ctx, 4);
            memcpy(ctx->ptr, "true", 4);
            ctx->ptr += 4;
            return;
        case T_FALSE:
            yajl_enc_ensure(ctx, 5);
            memcpy(ctx->ptr, "false", 5);
            ctx->ptr += 5;
            return;
        case T_FLOAT:
            yajl_enc_float(ctx, obj);
            return;
        case T_BIGNUM:
            yajl_enc_bignum(ctx, obj);
            return;
        case T_SYMBOL: {
            VALUE s = rb_sym2str(obj);
            yajl_enc_string_plain(ctx, (const unsigned char *)RSTRING_PTR(s), (size_t)RSTRING_LEN(s));
            RB_GC_GUARD(s);
            return;
        }
        default:
            yajl_enc_custom_object(ctx, obj, 0);
            return;
    }
}

/* ---- Full-featured path: supports pretty, html_safe/entities, IO, on_progress ---- */

static int yajl_enc_hash_full_i(VALUE key, VALUE val, VALUE arg)
{
    yajl_enc_hash_iter *it = (yajl_enc_hash_iter *)arg;
    yajl_enc_ctx *ctx = it->ctx;

    if (ctx->io != Qnil || ctx->on_progress != Qnil) {
        yajl_enc_maybe_flush(ctx);
    }

    if (!it->first) {
        yajl_enc_ensure(ctx, 2);
        *ctx->ptr++ = ',';
        if (ctx->pretty) *ctx->ptr++ = '\n';
    } else {
        it->first = 0;
    }
    if (ctx->pretty) {
        yajl_enc_write_indent(ctx, ctx->depth);
    }

    if (RB_LIKELY(RB_TYPE_P(key, T_STRING))) {
        yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(key), (size_t)RSTRING_LEN(key), ctx->html_safe ? 1 : 0);
        RB_GC_GUARD(key);
    } else {
        yajl_enc_non_string_key(ctx, key, ctx->html_safe ? 1 : 0);
    }

    yajl_enc_ensure(ctx, 2);
    *ctx->ptr++ = ':';
    if (ctx->pretty) *ctx->ptr++ = ' ';

    yajl_enc_value_full(ctx, val);
    return ST_CONTINUE;
}

static void yajl_enc_value_full(yajl_enc_ctx *ctx, VALUE obj)
{
    if (ctx->io != Qnil || ctx->on_progress != Qnil) {
        yajl_enc_maybe_flush(ctx);
    }

    switch (TYPE(obj)) {
        case T_HASH: {
            if (RB_UNLIKELY(++ctx->depth >= YAJL_MAX_DEPTH)) {
                rb_raise(cEncodeError, "Max nesting depth of %d exceeded", YAJL_MAX_DEPTH);
            }
            yajl_enc_ensure(ctx, 2);
            *ctx->ptr++ = '{';
            if (ctx->pretty) *ctx->ptr++ = '\n';
            if (!RHASH_EMPTY_P(obj)) {
                yajl_enc_hash_iter it;
                it.ctx = ctx;
                it.first = 1;
                rb_hash_foreach(obj, yajl_enc_hash_full_i, (VALUE)&it);
            }
            ctx->depth--;
            if (ctx->pretty) {
                yajl_enc_ensure(ctx, 1);
                *ctx->ptr++ = '\n';
                yajl_enc_write_indent(ctx, ctx->depth);
            }
            yajl_enc_ensure(ctx, 1);
            *ctx->ptr++ = '}';
            return;
        }
        case T_ARRAY: {
            long idx;
            if (RB_UNLIKELY(++ctx->depth >= YAJL_MAX_DEPTH)) {
                rb_raise(cEncodeError, "Max nesting depth of %d exceeded", YAJL_MAX_DEPTH);
            }
            yajl_enc_ensure(ctx, 2);
            *ctx->ptr++ = '[';
            if (ctx->pretty) *ctx->ptr++ = '\n';
            for (idx = 0; idx < RARRAY_LEN(obj); idx++) {
                if (idx > 0) {
                    yajl_enc_ensure(ctx, 2);
                    *ctx->ptr++ = ',';
                    if (ctx->pretty) *ctx->ptr++ = '\n';
                }
                if (ctx->pretty) {
                    yajl_enc_write_indent(ctx, ctx->depth);
                }
                yajl_enc_value_full(ctx, RARRAY_AREF(obj, idx));
            }
            ctx->depth--;
            if (ctx->pretty) {
                yajl_enc_ensure(ctx, 1);
                *ctx->ptr++ = '\n';
                yajl_enc_write_indent(ctx, ctx->depth);
            }
            yajl_enc_ensure(ctx, 1);
            *ctx->ptr++ = ']';
            return;
        }
        case T_STRING:
            yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(obj), (size_t)RSTRING_LEN(obj), ctx->html_safe ? 1 : 0);
            RB_GC_GUARD(obj);
            return;
        case T_FIXNUM:
            yajl_enc_ensure(ctx, 24);
            ctx->ptr = yajl_enc_write_long(ctx->ptr, FIX2LONG(obj));
            return;
        case T_NIL:
            yajl_enc_ensure(ctx, 4);
            memcpy(ctx->ptr, "null", 4);
            ctx->ptr += 4;
            return;
        case T_TRUE:
            yajl_enc_ensure(ctx, 4);
            memcpy(ctx->ptr, "true", 4);
            ctx->ptr += 4;
            return;
        case T_FALSE:
            yajl_enc_ensure(ctx, 5);
            memcpy(ctx->ptr, "false", 5);
            ctx->ptr += 5;
            return;
        case T_FLOAT:
            yajl_enc_float(ctx, obj);
            return;
        case T_BIGNUM:
            yajl_enc_bignum(ctx, obj);
            return;
        case T_SYMBOL: {
            VALUE s = rb_sym2str(obj);
            yajl_enc_string(ctx, (const unsigned char *)RSTRING_PTR(s), (size_t)RSTRING_LEN(s), ctx->html_safe ? 1 : 0);
            RB_GC_GUARD(s);
            return;
        }
        default:
            yajl_enc_custom_object(ctx, obj, ctx->html_safe ? 1 : 0);
            return;
    }
}

static inline VALUE yajl_enc_finish_string(yajl_enc_ctx *ctx)
{
    size_t used = (size_t)(ctx->ptr - ctx->buf);
    if (ctx->out == Qnil) {
        return rb_enc_str_new(ctx->stack_buf, (long)used, utf8Encoding);
    }
    rb_str_set_len(ctx->out, (long)used);
    return ctx->out;
}

#endif /* __YAJL_FAST_ENCODE_H__ */
