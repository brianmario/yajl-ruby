/*
 * SWAR helpers: test 8 bytes at once for bytes that need a closer look. Each test says whether any
 * byte in the word matches. It can't miss one, and callers rescan a matching word byte by byte.
 */
#ifndef __YAJL_SWAR_H__
#define __YAJL_SWAR_H__

#include <stdint.h>
#include <string.h>

#define YAJL_SWAR_ONES  0x0101010101010101ULL
#define YAJL_SWAR_HIGHS 0x8080808080808080ULL

static inline uint64_t yajl_swar_load(const unsigned char * p)
{
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* High bit set in the result if any byte of v equals c. */
static inline uint64_t yajl_swar_has_byte(uint64_t v, unsigned char c)
{
    uint64_t x = v ^ (YAJL_SWAR_ONES * c);
    return (x - YAJL_SWAR_ONES) & ~x & YAJL_SWAR_HIGHS;
}

/* High bit set in the result if any byte of v is below n, for n <= 128. */
static inline uint64_t yajl_swar_has_less(uint64_t v, unsigned char n)
{
    return (v - YAJL_SWAR_ONES * n) & ~v & YAJL_SWAR_HIGHS;
}

/* Any '"', backslash, or control char. */
static inline uint64_t yajl_swar_json_special(uint64_t v)
{
    return yajl_swar_has_less(v, 0x20) | yajl_swar_has_byte(v, '"') | yajl_swar_has_byte(v, '\\');
}

#endif
