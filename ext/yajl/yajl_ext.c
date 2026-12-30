/*
 * Copyright (c) 2008-2011 Brian Lopez - http://github.com/brianmario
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
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

#include "yajl_ext.h"
#include "yajl_lex.h"
#include "yajl_parser.h"
#include "yajl_alloc.h"
#include "yajl_buf.h"
#include "yajl_encode.h"
#include "yajl_strtod.h"
#include "api/yajl_common.h"
#include "assert.h"
#include <limits.h>
#ifdef HAVE_RB_RACTOR_LOCAL_STORAGE_PTR_NEWKEY
#include <ruby/ractor.h>
#endif

/* Slots in the parser's hash key cache (a power of 2), and the longest key it holds. */
#define KEY_CACHE_SIZE 512
#define KEY_CACHE_MAX_LEN 48
#define STACK_PARSE_BYTES 4096
#define STACK_PARSE_VALUES 128
#define STACK_PARSE_DEPTH 64
#define RECENT_KEYS_SIZE 128
#define RECENT_KEYS_EVICTIONS 4

#define YAJL_RB_TO_JSON                                                      \
 VALUE rb_encoder = Qnil, json;                                              \
 if (argc > 0) {                                                             \
     rb_scan_args(argc, argv, "01", &rb_encoder);                            \
 }                                                                           \
 if (rb_encoder == Qnil || rb_obj_class(rb_encoder) != cEncoder) {           \
     if (yajl_unpatched(cEncoder)) {                                         \
         return yajl_encode_plain(self);                                     \
     }                                                                       \
     rb_encoder = rb_yajl_encoder_new(0, NULL, cEncoder);                    \
 }                                                                           \
 json = rb_yajl_encoder_encode(1, &self, rb_encoder);                        \
 RB_GC_GUARD(rb_encoder);                                                    \
 return json;

static void *rb_internal_malloc(void *ctx, unsigned int sz) {
  return xmalloc(sz);
}

static void *rb_internal_realloc(void *ctx, void *previous, unsigned int sz) {
  return xrealloc(previous, sz);
}

static void rb_internal_free(void *ctx, void *ptr) {
  xfree(ptr);
}

static yajl_alloc_funcs rb_alloc_funcs = {
  rb_internal_malloc,
  rb_internal_realloc,
  rb_internal_free,
  NULL
};

/* Parser.parse and Encoder.encode stand in for .new, #initialize and the instance method that 1.4
 * called in turn. They can only do that while a program hasn't replaced any of those. Ruby tells
 * the two hooks below about each method defined, removed or undefined, and a prepended module
 * changes the class's superclass pointer. */
static int parserPatched, encoderPatched;

static int yajl_unpatched(VALUE klass) {
    return !(klass == cParser ? parserPatched : encoderPatched) &&
        RCLASS_SUPER(klass) == rb_cObject &&
        RCLASS_SUPER(RBASIC_CLASS(klass)) == RBASIC_CLASS(rb_cObject);
}

static void yajl_mark_patched(VALUE klass) {
    if (klass == cParser) {
        parserPatched = 1;
    } else if (klass == cEncoder) {
        encoderPatched = 1;
    }
}

static VALUE rb_yajl_method_changed(VALUE klass, VALUE name) {
    if (name == ID2SYM(intern_initialize) || name == ID2SYM(klass == cParser ? intern_parse : intern_encode)) {
        yajl_mark_patched(klass);
    }
    return rb_call_super(1, &name);
}

static VALUE rb_yajl_singleton_method_changed(VALUE klass, VALUE name) {
    /* A program's own hook takes the place of the one above. */
    if (name == ID2SYM(intern_new) || name == ID2SYM(rb_intern("method_added")) ||
        name == ID2SYM(rb_intern("method_removed")) || name == ID2SYM(rb_intern("method_undefined")) ||
        name == ID2SYM(rb_intern("singleton_method_added")) || name == ID2SYM(rb_intern("singleton_method_removed")) ||
        name == ID2SYM(rb_intern("singleton_method_undefined"))) {
        yajl_mark_patched(klass);
    }
    return rb_call_super(1, &name);
}

static void yajl_watch_methods(VALUE klass) {
    VALUE singleton = rb_singleton_class(klass);
    rb_define_private_method(singleton, "method_added", rb_yajl_method_changed, 1);
    rb_define_private_method(singleton, "method_removed", rb_yajl_method_changed, 1);
    rb_define_private_method(singleton, "method_undefined", rb_yajl_method_changed, 1);
    rb_define_private_method(singleton, "singleton_method_added", rb_yajl_singleton_method_changed, 1);
    rb_define_private_method(singleton, "singleton_method_removed", rb_yajl_singleton_method_changed, 1);
    rb_define_private_method(singleton, "singleton_method_undefined", rb_yajl_singleton_method_changed, 1);
    /* Defining them calls them. */
    if (klass == cParser) {
        parserPatched = 0;
    } else {
        encoderPatched = 0;
    }
}

/* Helpers for building objects
 *
 * Values wait on the wrapper's value stack until their container closes, and each array or hash is
 * then made in one go from its slice of the stack. */

#if defined(__GNUC__) || defined(__clang__)
#  define YAJL_EXT_INLINE static inline __attribute__((always_inline))
#  define YAJL_EXT_NOINLINE static __attribute__((noinline))
#elif defined(_MSC_VER)
#  define YAJL_EXT_INLINE static __forceinline
#  define YAJL_EXT_NOINLINE static __declspec(noinline)
#else
#  define YAJL_EXT_INLINE static inline
#  define YAJL_EXT_NOINLINE static
#endif

YAJL_EXT_NOINLINE void yajl_grow_values(yajl_parser_wrapper * wrapper) {
    long capa = wrapper->valuesCapa ? wrapper->valuesCapa * 2 : 64;
    /* Can run the GC, which marks the old stack. */
    REALLOC_N(wrapper->values, VALUE, capa);
    wrapper->valuesCapa = capa;
}

YAJL_EXT_INLINE void yajl_push_raw(yajl_parser_wrapper * wrapper, VALUE val) {
    if (RB_UNLIKELY(wrapper->valuesLen == wrapper->valuesCapa)) {
        yajl_grow_values(wrapper);
    }
    wrapper->values[wrapper->valuesLen++] = val;
}

static void yajl_use_compat_builder(yajl_parser_wrapper * wrapper);
static void yajl_compat_value(yajl_parser_wrapper * wrapper, VALUE val);
static void yajl_compat_check(yajl_parser_wrapper * wrapper);
static void yajl_use_builder(yajl_parser_wrapper * wrapper);

static void yajl_fire_callback(yajl_parser_wrapper * wrapper, VALUE val) {
    /* The callback can give this parser more input, which moves the handle's read position. */
    unsigned int consumed = wrapper->parser->bytesConsumed;

    /* If it raises, the handle is left partway through the value's last token. Where anything after
     * that ends up depends on 1.4's builder, so the parser keeps using it from then on. */
    wrapper->interrupted++;
    yajl_use_compat_builder(wrapper);
    rb_funcall(wrapper->parse_complete_callback, intern_call, 1, val);
    wrapper->interrupted--;
    yajl_use_builder(wrapper);
    wrapper->parser->bytesConsumed = consumed;
    wrapper->internalEncoding = rb_default_internal_encoding();
}

/* Counts a value completed with no callback to take it. A parser may only find one, except that
 * numbers have never been counted. */
static void yajl_count_object(yajl_parser_wrapper * wrapper) {
    if (++wrapper->objectsFound > 1) {
        /* As when a callback raises. */
        wrapper->interrupted++;
        yajl_use_compat_builder(wrapper);
        rb_raise(cParseError, "%s", "Found multiple JSON objects in the stream but no block or the on_parse_complete callback was assigned to handle them.");
    }
}

static int yajl_is_number(VALUE val) {
    return RB_INTEGER_TYPE_P(val) || RB_FLOAT_TYPE_P(val);
}

/* Hands a completed top-level value to the callback, or keeps it for #parse to return. */
YAJL_EXT_NOINLINE void yajl_complete_value(yajl_parser_wrapper * wrapper, VALUE val) {
    if (RB_UNLIKELY(wrapper->valuesLen > 0)) {
        /* The first value is still waiting to be returned. */
        yajl_use_compat_builder(wrapper);
        yajl_compat_value(wrapper, val);
        if (!yajl_is_number(val)) {
            yajl_compat_check(wrapper);
        }
    } else if (wrapper->parse_complete_callback != Qnil) {
        yajl_fire_callback(wrapper, val);
    } else {
        yajl_push_raw(wrapper, val);
        if (!yajl_is_number(val)) {
            yajl_count_object(wrapper);
        }
    }
}

YAJL_EXT_INLINE void yajl_push_value(void * ctx, VALUE val) {
    yajl_parser_wrapper * wrapper = ((yajl_parser_wrapper *)ctx);
    if (RB_UNLIKELY(wrapper->depth == 0)) {
        yajl_complete_value(wrapper, val);
    } else {
        yajl_push_raw(wrapper, val);
    }
}

YAJL_EXT_NOINLINE void yajl_grow_frames(yajl_parser_wrapper * wrapper) {
    long capa = wrapper->framesCapa ? wrapper->framesCapa * 2 : 32;
    REALLOC_N(wrapper->frames, yajl_builder_frame, capa);
    wrapper->framesCapa = capa;
}

YAJL_EXT_INLINE void yajl_open_container(void * ctx, int isHash) {
    yajl_parser_wrapper * wrapper = ((yajl_parser_wrapper *)ctx);
    if (RB_UNLIKELY(wrapper->depth == wrapper->framesCapa)) {
        yajl_grow_frames(wrapper);
    }
    wrapper->frames[wrapper->depth].start = wrapper->valuesLen;
    wrapper->frames[wrapper->depth].isHash = isHash;
    wrapper->depth++;
}

/* Makes the array or hash from the frame's first count values. They stay on the stack, and so
 * stay marked, until it's made. */
static VALUE yajl_build_container(yajl_parser_wrapper * wrapper, const yajl_builder_frame * frame, long count) {
    if (frame->isHash) {
        VALUE hash;
#ifdef HAVE_RB_HASH_NEW_CAPA
        hash = rb_hash_new_capa(count / 2);
#else
        hash = rb_hash_new();
#endif
#ifdef HAVE_RB_HASH_BULK_INSERT
        rb_hash_bulk_insert(count, wrapper->values + frame->start, hash);
#else
        {
            long i;
            for (i = 0; i < count; i += 2) {
                rb_hash_aset(hash, wrapper->values[frame->start + i], wrapper->values[frame->start + i + 1]);
            }
        }
#endif
        return hash;
    }
    return rb_ary_new_from_values(count, wrapper->values + frame->start);
}

static void yajl_close_container(void * ctx) {
    yajl_parser_wrapper * wrapper = ((yajl_parser_wrapper *)ctx);
    const yajl_builder_frame * frame;
    VALUE container;

    if (RB_UNLIKELY(wrapper->depth == 0)) {
        return;
    }
    frame = &wrapper->frames[wrapper->depth - 1];
    container = yajl_build_container(wrapper, frame, wrapper->valuesLen - frame->start);
    wrapper->valuesLen = frame->start;
    wrapper->depth--;
    yajl_push_value(ctx, container);
}

/* 1.4's builder
 *
 * 1.4 kept the containers it was filling on a stack, and placed each value by looking at the last
 * entry. That goes wrong when a parser with no callback is given anything after its first value, or
 * after input that stopped partway through one: the value might be merged, dropped or returned
 * instead of raising. Programs can depend on which, so these cases still use it. The value stack
 * holds what 1.4's builderStack did. */

static void yajl_compat_value(yajl_parser_wrapper * wrapper, VALUE val) {
    long len = wrapper->valuesLen;
    int push = RB_TYPE_P(val, T_HASH) || RB_TYPE_P(val, T_ARRAY);
    VALUE last;

    if (len == 0) {
        yajl_push_raw(wrapper, val);
        return;
    }
    last = wrapper->values[len - 1];
    switch (TYPE(last)) {
        case T_ARRAY:
            rb_ary_push(last, val);
            break;
        case T_HASH:
            /* A key, waiting for its value. */
            rb_hash_aset(last, val, Qnil);
            push = 1;
            break;
        case T_STRING:
        case T_SYMBOL:
            if (len == 1 || !RB_TYPE_P(wrapper->values[len - 2], T_HASH)) {
                return;
            }
            rb_hash_aset(wrapper->values[len - 2], last, val);
            wrapper->valuesLen--;
            break;
        default:
            return;
    }
    if (push) {
        yajl_push_raw(wrapper, val);
    }
}

static int yajl_compat_done(const yajl_parser_wrapper * wrapper) {
    return wrapper->valuesLen == 0 && wrapper->nestedArrayLevel == 0 && wrapper->nestedHashLevel == 0;
}

/* Runs after every event but the start of a container, or a number when there's no callback. */
static void yajl_compat_check(yajl_parser_wrapper * wrapper) {
    if (wrapper->valuesLen == 1 && wrapper->nestedArrayLevel == 0 && wrapper->nestedHashLevel == 0) {
        if (wrapper->parse_complete_callback != Qnil) {
            yajl_fire_callback(wrapper, wrapper->values[--wrapper->valuesLen]);
        } else {
            yajl_count_object(wrapper);
        }
    }
}

/* Makes the open containers as 1.4 kept them: each one already inside the one before it, and then
 * the key the innermost hash is waiting to fill. */
static void yajl_unwind_containers(yajl_parser_wrapper * wrapper) {
    VALUE stack = rb_ary_new(), child = Qundef;
    long i;

    for (i = wrapper->depth - 1; i >= 0; i--) {
        const yajl_builder_frame * frame = &wrapper->frames[i];
        long count = wrapper->valuesLen - frame->start;
        VALUE container, key = Qundef;

        if (frame->isHash) {
            wrapper->nestedHashLevel++;
            if (count & 1) {
                key = wrapper->values[wrapper->valuesLen - 1];
                count--;
            }
        } else {
            wrapper->nestedArrayLevel++;
        }
        container = yajl_build_container(wrapper, frame, count);
        if (key != Qundef) {
            rb_hash_aset(container, key, child == Qundef ? Qnil : child);
            if (child == Qundef) {
                rb_ary_push(stack, key);
            }
        } else if (child != Qundef) {
            rb_ary_push(container, child);
        }
        rb_ary_push(stack, container);
        wrapper->valuesLen = frame->start;
        child = container;
    }
    wrapper->depth = 0;
    while (RARRAY_LEN(stack) > 0) {
        yajl_push_raw(wrapper, rb_ary_entry(stack, -1));
        rb_ary_pop(stack);
    }
    RB_GC_GUARD(stack);
}

/* What #parse returns without a callback. Input that stops inside a container gives what earlier
 * versions gave: the innermost open container as parsed so far, or its pending hash key. */
static VALUE yajl_take_result(yajl_parser_wrapper * wrapper) {
    VALUE val = Qnil;

    if (wrapper->depth > 0) {
        yajl_unwind_containers(wrapper);
        yajl_use_compat_builder(wrapper);
    }
    if (wrapper->valuesLen > 0) {
        val = wrapper->values[--wrapper->valuesLen];
        /* A pending key can be shared with other documents. */
        if (RB_TYPE_P(val, T_STRING) && OBJ_FROZEN(val)) {
            val = rb_str_dup(val);
        }
    }
    yajl_use_builder(wrapper);
    return val;
}

#include "yajl_fast_encode.h"

static void yajl_encoder_wrapper_free(void * wrapper) {
    yajl_encoder_wrapper * w = wrapper;
    if (w) {
        if (w->indentString) {
          xfree(w->indentString);
        }
        xfree(w);
    }
}

static void yajl_encoder_wrapper_mark(void * wrapper) {
    yajl_encoder_wrapper * w = wrapper;
    if (w) {
        rb_gc_mark(w->on_progress_callback);
        rb_gc_mark(w->terminator);
    }
}

static const rb_data_type_t yajl_encoder_wrapper_type = {
    "YAJL::Encoder",
    {
        yajl_encoder_wrapper_mark,
        yajl_encoder_wrapper_free,
    }
};

/* Matches yajl_gen_alloc2's whitespace-only indent check. Returns the indent's length, up to its
 * first NUL, or -1 if it has anything else in it. */
static long yajl_indent_length(VALUE indent) {
    const char *p = RSTRING_PTR(indent);
    long i, len = RSTRING_LEN(indent);
    for (i = 0; i < len && p[i]; i++) {
        if (p[i] != '\n' && p[i] != '\v' && p[i] != '\f' &&
            p[i] != '\t' && p[i] != '\r' && p[i] != ' ') {
            return -1;
        }
    }
    return i;
}

/* Reads the :terminator option, or 0 if there isn't one. A Hash subclass that also finds keys
 * given as Strings does it by overriding #has_key?, so ask that rather than the hash itself. */
static VALUE yajl_terminator_option(VALUE opts) {
    VALUE terminator;
    if (rb_funcall(opts, intern_has_key, 1, sym_terminator) != Qtrue) {
        return 0;
    }
    terminator = rb_hash_aref(opts, sym_terminator);
    if (TYPE(terminator) == T_STRING) {
        terminator = rb_str_export_to_enc(terminator, utf8Encoding);
    }
    return terminator;
}

static VALUE yajl_encode_direct(VALUE obj, int pretty, const char *indent, size_t indent_len,
                                int html_safe, VALUE terminator, VALUE io, const VALUE *on_progress, VALUE blk) {
    yajl_enc_ctx ctx;
    VALUE outBuff;

    yajl_enc_init(&ctx, pretty, indent, indent_len, html_safe, io, on_progress);

    if (RB_LIKELY(!pretty && html_safe == 0 && io == Qnil && *on_progress == Qnil)) {
        yajl_enc_value_fast(&ctx, obj);
    } else {
        yajl_enc_value_full(&ctx, obj);
    }

    outBuff = yajl_enc_finish_string(&ctx);
    RB_GC_GUARD(ctx.out);

    if (io != Qnil) {
        rb_io_write(io, outBuff);
        if (terminator != 0 && terminator != Qnil) {
            rb_io_write(io, terminator);
        }
        return Qnil;
    } else if (blk != Qnil) {
        rb_funcall(blk, intern_call, 1, outBuff);
        if (terminator != 0) {
            rb_funcall(blk, intern_call, 1, terminator);
        }
        return Qnil;
    } else {
        if (terminator != 0 && terminator != Qnil) {
            rb_str_concat(outBuff, terminator);
        }
        return outBuff;
    }
}

/* With no options, IO or callback. Kept apart from yajl_encode_direct for its smaller stack frame:
 * #to_json methods that call the encoder can recurse through here hundreds of levels deep. */
YAJL_EXT_NOINLINE VALUE yajl_encode_plain(VALUE obj) {
    static const VALUE no_callback = Qnil;
    yajl_enc_ctx ctx;
    yajl_enc_init(&ctx, 0, "  ", 2, 0, Qnil, &no_callback);
    yajl_enc_value_fast(&ctx, obj);
    return yajl_enc_finish_string(&ctx);
}

void yajl_parser_wrapper_free(void * wrapper) {
    yajl_parser_wrapper * w = wrapper;
    if (w) {
        if (w->parser) {
            yajl_free(w->parser);
        }
        xfree(w->values);
        xfree(w->frames);
        xfree(w->keyCache);
        if (w->decodeBuf) {
            yajl_buf_free(w->decodeBuf);
        }
        xfree(w);
    }
}

void yajl_parser_wrapper_mark(void * wrapper) {
    yajl_parser_wrapper * w = wrapper;
    if (w) {
        long i;
        for (i = 0; i < w->valuesLen; i++) {
            rb_gc_mark(w->values[i]);
        }
        if (w->keyCache) {
            for (i = 0; i < KEY_CACHE_SIZE; i++) {
                if (w->keyCache[i]) {
                    rb_gc_mark(w->keyCache[i]);
                }
            }
        }
        rb_gc_mark(w->parse_complete_callback);
    }
}

/* Frees the buffers of a parser that has returned its result and won't be used again. Left to the
 * GC they'd pile up until the next sweep, and every call would take fresh memory from malloc. */
static void yajl_release_buffers(yajl_parser_wrapper * wrapper) {
    xfree(wrapper->values);
    wrapper->values = NULL;
    wrapper->valuesLen = wrapper->valuesCapa = 0;
    xfree(wrapper->frames);
    wrapper->frames = NULL;
    wrapper->depth = wrapper->framesCapa = 0;
    xfree(wrapper->keyCache);
    wrapper->keyCache = NULL;
}

static const rb_data_type_t yajl_parser_wrapper_type = {
    "YAJL::Parser",
    {
        yajl_parser_wrapper_mark,
        yajl_parser_wrapper_free,
    },
    NULL, NULL,
    RUBY_TYPED_FREE_IMMEDIATELY /* yajl_parser_wrapper_free only frees memory */
};

void yajl_parse_chunk(const unsigned char * chunk, unsigned int len, yajl_handle parser) {
    yajl_status stat;

    stat = yajl_parse(parser, chunk, len);

    if (stat == yajl_status_ok || stat == yajl_status_insufficient_data) {
        // success
    } else if (stat == yajl_status_error) {
        unsigned char * str = yajl_get_error(parser, 1, chunk, len);
        VALUE errobj = rb_exc_new2(cParseError, (const char*) str);
        yajl_free_error(parser, str);
        rb_exc_raise(errobj);
    } else {
        const char * str = yajl_status_to_string(stat);
        VALUE errobj = rb_exc_new2(cParseError, (const char*) str);
        rb_exc_raise(errobj);
    }
}

/* YAJL Callbacks */
static int yajl_found_null(void * ctx) {
    yajl_push_value(ctx, Qnil);
    return 1;
}

static int yajl_found_boolean(void * ctx, int boolean) {
    yajl_push_value(ctx, boolean ? Qtrue : Qfalse);
    return 1;
}

static VALUE yajl_make_number(const char * numberVal, unsigned int numberLen) {
    const char * p = numberVal, * end = numberVal + numberLen;
    char stackBuf[64], * buf;
    int negative = 0, isFloat = 0;
    VALUE num;

    if (p < end && *p == '-') {
        negative = 1;
        p++;
    }
    /* Up to 18 digits always fit in a long long. */
    if (end - p <= 18) {
        long long n = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            n = n * 10 + (*p - '0');
            p++;
        }
        if (p == end) {
            return LL2NUM(negative ? -n : n);
        }
    }

    for (p = numberVal; p < end; p++) {
        if (*p == '.' || *p == 'e' || *p == 'E') {
            isFloat = 1;
            break;
        }
    }
    if (isFloat) {
        double d;
        if (yajl_fast_strtod(numberVal, end, &d)) {
            return rb_float_new(d);
        }
    }
    if (RB_UNLIKELY(numberLen >= INT_MAX)) {
        /* 1.4 couldn't buffer a number this long either, and strtod can get it wrong. */
        rb_raise(cParseError, "lexical error: allocation failed");
    }
    buf = numberLen < sizeof(stackBuf) ? stackBuf : xmalloc((size_t)numberLen + 1);
    memcpy(buf, numberVal, numberLen);
    buf[numberLen] = 0;
    num = isFloat ? rb_float_new(strtod(buf, NULL)) : rb_cstr2inum(buf, 10);
    if (buf != stackBuf) {
        xfree(buf);
    }
    return num;
}

static int yajl_found_number(void * ctx, const char * numberVal, unsigned int numberLen) {
    yajl_push_value(ctx, yajl_make_number(numberVal, numberLen));
    return 1;
}

YAJL_EXT_INLINE int yajl_found_int(void * ctx, long long val) {
    yajl_push_value(ctx, LL2NUM(val));
    return 1;
}

YAJL_EXT_INLINE int yajl_found_double(void * ctx, double val) {
    yajl_push_value(ctx, rb_float_new(val));
    return 1;
}

YAJL_EXT_INLINE VALUE yajl_make_string(yajl_parser_wrapper * wrapper, const unsigned char * stringVal, unsigned int stringLen) {
    VALUE str = rb_utf8_str_new((const char *)stringVal, stringLen);
    if (RB_UNLIKELY(wrapper->internalEncoding != NULL)) {
      str = rb_str_export_to_enc(str, wrapper->internalEncoding);
    }
    return str;
}

static int yajl_found_string(void * ctx, const unsigned char * stringVal, unsigned int stringLen) {
    yajl_push_value(ctx, yajl_make_string(ctx, stringVal, stringLen));
    return 1;
}

YAJL_EXT_INLINE int yajl_found_string_ascii(void * ctx, const unsigned char * stringVal, unsigned int stringLen) {
    yajl_parser_wrapper * wrapper = ((yajl_parser_wrapper *)ctx);
    VALUE str = rb_utf8_str_new((const char *)stringVal, stringLen);
    ENC_CODERANGE_SET(str, ENC_CODERANGE_7BIT);
    if (RB_UNLIKELY(wrapper->internalEncoding != NULL)) {
      str = rb_str_export_to_enc(str, wrapper->internalEncoding);
    }
    yajl_push_value(ctx, str);
    return 1;
}

YAJL_EXT_INLINE int yajl_found_empty_hash(void * ctx) {
    yajl_push_value(ctx, rb_hash_new());
    return 1;
}

YAJL_EXT_INLINE int yajl_found_empty_array(void * ctx) {
    yajl_push_value(ctx, rb_ary_new());
    return 1;
}

YAJL_EXT_INLINE uint32_t yajl_key_hash(const char * p, unsigned int len) {
    uint64_t h = len;
    if (len >= 8) {
        uint64_t a, b;
        memcpy(&a, p, 8);
        memcpy(&b, p + len - 8, 8);
        h = (a ^ (b * UINT64_C(0x9E3779B97F4A7C15))) ^ (h * UINT64_C(0xBF58476D1CE4E5B9));
    } else if (len >= 4) {
        uint32_t a, b;
        memcpy(&a, p, 4);
        memcpy(&b, p + len - 4, 4);
        h = (((uint64_t)a << 32) | b) ^ (h * UINT64_C(0x9E3779B97F4A7C15));
    } else if (len > 0) {
        h = ((uint64_t)(unsigned char)p[0] << 16) |
            ((uint64_t)(unsigned char)p[len >> 1] << 8) |
            (unsigned char)p[len - 1];
        h ^= (uint64_t)len << 24;
    }
    h ^= h >> 33;
    h *= UINT64_C(0xFF51AFD7ED558CCD);
    h ^= h >> 33;
    return (uint32_t)h;
}

YAJL_EXT_INLINE int yajl_key_eq(const char * a, const char * b, unsigned int len) {
    if (len >= 8) {
        unsigned int i = 0;
        for (; i + 8 <= len; i += 8) {
            uint64_t wa, wb;
            memcpy(&wa, a + i, 8);
            memcpy(&wb, b + i, 8);
            if (wa != wb) return 0;
        }
        if (i < len) {
            uint64_t wa, wb;
            memcpy(&wa, a + len - 8, 8);
            memcpy(&wb, b + len - 8, 8);
            return wa == wb;
        }
        return 1;
    }
    if (len >= 4) {
        uint32_t wa1, wb1, wa2, wb2;
        memcpy(&wa1, a, 4); memcpy(&wb1, b, 4);
        memcpy(&wa2, a + len - 4, 4); memcpy(&wb2, b + len - 4, 4);
        return (wa1 == wb1) & (wa2 == wb2);
    }
    if (len >= 2) {
        uint16_t wa1, wb1;
        memcpy(&wa1, a, 2); memcpy(&wb1, b, 2);
        return (wa1 == wb1) & (a[len - 1] == b[len - 1]);
    }
    return len == 0 || a[0] == b[0];
}

YAJL_EXT_NOINLINE void yajl_alloc_key_cache(yajl_parser_wrapper * wrapper) {
    wrapper->keyCache = ZALLOC_N(VALUE, KEY_CACHE_SIZE);
}

#ifdef HAVE_RB_ENC_INTERNED_STR
#ifdef HAVE_RB_RACTOR_LOCAL_STORAGE_PTR_NEWKEY
/* Short records often have the same fields but arrive in separate calls.
 * Reuse only frozen UTF-8 keys, never parsed values, symbols or transcoded
 * strings. The Ractor owns the slots and its GVL serializes access. */
static rb_ractor_local_key_t recent_keys;

static void yajl_mark_recent_keys(void *ptr) {
    VALUE *keys = ptr;
    rb_gc_mark_locations(keys, keys + RECENT_KEYS_SIZE);
}

static const struct rb_ractor_local_storage_type recent_keys_type = {
    yajl_mark_recent_keys, ruby_xfree
};

static VALUE *yajl_recent_keys(void) {
    VALUE *keys = rb_ractor_local_storage_ptr(recent_keys);
    if (!keys) {
        keys = ZALLOC_N(VALUE, RECENT_KEYS_SIZE);
        rb_ractor_local_storage_ptr_set(recent_keys, keys);
    }
    return keys;
}
#endif

YAJL_EXT_NOINLINE VALUE yajl_cached_key_miss(yajl_parser_wrapper * wrapper, VALUE * slot,
                                             const char * ptr, unsigned int len) {
    VALUE key = rb_enc_interned_str(ptr, len, utf8Encoding);
    if (slot) {
        /* Fill empty slots freely. If keys keep displacing one another,
         * skip further probes until the next call. */
        if (wrapper->stackOnly && slot[1] && ++wrapper->evictions >= RECENT_KEYS_EVICTIONS) {
            wrapper->keyCache = NULL;
        }
        slot[1] = slot[0];
        slot[0] = key;
    }
    return key;
}

/* Hash keys repeat, and interning one means hashing it and probing the VM's string table. A small
 * 2-way set-associative cache of the keys this parser has interned eliminates conflict misses on
 * real-world documents. A miss just interns the key as before. */
YAJL_EXT_INLINE VALUE yajl_cached_key(yajl_parser_wrapper * wrapper, const char * ptr, unsigned int len) {
    VALUE * slot, k0, k1;

    unsigned int sets = (wrapper->stackOnly ? RECENT_KEYS_SIZE : KEY_CACHE_SIZE) / 2;
    if (RB_UNLIKELY(len > KEY_CACHE_MAX_LEN)) {
        return yajl_cached_key_miss(wrapper, NULL, ptr, len);
    }
    if (RB_UNLIKELY(!wrapper->keyCache)) {
        if (wrapper->stackOnly) {
#ifdef HAVE_RB_RACTOR_LOCAL_STORAGE_PTR_NEWKEY
            if (wrapper->evictions >= RECENT_KEYS_EVICTIONS) {
                return yajl_cached_key_miss(wrapper, NULL, ptr, len);
            }
            wrapper->keyCache = yajl_recent_keys();
#else
            return yajl_cached_key_miss(wrapper, NULL, ptr, len);
#endif
        } else {
            yajl_alloc_key_cache(wrapper);
        }
    }
    slot = &wrapper->keyCache[(yajl_key_hash(ptr, len) & (sets - 1)) * 2];
    k0 = slot[0];
    if (RB_LIKELY(k0 && (unsigned long)RSTRING_LEN(k0) == len && yajl_key_eq(RSTRING_PTR(k0), ptr, len))) {
        return k0;
    }
    k1 = slot[1];
    if (k1 && (unsigned long)RSTRING_LEN(k1) == len && yajl_key_eq(RSTRING_PTR(k1), ptr, len)) {
        slot[0] = k1;
        slot[1] = k0;
        return k1;
    }
    return yajl_cached_key_miss(wrapper, slot, ptr, len);
}
#endif

/* Like String#to_sym, but only makes a String if the Symbol doesn't exist yet. Unlike the Symbols
 * rb_intern3 makes, the GC can free these. */
YAJL_EXT_INLINE VALUE yajl_make_symbol(const char * ptr, unsigned int len) {
    VALUE sym = rb_check_symbol_cstr(ptr, len, utf8Encoding);
    return RB_LIKELY(sym != Qnil) ? sym : rb_str_intern(rb_utf8_str_new(ptr, len));
}

YAJL_EXT_NOINLINE VALUE yajl_hash_key_slow(yajl_parser_wrapper * wrapper, const char * ptr, unsigned int len) {
    if (wrapper->symbolizeKeys) {
        if (RB_LIKELY(len <= KEY_CACHE_MAX_LEN && !wrapper->stackOnly)) {
            VALUE * slot, k0, k1, sym;
            if (RB_UNLIKELY(!wrapper->keyCache)) {
                yajl_alloc_key_cache(wrapper);
            }
            slot = &wrapper->keyCache[(yajl_key_hash(ptr, len) & ((KEY_CACHE_SIZE / 2) - 1)) * 2];
            k0 = slot[0];
            if (k0) {
                VALUE s = rb_sym2str(k0);
                if ((unsigned long)RSTRING_LEN(s) == len && yajl_key_eq(RSTRING_PTR(s), ptr, len)) {
                    return k0;
                }
            }
            k1 = slot[1];
            if (k1) {
                VALUE s = rb_sym2str(k1);
                if ((unsigned long)RSTRING_LEN(s) == len && yajl_key_eq(RSTRING_PTR(s), ptr, len)) {
                    slot[0] = k1;
                    slot[1] = k0;
                    return k1;
                }
            }
            sym = yajl_make_symbol(ptr, len);
            slot[1] = k0;
            slot[0] = sym;
            return sym;
        }
        return yajl_make_symbol(ptr, len);
    }
    {
        VALUE keyStr = rb_utf8_str_new(ptr, len);
        return rb_str_export_to_enc(keyStr, wrapper->internalEncoding);
    }
}

YAJL_EXT_INLINE VALUE yajl_make_hash_key(yajl_parser_wrapper * wrapper, const unsigned char * stringVal, unsigned int stringLen) {
    if (RB_LIKELY(!wrapper->symbolizeKeys && !wrapper->internalEncoding)) {
#ifdef HAVE_RB_ENC_INTERNED_STR
        return yajl_cached_key(wrapper, (const char *)stringVal, stringLen);
#else
        return rb_utf8_str_new((const char *)stringVal, stringLen);
#endif
    }
    return yajl_hash_key_slow(wrapper, (const char *)stringVal, stringLen);
}

YAJL_EXT_INLINE int yajl_fp_found_hash_key(void * ctx, const unsigned char * stringVal, unsigned int stringLen) {
    yajl_push_raw(ctx, yajl_make_hash_key(ctx, stringVal, stringLen));
    return 1;
}

static int yajl_found_hash_key(void * ctx, const unsigned char * stringVal, unsigned int stringLen) {
    return yajl_fp_found_hash_key(ctx, stringVal, stringLen);
}

YAJL_EXT_NOINLINE yajl_buf yajl_get_decode_buf(void * ctx) {
    yajl_parser_wrapper * wrapper = ((yajl_parser_wrapper *)ctx);
    if (wrapper->stackOnly) {
        return NULL;
    }
    if (!wrapper->decodeBuf) {
        wrapper->decodeBuf = yajl_buf_alloc(&rb_alloc_funcs);
    }
    return wrapper->decodeBuf;
}

static int yajl_compat_null(void * ctx) {
    yajl_compat_value(ctx, Qnil);
    yajl_compat_check(ctx);
    return 1;
}

static int yajl_compat_boolean(void * ctx, int boolean) {
    yajl_compat_value(ctx, boolean ? Qtrue : Qfalse);
    yajl_compat_check(ctx);
    return 1;
}

static int yajl_compat_number(void * ctx, const char * numberVal, unsigned int numberLen) {
    yajl_parser_wrapper * wrapper = ctx;
    /* 1.4 never gave a number to the callback, and so lost them from streams. Only do it for one
     * that is a whole document, not whenever 1.4's check would pass. */
    int document = wrapper->valuesLen == 0 && wrapper->parser->stateStack.used == 1;

    yajl_compat_value(wrapper, yajl_make_number(numberVal, numberLen));
    if (document && wrapper->parse_complete_callback != Qnil) {
        yajl_compat_check(wrapper);
    }
    return 1;
}

static int yajl_compat_string(void * ctx, const unsigned char * stringVal, unsigned int stringLen) {
    yajl_compat_value(ctx, yajl_make_string(ctx, stringVal, stringLen));
    yajl_compat_check(ctx);
    return 1;
}

static int yajl_compat_hash_key(void * ctx, const unsigned char * stringVal, unsigned int stringLen) {
    /* Not a String from the key cache. Those are frozen, and this one can end up outside a hash. */
    yajl_compat_value(ctx, ((yajl_parser_wrapper *)ctx)->symbolizeKeys ?
        yajl_make_hash_key(ctx, stringVal, stringLen) : yajl_make_string(ctx, stringVal, stringLen));
    yajl_compat_check(ctx);
    return 1;
}

static int yajl_compat_start_hash(void * ctx) {
    ((yajl_parser_wrapper *)ctx)->nestedHashLevel++;
    yajl_compat_value(ctx, rb_hash_new());
    return 1;
}

static int yajl_compat_start_array(void * ctx) {
    ((yajl_parser_wrapper *)ctx)->nestedArrayLevel++;
    yajl_compat_value(ctx, rb_ary_new());
    return 1;
}

static void yajl_compat_close(yajl_parser_wrapper * wrapper) {
    if (wrapper->valuesLen > 1) {
        wrapper->valuesLen--;
    }
    yajl_compat_check(wrapper);
}

static int yajl_compat_end_hash(void * ctx) {
    ((yajl_parser_wrapper *)ctx)->nestedHashLevel--;
    yajl_compat_close(ctx);
    return 1;
}

static int yajl_compat_end_array(void * ctx) {
    ((yajl_parser_wrapper *)ctx)->nestedArrayLevel--;
    yajl_compat_close(ctx);
    return 1;
}

static const yajl_callbacks compatCallbacks = {
    yajl_compat_null,
    yajl_compat_boolean,
    NULL,
    NULL,
    yajl_compat_number,
    yajl_compat_string,
    yajl_compat_start_hash,
    yajl_compat_hash_key,
    yajl_compat_end_hash,
    yajl_compat_start_array,
    yajl_compat_end_array
};

static unsigned int yajl_try_container(void *ctx, const unsigned char *start, unsigned int len);

static void yajl_use_compat_builder(yajl_parser_wrapper * wrapper) {
    if (wrapper->parser) {
        wrapper->parser->callbacks = &compatCallbacks;
        wrapper->parser->tryContainer = NULL;
    }
}

/* Goes back to the usual builder, once 1.4's has nothing left on its stack. */
static void yajl_use_builder(yajl_parser_wrapper * wrapper) {
    if (wrapper->parser && wrapper->interrupted == 0 && yajl_compat_done(wrapper)) {
        wrapper->parser->callbacks = &callbacks;
        wrapper->parser->tryContainer = yajl_try_container;
    }
}

static int yajl_value_waiting(const yajl_parser_wrapper * wrapper) {
    return wrapper->valuesLen > 0 && wrapper->depth == 0;
}

static int yajl_found_start_hash(void * ctx) {
    if (RB_UNLIKELY(yajl_value_waiting(ctx))) {
        yajl_use_compat_builder(ctx);
        return yajl_compat_start_hash(ctx);
    }
    yajl_open_container(ctx, 1);
    return 1;
}

static int yajl_found_end_hash(void * ctx) {
    yajl_close_container(ctx);
    return 1;
}

static int yajl_found_start_array(void * ctx) {
    if (RB_UNLIKELY(yajl_value_waiting(ctx))) {
        yajl_use_compat_builder(ctx);
        return yajl_compat_start_array(ctx);
    }
    yajl_open_container(ctx, 0);
    return 1;
}

static int yajl_found_end_array(void * ctx) {
    yajl_close_container(ctx);
    return 1;
}

/* The parser's yajl handle, made on first use. Its callbacks get the wrapper as ctx, not the parser
 * object: the handle keeps ctx between parse_chunk calls, and GC compaction can move the object. */
static yajl_handle yajl_parser_handle(yajl_parser_wrapper * wrapper) {
    if (!wrapper->parser) {
        yajl_parser_config cfg = {wrapper->allowComments, wrapper->checkUTF8};
        wrapper->parser = yajl_alloc(&callbacks, &cfg, &rb_alloc_funcs, (void *)wrapper);
        wrapper->parser->tryContainer = yajl_try_container;
    }
    if (RB_UNLIKELY(wrapper->interrupted == 1)) {
        /* A callback is giving its own parser more input. The handle is partway through a token here
         * too, so keep to 1.4's builder after the callback returns, as when one raises. */
        wrapper->interrupted++;
    }
    return wrapper->parser;
}

/* The one-shot parser reports to the same callbacks as yajl does. */
#define FP_NULL(ctx) yajl_found_null(ctx)
#define FP_BOOL(ctx, b) yajl_found_boolean(ctx, b)
#define FP_NUMBER(ctx, s, n) yajl_found_number(ctx, s, n)
#define FP_INT(ctx, v) yajl_found_int(ctx, v)
#define FP_DOUBLE(ctx, d) yajl_found_double(ctx, d)
#define FP_STRING(ctx, s, n) yajl_found_string(ctx, s, n)
#define FP_STRING_ASCII(ctx, s, n) yajl_found_string_ascii(ctx, s, n)
#define FP_KEY(ctx, s, n) yajl_fp_found_hash_key(ctx, s, n)
#define FP_START_MAP(ctx) yajl_open_container(ctx, 1)
#define FP_END_MAP(ctx) yajl_found_end_hash(ctx)
#define FP_START_ARRAY(ctx) yajl_open_container(ctx, 0)
#define FP_END_ARRAY(ctx) yajl_found_end_array(ctx)
#define FP_EMPTY_MAP(ctx) yajl_found_empty_hash(ctx)
#define FP_EMPTY_ARRAY(ctx) yajl_found_empty_array(ctx)
#define FP_IS_MAP(ctx, d) (((yajl_parser_wrapper *)(ctx))->frames[(d) - 1].isHash)
#define FP_VALUE_COUNT(ctx) (((yajl_parser_wrapper *)(ctx))->valuesLen)
#define FP_DEPTH_LIMIT(ctx) (((yajl_parser_wrapper *)(ctx))->stackOnly ? ((yajl_parser_wrapper *)(ctx))->framesCapa : 4096)
#define FP_VALUE_LIMIT(ctx) (((yajl_parser_wrapper *)(ctx))->stackOnly ? ((yajl_parser_wrapper *)(ctx))->valuesCapa : LONG_MAX)
#define FP_GET_DECODE_BUF(ctx, fallback) yajl_get_decode_buf(ctx)
#include "yajl_fast_parse.h"

/* Build a contiguous record in place. Leave transcoding and symbol creation
 * to the incremental parser, so an incomplete record has no such side effects.
 * Only the normal end-map/array callback may publish the completed value. */
static unsigned int yajl_try_container(void *ctx, const unsigned char *start, unsigned int len) {
    yajl_parser_wrapper *w = ctx;
    const unsigned char *close;
    if (w->parse_complete_callback == Qnil || w->depth || w->valuesLen ||
        w->symbolizeKeys || w->internalEncoding || !w->checkUTF8 ||
        len < 3 || (*start != '{' && *start != '[') ||
        !memchr(start + 1, *start == '{' ? '}' : ']', len - 1)) {
        return 0;
    }
    if (yajl_fast_parse_impl(ctx, start, start + len, w->allowComments, 1, w->decodeBuf, &close) &&
        w->valuesLen > 0) {
        return (unsigned int)(close - start);
    }
    /* The lexer is still just past the opener. Discard the speculative
     * builder state and let it handle split tokens, deep nesting and errors.
     * Also empty records, which don't end in the parser state the caller sets. */
    w->depth = w->valuesLen = 0;
    return 0;
}

/* Parses a whole String in one go, for #parse with no block or callback on a parser that hasn't
 * been given input before. Returns Qundef if it couldn't, with the parser as it was, for the caller
 * to parse the String with yajl, which reports any error as it always has.
 *
 * It returns the result rather than setting it through a pointer: the caller's variable would need a
 * place on the C stack, where the GC would find the last call's result and keep it alive. */
static VALUE yajl_try_fast_parse(yajl_parser_wrapper * wrapper, VALUE input) {
    const unsigned char * ptr = (const unsigned char *)RSTRING_PTR(input);
    long len = RSTRING_LEN(input);
    int ok;

    if ((unsigned long)len > UINT_MAX) {
        return Qundef;
    }
    ok = yajl_fast_parse((void *)wrapper, ptr, ptr + len, wrapper->allowComments, wrapper->checkUTF8,
                         wrapper->decodeBuf);
    RB_GC_GUARD(input);
    if (ok && wrapper->depth == 0) {
        return wrapper->values[--wrapper->valuesLen];
    }
    /* A fresh parser starts with all of these at zero. */
    wrapper->valuesLen = 0;
    wrapper->depth = 0;
    wrapper->objectsFound = 0;
    return Qundef;
}

/* Ruby Interface */

/*
 * Document-class: Yajl::Parser
 *
 * This class contains methods for parsing JSON directly from an IO object.
 * The only basic requirment currently is that the IO object respond to #read(len) and #eof?
 * The IO is parsed until a complete JSON object has been read and a ruby object will be returned.
 */

/*
 * Document-method: new
 *
 * call-seq: new([:symbolize_keys => true, [:allow_comments => false[, :check_utf8 => false]]])
 *
 * :symbolize_keys will turn hash keys into Ruby symbols, defaults to false.
 *
 * :allow_comments will turn on/off the check for comments inside the JSON stream, defaults to true.
 *
 * :check_utf8 will validate UTF8 characters found in the JSON stream, defaults to true.
 */
static VALUE rb_yajl_parser_new(int argc, VALUE * argv, VALUE klass) {
    yajl_parser_wrapper * wrapper;
    VALUE opts, obj;
    int allowComments = 1, checkUTF8 = 1, symbolizeKeys = 0;

    /* Scan off config vars */
    if (rb_scan_args(argc, argv, "01", &opts) == 1) {
        Check_Type(opts, T_HASH);

        if (rb_hash_aref(opts, sym_allow_comments) == Qfalse) {
            allowComments = 0;
        }
        if (rb_hash_aref(opts, sym_check_utf8) == Qfalse) {
            checkUTF8 = 0;
        }
        if (rb_hash_aref(opts, sym_symbolize_keys) == Qtrue || rb_hash_aref(opts, sym_symbolize_names) == Qtrue) {
            symbolizeKeys = 1;
        }
    }
    obj = TypedData_Make_Struct(klass, yajl_parser_wrapper, &yajl_parser_wrapper_type, wrapper);
    /* Made by yajl_parser_handle when first needed: the one-shot parser doesn't use it. */
    wrapper->parser = NULL;
    wrapper->values = NULL;
    wrapper->valuesLen = wrapper->valuesCapa = 0;
    wrapper->frames = NULL;
    wrapper->depth = wrapper->framesCapa = 0;
    wrapper->internalEncoding = NULL;
    wrapper->keyCache = NULL;
    wrapper->allowComments = allowComments;
    wrapper->checkUTF8 = checkUTF8;
    wrapper->used = 0;
    wrapper->stackOnly = 0;
    wrapper->decodeBuf = NULL;
    wrapper->objectsFound = 0;
    wrapper->symbolizeKeys = symbolizeKeys;
    wrapper->parse_complete_callback = Qnil;
    rb_obj_call_init(obj, 0, 0);
    return obj;
}

/* The fast parser checks both stack limits before emitting events. A wide
 * or deeply nested document retries with the ordinary growable builder. */
YAJL_EXT_NOINLINE VALUE yajl_try_stack_parse(VALUE input, int allowComments, int checkUTF8,
                                            int symbolizeKeys) {
    VALUE values[STACK_PARSE_VALUES];
    yajl_builder_frame frames[STACK_PARSE_DEPTH];
    yajl_parser_wrapper w = {0};

    /* Dense arrays can fill the stack in two bytes per value. Start on
     * the heap for larger arrays, which also benefit from a private cache. */
    if (RSTRING_LEN(input) > 2 * STACK_PARSE_VALUES) {
        const unsigned char *p = (const unsigned char *)RSTRING_PTR(input);
        const unsigned char *end = p + RSTRING_LEN(input);
        p = yajl_fp_skip(p, end, allowComments);
        if (!p || p == end || *p != '{') return Qundef;
    }
    w.parse_complete_callback = Qnil;
    w.values = values;
    w.valuesCapa = STACK_PARSE_VALUES;
    w.frames = frames;
    w.framesCapa = STACK_PARSE_DEPTH;
    w.internalEncoding = rb_default_internal_encoding();
    w.symbolizeKeys = symbolizeKeys;
    w.allowComments = allowComments;
    w.checkUTF8 = checkUTF8;
    w.stackOnly = 1;
    return yajl_try_fast_parse(&w, input);
}

static VALUE rb_yajl_parser_s_parse(int argc, VALUE * argv, VALUE klass) {
    VALUE input, opts = Qnil, rbufsize = Qnil;
    int allowComments = 1, checkUTF8 = 1, symbolizeKeys = 0;

    rb_scan_args(argc, argv, "12", &input, &opts, &rbufsize);

    if (RB_LIKELY(klass == cParser && yajl_unpatched(klass) && !rb_block_given_p() && RB_TYPE_P(input, T_STRING))) {
        long len;
        if (argc > 1) {
            Check_Type(opts, T_HASH);
            if (rb_hash_aref(opts, sym_allow_comments) == Qfalse) {
                allowComments = 0;
            }
            if (rb_hash_aref(opts, sym_check_utf8) == Qfalse) {
                checkUTF8 = 0;
            }
            if (rb_hash_aref(opts, sym_symbolize_keys) == Qtrue || rb_hash_aref(opts, sym_symbolize_names) == Qtrue) {
                symbolizeKeys = 1;
            }
        }
        if (rbufsize != Qnil) {
            Check_Type(rbufsize, T_FIXNUM);
        }

        len = RSTRING_LEN(input);
        /* Retain the per-document symbol cache above the original tiny-input cutoff. */
        if (len <= (symbolizeKeys ? 64 : STACK_PARSE_BYTES)) {
            VALUE result = yajl_try_stack_parse(input, allowComments, checkUTF8, symbolizeKeys);
            if (RB_LIKELY(result != Qundef)) {
                return result;
            }
        }
        {
            yajl_parser_wrapper * wrapper;
            VALUE parser_obj = TypedData_Make_Struct(cParser, yajl_parser_wrapper, &yajl_parser_wrapper_type, wrapper);
            VALUE result;

            wrapper->parser = NULL;
            wrapper->values = NULL;
            wrapper->valuesLen = wrapper->valuesCapa = 0;
            wrapper->frames = NULL;
            wrapper->depth = wrapper->framesCapa = 0;
            wrapper->internalEncoding = rb_default_internal_encoding();
            wrapper->keyCache = NULL;
            wrapper->allowComments = allowComments;
            wrapper->checkUTF8 = checkUTF8;
            wrapper->used = 1;
            wrapper->stackOnly = 0;
            wrapper->decodeBuf = NULL;
            wrapper->objectsFound = 0;
            wrapper->symbolizeKeys = symbolizeKeys;
            wrapper->parse_complete_callback = Qnil;

            result = yajl_try_fast_parse(wrapper, input);
            if (RB_LIKELY(result != Qundef)) {
                yajl_release_buffers(wrapper);
                RB_GC_GUARD(parser_obj);
                return result;
            }
            /* Error or multi-document string: fall through to yajl for exact error reporting. */
            yajl_parse_chunk((const unsigned char *)RSTRING_PTR(input), (unsigned int)RSTRING_LEN(input),
                             yajl_parser_handle(wrapper));
            yajl_parse_complete(yajl_parser_handle(wrapper));
            result = yajl_take_result(wrapper);
            RB_GC_GUARD(parser_obj);
            RB_GC_GUARD(input);
            return result;
        }
    }

    {
        /* A replacement for .new may require the options hash, which 1.4 always passed. */
        VALUE parser = rb_funcall(klass, intern_new, 1, argc == 1 ? rb_hash_new() : opts);
        VALUE call_argv[2] = { input, rbufsize };
        return rb_funcall_passing_block(parser, intern_parse, 2, call_argv);
    }
}

/*
 * Document-method: initialize
 *
 * call-seq: new([:symbolize_keys => true, [:allow_comments => false[, :check_utf8 => false]]])
 *
 * :symbolize_keys will turn hash keys into Ruby symbols, defaults to false.
 *
 * :allow_comments will turn on/off the check for comments inside the JSON stream, defaults to true.
 *
 * :check_utf8 will validate UTF8 characters found in the JSON stream, defaults to true.
 */
static VALUE rb_yajl_parser_init(int argc, VALUE * argv, VALUE self) {
    return self;
}

/* A new buffer for IO#read, as long as the reads it's for, and cleared. */
static VALUE yajl_read_buffer(long size) {
    VALUE buffer = rb_str_new(0, size);
    memset(RSTRING_PTR(buffer), 0, size);
    return buffer;
}

/* The String to parse, which has to stay as it is until the end. A callback can change the one it
 * came from, so parse a frozen copy then. A long String shares its bytes with the copy. */
static VALUE yajl_steady_input(yajl_parser_wrapper * wrapper, VALUE str) {
    return wrapper->parse_complete_callback == Qnil ? str : rb_str_new_frozen(str);
}

/*
 * Document-method: parse
 *
 * call-seq:
 *  parse(input, buffer_size=8192)
 *  parse(input, buffer_size=8192) { |obj| ... }
 *
 * +input+ can either be a string or an IO to parse JSON from
 *
 * +buffer_size+ is the size of chunk that will be parsed off the input (if it's an IO) for each loop of the parsing process.
 * 8192 is a good balance between the different types of streams (off disk, off a socket, etc...), but this option
 * is here so the caller can better tune their parsing depending on the type of stream being passed.
 * A larger read buffer will perform better for files off disk, where as a smaller size may be more efficient for
 * reading off of a socket directly.
 *
 * If a block was passed, it's called when an object has been parsed off the stream. This is especially
 * usefull when parsing a stream of multiple JSON objects.
 *
 * NOTE: you can optionally assign the +on_parse_complete+ callback, and it will be called the same way the optional
 * block is for this method.
*/
static VALUE rb_yajl_parser_parse(int argc, VALUE * argv, VALUE self) {
    yajl_parser_wrapper * wrapper;
    VALUE rbufsize, input, blk;
    unsigned int len;
    const char * cptr;

    GetParser(self, wrapper);

    /* setup our parameters */
    rb_scan_args(argc, argv, "11&", &input, &rbufsize, &blk);
    if (NIL_P(rbufsize)) {
        rbufsize = INT2FIX(READ_BUFSIZE);
    } else {
        Check_Type(rbufsize, T_FIXNUM);
    }
    if (!NIL_P(blk)) {
        rb_yajl_parser_set_complete_cb(self, blk);
    }
    wrapper->internalEncoding = rb_default_internal_encoding();

    if (TYPE(input) == T_STRING) {
        if (wrapper->parse_complete_callback == Qnil && !wrapper->used) {
            VALUE result;
            wrapper->used = 1;
            result = yajl_try_fast_parse(wrapper, input);
            if (result != Qundef) {
                return result;
            }
        }
        wrapper->used = 1;
        input = yajl_steady_input(wrapper, input);
        cptr = RSTRING_PTR(input);
        len = (unsigned int)RSTRING_LEN(input);
        yajl_parse_chunk((const unsigned char*)cptr, len, yajl_parser_handle(wrapper));
        RB_GC_GUARD(input);  /* Compaction could move a short String's bytes while they're parsed */
    } else if (rb_respond_to(input, intern_io_read)) {
        VALUE parsed = yajl_read_buffer(FIX2LONG(rbufsize));
        VALUE chunk;
        wrapper->used = 1;
        while ((chunk = rb_funcall(input, intern_io_read, 2, rbufsize, parsed)) != Qnil) {
            wrapper->internalEncoding = rb_default_internal_encoding();
            /* It can return a String of its own, or fill the buffer and return something else. */
            chunk = yajl_steady_input(wrapper, RB_TYPE_P(chunk, T_STRING) ? chunk : parsed);
            cptr = RSTRING_PTR(chunk);
            len = (unsigned int)RSTRING_LEN(chunk);
            yajl_parse_chunk((const unsigned char*)cptr, len, yajl_parser_handle(wrapper));
            RB_GC_GUARD(chunk);
            /* An empty read isn't always the end. A stream that decompresses its source, say, can
             * return "" until it has read enough. It is the end for ARGF, which never returns nil
             * when it's given a buffer, and a size of 0 would read "" forever. */
            if (len == 0 && (FIX2LONG(rbufsize) == 0 || RTEST(rb_obj_is_kind_of(input, cArgf)))) {
                break;
            }
        }
        RB_GC_GUARD(parsed);
    } else {
        rb_raise(cParseError, "input must be a string or IO");
    }

    /* parse any remaining buffered data */
    yajl_parse_complete(yajl_parser_handle(wrapper));

    if (wrapper->parse_complete_callback != Qnil) {
        if (!yajl_compat_done(wrapper) && wrapper->depth == 0) {
            yajl_compat_check(wrapper);
        }
        return Qnil;
    }

    return yajl_take_result(wrapper);
}

/*
 * Document-method: parse_chunk
 *
 * call-seq: parse_chunk(string_chunk)
 *
 * +string_chunk+ can be a partial or full JSON string to push on the parser.
 *
 * This method will throw an exception if the +on_parse_complete+ callback hasn't been assigned yet.
 * The +on_parse_complete+ callback assignment is required so the user can handle objects that have been
 * parsed off the stream as they're found.
 */
static VALUE rb_yajl_parser_parse_chunk(VALUE self, VALUE chunk) {
    yajl_parser_wrapper * wrapper;
    unsigned int len;

    GetParser(self, wrapper);
    if (NIL_P(chunk)) {
        rb_raise(cParseError, "Can't parse a nil string.");
    }

    if (wrapper->parse_complete_callback != Qnil) {
        const char * cptr;
        if (TYPE(chunk) != T_STRING) {
            rb_raise(cParseError, "chunk must be a string");
        }
        chunk = yajl_steady_input(wrapper, chunk);
        cptr = RSTRING_PTR(chunk);
        wrapper->internalEncoding = rb_default_internal_encoding();
        wrapper->used = 1;
        len = (unsigned int)RSTRING_LEN(chunk);
        yajl_parse_chunk((const unsigned char*)cptr, len, yajl_parser_handle(wrapper));
        RB_GC_GUARD(chunk);
    } else {
        rb_raise(cParseError, "The on_parse_complete callback isn't setup, parsing useless.");
    }

    return Qnil;
}

/*
 * Document-method: on_parse_complete=
 *
 * call-seq: on_parse_complete = Proc.new { |obj| ... }
 *
 * This callback setter allows you to pass a Proc/lambda or any other object that responds to #call.
 *
 * It will pass a single parameter, the ruby object built from the last parsed JSON object
 */
static VALUE rb_yajl_parser_set_complete_cb(VALUE self, VALUE callback) {
    yajl_parser_wrapper * wrapper;
    GetParser(self, wrapper);
    wrapper->parse_complete_callback = callback;
    return Qnil;
}

/*
 * An event stream pulls data off the IO source into the buffer,
 * then runs the lexer over that stream.
 */
struct yajl_event_stream_s {
    yajl_alloc_funcs *funcs;

    VALUE stream;     // source

    VALUE buffer;
    unsigned int offset;

    yajl_lexer lexer; // event source

    unsigned int depth; // containers being built, to bound the recursion
};

typedef struct yajl_event_stream_s *yajl_event_stream_t;

struct yajl_event_s {
    yajl_tok token;
    const char *buf;
    unsigned int len;
};
typedef struct yajl_event_s yajl_event_t;

static void yajl_event_stream_check_token(yajl_event_stream_t parser, yajl_tok token) {
    if (token == yajl_tok_error) {
        rb_raise(cParseError, "lexical error: %s", yajl_lex_error_to_string(yajl_lex_get_error(parser->lexer)));
    }
}

static yajl_event_t yajl_event_stream_next(yajl_event_stream_t parser, int pop) {
    assert(parser->stream);
    assert(parser->buffer);

    while (1) {
        if (parser->offset >= RSTRING_LEN(parser->buffer)) {
            //printf("reading offset %d size %ld\n", parser->offset, RSTRING_LEN(parser->buffer));

            // Refill the buffer
            VALUE chunk = rb_funcall(parser->stream, intern_io_read, 2, INT2FIX(RSTRING_LEN(parser->buffer)), parser->buffer);
            if (chunk != parser->buffer && RB_TYPE_P(chunk, T_STRING)) {
                // It returned a String of its own.
                rb_str_replace(parser->buffer, chunk);
            }
            // At the end, the buffer can still hold what was read before.
            if (chunk == Qnil || RSTRING_LEN(parser->buffer) == 0) {
                yajl_event_t event = {
                    .token = yajl_tok_eof,
                };
                return event;
            }

            parser->offset = 0;
        }

        // Try to pull an event off the lexer
        yajl_event_t event;

        yajl_tok token;
        if (pop == 0) {
            //printf("peeking %p %ld %d\n", RSTRING_PTR(parser->buffer), RSTRING_LEN(parser->buffer), parser->offset);
            token = yajl_lex_peek(parser->lexer, (const unsigned char *)RSTRING_PTR(parser->buffer), (unsigned int)RSTRING_LEN(parser->buffer), parser->offset);
            //printf("peeked event %d\n", token);

            if (token == yajl_tok_eof) {
                parser->offset = (unsigned int)RSTRING_LEN(parser->buffer);
                continue;
            }

            yajl_event_stream_check_token(parser, token);

            event.token = token;

            return event;
        }

        //printf("popping\n");
        token = yajl_lex_lex(parser->lexer, (const unsigned char *)RSTRING_PTR(parser->buffer), (unsigned int)RSTRING_LEN(parser->buffer), &parser->offset, (const unsigned char **)&event.buf, &event.len);
        //printf("popped event %d\n", token);

        if (token == yajl_tok_eof) {
           continue;
        }

        yajl_event_stream_check_token(parser, token);

        event.token = token;

        return event;
    }

    return (yajl_event_t){0};
}

static VALUE rb_yajl_projector_filter_array_subtree(yajl_event_stream_t parser, VALUE schema, yajl_event_t event);
static VALUE rb_yajl_projector_filter_object_subtree(yajl_event_stream_t parser, VALUE schema, yajl_event_t event);
static void rb_yajl_projector_ignore_value(yajl_event_stream_t parser);
static void rb_yajl_projector_ignore_container(yajl_event_stream_t parser);
static VALUE rb_yajl_projector_build_simple_value(yajl_event_stream_t parser, yajl_event_t event);
static VALUE rb_yajl_projector_build_string(yajl_event_stream_t parser, yajl_event_t event);

static VALUE rb_yajl_projector_filter(yajl_event_stream_t parser, VALUE schema, yajl_event_t event) {
    assert(parser->stream);

    VALUE result;

    switch(event.token) {
        case yajl_tok_left_brace:
        case yajl_tok_left_bracket:
            // Building a container recurses, so unbounded nesting would overflow the C stack.
            // Skipped containers don't recurse, so they need no limit.
            if (++parser->depth > YAJL_MAX_DEPTH) {
                rb_raise(cParseError, "Max nesting depth of %d exceeded", YAJL_MAX_DEPTH);
            }

            if (event.token == yajl_tok_left_brace) {
                result = rb_yajl_projector_filter_array_subtree(parser, schema, event);
            } else {
                result = rb_yajl_projector_filter_object_subtree(parser, schema, event);
            }

            parser->depth--;
            return result;
        default:
            return rb_yajl_projector_build_simple_value(parser, event);
    }
}

static VALUE rb_yajl_projector_filter_array_subtree(yajl_event_stream_t parser, VALUE schema, yajl_event_t event) {
    assert(event.token == yajl_tok_left_brace);

    VALUE ary = rb_ary_new();

    while (1) {
        event = yajl_event_stream_next(parser, 1);

        if (event.token == yajl_tok_right_brace) {
            break;
        }

        VALUE val = rb_yajl_projector_filter(parser, schema, event);
        rb_ary_push(ary, val);

        event = yajl_event_stream_next(parser, 0);
        if (event.token == yajl_tok_comma) {
            event = yajl_event_stream_next(parser, 1);
            assert(event.token == yajl_tok_comma);

            event = yajl_event_stream_next(parser, 0);
            if (!(event.token == yajl_tok_string || event.token == yajl_tok_integer || event.token == yajl_tok_double || event.token == yajl_tok_null || event.token == yajl_tok_bool || event.token == yajl_tok_left_bracket || event.token == yajl_tok_left_brace)) {
                rb_raise(cParseError, "read a comma, expected a value to follow, actually read %s", yajl_tok_name(event.token));
            }
        } else if (event.token != yajl_tok_right_brace) {
            rb_raise(cParseError, "didn't read a comma, expected closing array, actually read %s", yajl_tok_name(event.token));
        }
    }

    return ary;
}

static VALUE rb_yajl_projector_filter_object_subtree(yajl_event_stream_t parser, VALUE schema, yajl_event_t event) {
    assert(event.token == yajl_tok_left_bracket);

    VALUE hsh = rb_hash_new();

    while (1) {
        event = yajl_event_stream_next(parser, 1);

        if (event.token == yajl_tok_right_bracket) {
            break;
        }

        if (!(event.token == yajl_tok_string || event.token == yajl_tok_string_with_escapes)) {
            rb_raise(cParseError, "Expected string, unexpected stream event %s", yajl_tok_name(event.token));
        }

        VALUE key = rb_yajl_projector_build_string(parser, event);

        event = yajl_event_stream_next(parser, 1);
        if (!(event.token == yajl_tok_colon)) {
            rb_raise(cParseError, "Expected colon, unexpected stream event %s", yajl_tok_name(event.token));
        }

        // nil schema means reify the subtree from here on
        // otherwise if the schema has a key for this we want it
        int interesting = (schema == Qnil || rb_funcall(schema, rb_intern("key?"), 1, key) == Qtrue);
        if (!interesting) {
            rb_yajl_projector_ignore_value(parser);
            goto peek_comma;
        }

        // The schema can run Ruby code that changes the buffer, so ask it before the value is read,
        // which can point into the buffer.
        VALUE key_schema;
        if (schema == Qnil) {
            key_schema = Qnil;
        } else {
            key_schema = rb_hash_aref(schema, key);
        }

        yajl_event_t value_event = yajl_event_stream_next(parser, 1);

        VALUE val = rb_yajl_projector_filter(parser, key_schema, value_event);

        rb_str_freeze(key);
        rb_hash_aset(hsh, key, val);

    peek_comma:

        event = yajl_event_stream_next(parser, 0);
        if (event.token == yajl_tok_comma) {
            event = yajl_event_stream_next(parser, 1);
            assert(event.token == yajl_tok_comma);

            event = yajl_event_stream_next(parser, 0);
            if (!(event.token == yajl_tok_string || event.token == yajl_tok_string_with_escapes)) {
                rb_raise(cParseError, "read a comma, expected a key to follow, actually read %s", yajl_tok_name(event.token));
            }
        } else if (event.token != yajl_tok_right_bracket) {
            rb_raise(cParseError, "read a value without tailing comma, expected closing bracket, actually read %s", yajl_tok_name(event.token));
        }
    }

    return hsh;
}

/*
# After reading a key if we know we are not interested in the next value,
    # read and discard all its stream events.
    #
    # Values can be simple (string, numeric, boolean, null) or compound (object
    # or array).
    #
    # Returns nothing.
*/
static void rb_yajl_projector_ignore_value(yajl_event_stream_t parser) {
    yajl_event_t value_event = yajl_event_stream_next(parser, 1);

    switch (value_event.token) {
        case yajl_tok_null:
        case yajl_tok_bool:
        case yajl_tok_integer:
        case yajl_tok_double:
        case yajl_tok_string:
        case yajl_tok_string_with_escapes:
            return;
        default:
            break;
    }

    if (value_event.token == yajl_tok_left_brace || value_event.token == yajl_tok_left_bracket) {
        rb_yajl_projector_ignore_container(parser);
        return;
    }

    rb_raise(cParseError, "unknown value type to ignore %s", yajl_tok_name(value_event.token));
}

/*
# Given the start of an array or object, read until the closing event.
# Object structures can nest and this is considered.
#
# Returns nothing.
*/
static void rb_yajl_projector_ignore_container(yajl_event_stream_t parser) {
  int depth = 1;

  while (depth > 0) {
    yajl_event_t event = yajl_event_stream_next(parser, 1);

    if (event.token == yajl_tok_eof) {
        return;
    }

    if (event.token == yajl_tok_left_bracket || event.token == yajl_tok_left_brace) {
        depth += 1;
    } else if (event.token == yajl_tok_right_bracket || event.token == yajl_tok_right_brace) {
        depth -= 1;
    }
  }
}

static VALUE rb_yajl_projector_build_simple_value(yajl_event_stream_t parser, yajl_event_t event) {
    assert(parser->stream);

    switch (event.token) {
        case yajl_tok_null:;
            return Qnil;
        case yajl_tok_bool:;
            if (memcmp(event.buf, "true", 4) == 0) {
                return Qtrue;
            } else if (memcmp(event.buf, "false", 5) == 0) {
                return Qfalse;
            } else {
                rb_raise(cStandardError, "unknown boolean token %s", event.buf);
            }
        case yajl_tok_integer:;
        case yajl_tok_double:;
            char *buf = (char *)malloc(event.len + 1);
            buf[event.len] = 0;
            memcpy(buf, event.buf, event.len);

            VALUE val;
            if (memchr(buf, '.', event.len) ||
                memchr(buf, 'e', event.len) ||
                memchr(buf, 'E', event.len)) {
                val = rb_float_new(strtod(buf, NULL));
            } else {
                val = rb_cstr2inum(buf, 10);
            }
            free(buf);

            return val;

        case yajl_tok_string:;
        case yajl_tok_string_with_escapes:;
            return rb_yajl_projector_build_string(parser, event);

        case yajl_tok_eof:;
            rb_raise(cParseError, "unexpected eof while constructing value");

        case yajl_tok_comma:
            rb_raise(cParseError, "unexpected comma while constructing value");

        case yajl_tok_colon:
            rb_raise(cParseError, "unexpected colon while constructing value");

        default:;
            rb_raise(cParseError, "unexpected %s while constructing value", yajl_tok_name(event.token));
    }
}

static VALUE rb_yajl_projector_build_string(yajl_event_stream_t parser, yajl_event_t event) {
    switch (event.token) {
        case yajl_tok_string:; {
            VALUE str = rb_str_new(event.buf, event.len);
            rb_enc_associate(str, utf8Encoding);

            rb_encoding *default_internal_enc = rb_default_internal_encoding();
            if (default_internal_enc) {
                str = rb_str_export_to_enc(str, default_internal_enc);
            }

            return str;
        }

        case yajl_tok_string_with_escapes:; {
            //printf("decoding string with escapes\n");

            yajl_buf strBuf = yajl_buf_alloc(parser->funcs);
            yajl_string_decode(strBuf, (const unsigned char *)event.buf, event.len);
            if (yajl_buf_err(strBuf)) {
                rb_raise(cParseError, "YAJL internal error: failed to allocate memory");
            }

            VALUE str = rb_str_new((const char *)yajl_buf_data(strBuf), yajl_buf_len(strBuf));
            rb_enc_associate(str, utf8Encoding);

            yajl_buf_free(strBuf);

            rb_encoding *default_internal_enc = rb_default_internal_encoding();
            if (default_internal_enc) {
                str = rb_str_export_to_enc(str, default_internal_enc);
            }

            return str;
        }

        default:; {
            rb_bug("we should never get here");
        }
    }
}

struct yajl_projector_args {
    yajl_event_stream_t parser;
    VALUE schema;
};

static VALUE rb_yajl_projector_project_body(VALUE pointer) {
    struct yajl_projector_args *args = (struct yajl_projector_args *)pointer;

    // The first read can raise too, so it goes inside rb_ensure with the rest.
    yajl_event_t event = yajl_event_stream_next(args->parser, 1);

    if (!(event.token == yajl_tok_left_brace || event.token == yajl_tok_left_bracket)) {
        rb_raise(cParseError, "expected left bracket or brace, actually read %s", yajl_tok_name(event.token));
    }

    return rb_yajl_projector_filter(args->parser, args->schema, event);
}

static VALUE rb_yajl_projector_project_ensure(VALUE pointer) {
    yajl_lex_free(((yajl_event_stream_t)pointer)->lexer);
    return Qnil;
}

/*
 * Document-method: project
 */
static VALUE rb_yajl_projector_project(VALUE self, VALUE schema) {
    VALUE stream = rb_iv_get(self, "@stream");

    long buffer_size = FIX2LONG(rb_iv_get(self, "@buffer_size"));
    VALUE buffer = yajl_read_buffer(buffer_size);

    struct yajl_event_stream_s parser = {
        .funcs = &rb_alloc_funcs,

        .stream = stream,

        .buffer = buffer,
        .offset = (unsigned int)buffer_size,

        .lexer = yajl_lex_alloc(&rb_alloc_funcs, 0, 1),
    };

    struct yajl_projector_args args = {
        .parser = &parser,
        .schema = schema,
    };

    VALUE result = rb_ensure(rb_yajl_projector_project_body, (VALUE)&args,
                             rb_yajl_projector_project_ensure, (VALUE)&parser);

    RB_GC_GUARD(stream);
    RB_GC_GUARD(buffer);

    return result;
}

/*
 * Document-class: Yajl::Encoder
 *
 * This class contains methods for encoding a Ruby object into JSON, streaming it's output into an IO object.
 * The IO object need only respond to #write(str)
 * The JSON stream created is written to the IO in chunks, as it's being created.
 */

static unsigned char * defaultIndentString = (unsigned char *)"  ";
/*
 * Document-method: new
 *
 * call-seq: initialize([:pretty => false[, :indent => '  '][, :terminator => "\n"]])
  *
  * :pretty will enable/disable beautifying or "pretty priting" the output string.
  *
  * :indent is the character(s) used to indent the output string.
  *
  * :terminator allows you to specify a character to be used as the termination character after a full JSON string has been generated by
  * the encoder. This would be especially useful when encoding in chunks (via a block or callback during the encode process), to be able to
  * determine when the last chunk of the current encode is sent.
  * If you specify this option to be nil, it will be ignored if encoding directly to an IO or simply returning a string. But if a block is used,
  * the encoder will still pass it - I hope that makes sense ;).
 */
static VALUE rb_yajl_encoder_new(int argc, VALUE * argv, VALUE klass) {
    yajl_encoder_wrapper * wrapper;
    VALUE opts = Qnil, obj, indent = Qnil;
    long len = -1;
    int beautify = 0, htmlSafe = 0;

    /* Scan off config vars */
    if (rb_scan_args(argc, argv, "01", &opts) == 1) {
        Check_Type(opts, T_HASH);

        if (rb_hash_aref(opts, sym_pretty) == Qtrue) {
            beautify = 1;
            indent = rb_hash_aref(opts, sym_indent);
            if (indent != Qnil) {
                Check_Type(indent, T_STRING);
                indent = rb_str_new_frozen(rb_str_export_to_enc(indent, utf8Encoding));
                len = yajl_indent_length(indent);
            }
        }

        if (rb_hash_aref(opts, sym_html_safe) == Qtrue) {
          htmlSafe = 1;
        }

        if (rb_hash_aref(opts, sym_entities) == Qtrue) {
          htmlSafe = 2;
        }
    }

    obj = TypedData_Make_Struct(klass, yajl_encoder_wrapper, &yajl_encoder_wrapper_type, wrapper);
    wrapper->indentLen = 2;
    wrapper->pretty = beautify;
    wrapper->htmlSafe = htmlSafe;
    wrapper->on_progress_callback = Qnil;
    if (len >= 0) {
        /* Not until the encoder can free it, because reading the options can raise. */
        wrapper->indentString = (unsigned char *)xmalloc(len + 1);
        memcpy(wrapper->indentString, RSTRING_PTR(indent), len);
        wrapper->indentString[len] = '\0';
        wrapper->indentLen = len;
        RB_GC_GUARD(indent);
    }
    wrapper->terminator = opts == Qnil ? 0 : yajl_terminator_option(opts);
    rb_obj_call_init(obj, 0, 0);
    return obj;
}

static void yajl_encoder_set_arg(VALUE arg, VALUE *opts, VALUE *io) {
    if (RB_TYPE_P(arg, T_HASH)) {
        *opts = arg;
    } else if (rb_respond_to(arg, intern_write)) {
        *io = arg;
    }
}

static void yajl_encoder_extract_arg(VALUE arg, VALUE *opts, VALUE *io) {
    VALUE array;
    if (CLASS_OF(arg) == rb_cHash) {
        *opts = arg;
        return;
    }

    /* The 1.4 wrapper called args.flatten!, including implicit to_ary
     * conversions. Let Ruby handle nested arrays on a private copy. */
    array = rb_check_array_type(arg);
    if (NIL_P(array)) {
        yajl_encoder_set_arg(arg, opts, io);
    } else {
        VALUE flat = rb_ary_new_from_args(1, array);
        long i;
        rb_funcall(flat, intern_flatten_bang, 0);
        for (i = 0; i < RARRAY_LEN(flat); i++) {
            yajl_encoder_set_arg(RARRAY_AREF(flat, i), opts, io);
        }
    }
}

YAJL_EXT_NOINLINE VALUE yajl_encode_args(int argc, VALUE * argv, VALUE klass, int direct) {
    VALUE obj = argv[0], opts = Qnil, io = Qnil, blk = Qnil;
    VALUE indent_str = Qnil, terminator = 0;
    const char *indent = (const char *)defaultIndentString;
    size_t indent_len = 2;
    int pretty = 0, html_safe = 0;

    if (argc == 2 && RB_TYPE_P(argv[1], T_ARRAY)) {
        /* Yajl.dump already packs its arguments into an array. */
        long i;
        for (i = 0; i < RARRAY_LEN(argv[1]); i++) {
            yajl_encoder_extract_arg(RARRAY_AREF(argv[1], i), &opts, &io);
        }
    } else if (argc > 1) {
        int i;
        for (i = 1; i < argc; i++) {
            yajl_encoder_extract_arg(argv[i], &opts, &io);
        }
    }

    if (RB_UNLIKELY(!direct)) {
        VALUE enc = rb_funcall(klass, intern_new, 1, opts == Qnil ? rb_hash_new() : opts);
        VALUE call_argv[2] = { obj, io };
        return rb_funcall_passing_block(enc, intern_encode, 2, call_argv);
    }

    if (rb_block_given_p()) {
        blk = rb_block_proc();
    }

    if (opts != Qnil) {
        if (rb_hash_aref(opts, sym_pretty) == Qtrue) {
            VALUE ind;
            pretty = 1;
            ind = rb_hash_aref(opts, sym_indent);
            if (ind != Qnil) {
                long len;
                Check_Type(ind, T_STRING);
                /* Ruby code that runs during the encode can change the caller's String. */
                indent_str = rb_str_new_frozen(rb_str_export_to_enc(ind, utf8Encoding));
                len = yajl_indent_length(indent_str);
                if (len >= 0) {
                    indent = RSTRING_PTR(indent_str);
                    indent_len = len;
                }
            }
        }
        if (rb_hash_aref(opts, sym_html_safe) == Qtrue) {
            html_safe = 1;
        }
        if (rb_hash_aref(opts, sym_entities) == Qtrue) {
            html_safe = 2;
        }
        terminator = yajl_terminator_option(opts);
    }

    {
        VALUE ret = yajl_encode_direct(obj, pretty, indent, indent_len, html_safe, terminator, io, &blk, blk);
        RB_GC_GUARD(indent_str);
        RB_GC_GUARD(terminator);
        return ret;
    }
}

/* Yajl.dump passes its other arguments in an array, so having none can look like []. */
static int yajl_no_args(int argc, const VALUE * argv) {
    return argc == 0 || (argc == 1 && RB_TYPE_P(argv[0], T_ARRAY) && RARRAY_LEN(argv[0]) == 0);
}

static VALUE rb_yajl_encoder_s_encode(int argc, VALUE * argv, VALUE klass) {
    int direct = klass == cEncoder && yajl_unpatched(klass);

    if (RB_UNLIKELY(argc < 1)) {
        rb_error_arity(argc, 1, UNLIMITED_ARGUMENTS);
    }
    /* No options, IO or block */
    if (RB_LIKELY(direct && !rb_block_given_p() && yajl_no_args(argc - 1, argv + 1))) {
        return yajl_encode_plain(argv[0]);
    }
    return yajl_encode_args(argc, argv, klass, direct);
}

/*
 * Document-method: initialize
 *
 * call-seq: initialize([:pretty => false[, :indent => '  '][, :terminator => "\n"]])
 *
 * :pretty will enable/disable beautifying or "pretty priting" the output string.
 *
 * :indent is the character(s) used to indent the output string.
 *
 * :terminator allows you to specify a character to be used as the termination character after a full JSON string has been generated by
 * the encoder. This would be especially useful when encoding in chunks (via a block or callback during the encode process), to be able to
 * determine when the last chunk of the current encode is sent.
 * If you specify this option to be nil, it will be ignored if encoding directly to an IO or simply returning a string. But if a block is used,
 * the encoder will still pass it - I hope that makes sense ;).
 */
static VALUE rb_yajl_encoder_init(int argc, VALUE * argv, VALUE self) {
    return self;
}

/*
 * Document-method: encode
 *
 * call-seq: encode(obj[, io[, &block]])
 *
 * +obj+ is the Ruby object to encode to JSON
 *
 * +io+ is an optional IO used to stream the encoded JSON string to.
 * If +io+ isn't specified, this method will return the resulting JSON string. If +io+ is specified, this method returns nil
 *
 * If an optional block is passed, it's called when encoding is complete and passed the resulting JSON string
 *
 * It should be noted that you can reuse an instance of this class to continue encoding multiple JSON
 * to the same stream. Just continue calling this method, passing it the same IO object with new/different
 * ruby objects to encode. This is how streaming is accomplished.
 */
static VALUE rb_yajl_encoder_encode(int argc, VALUE * argv, VALUE self) {
    yajl_encoder_wrapper * wrapper;
    VALUE obj, io, blk;
    const char *indent;

    GetEncoder(self, wrapper);

    rb_scan_args(argc, argv, "11&", &obj, &io, &blk);

    if (blk != Qnil) {
        wrapper->on_progress_callback = blk;
    }

    indent = wrapper->indentString ? (const char *)wrapper->indentString : (const char *)defaultIndentString;
    return yajl_encode_direct(obj, wrapper->pretty, indent, wrapper->indentLen,
                              wrapper->htmlSafe, wrapper->terminator, io,
                              &wrapper->on_progress_callback, blk);
}

/*
 * Document-method: on_progress
 *
 * call-seq: on_progress = Proc.new {|str| ...}
 *
 * This callback setter allows you to pass a Proc/lambda or any other object that responds to #call.
 *
 * It will pass the caller a chunk of the encode buffer after it's reached it's internal max buffer size (defaults to 8kb).
 * For example, encoding a large object that would normally result in 24288 bytes of data will result in 3 calls to this callback (assuming the 8kb default encode buffer).
 */
static VALUE rb_yajl_encoder_set_progress_cb(VALUE self, VALUE callback) {
    yajl_encoder_wrapper * wrapper;
    GetEncoder(self, wrapper);
    wrapper->on_progress_callback = callback;
    return Qnil;
}


/* JSON Gem compatibility */

/*
 * Document-class: Hash
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of Hash to JSON
 */
static VALUE rb_yajl_json_ext_hash_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: Array
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of Array to JSON
 */
static VALUE rb_yajl_json_ext_array_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: Fixnum
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of Fixnum to JSON
 */
static VALUE rb_yajl_json_ext_fixnum_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: Float
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of Float to JSON
 */
static VALUE rb_yajl_json_ext_float_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: String
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of TrueClass to JSON
 */
static VALUE rb_yajl_json_ext_string_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: TrueClass
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of TrueClass to JSON
 */
static VALUE rb_yajl_json_ext_true_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: FalseClass
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of FalseClass to JSON
 */
static VALUE rb_yajl_json_ext_false_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: NilClass
 */
/*
 * Document-method: to_json
 *
 * call-seq: to_json(encoder=Yajl::Encoder.new)
 *
 * +encoder+ is an existing Yajl::Encoder used to encode JSON
 *
 * Encodes an instance of NilClass to JSON
 */
static VALUE rb_yajl_json_ext_nil_to_json(int argc, VALUE * argv, VALUE self) {
  YAJL_RB_TO_JSON;
}

/*
 * Document-class: Yajl::Encoder
 */
/*
 * Document-method: enable_json_gem_compatability
 *
 * call-seq: enable_json_gem_compatability
 *
 * Enables the JSON gem compatibility API
 */
static VALUE rb_yajl_encoder_enable_json_gem_ext(VALUE klass) {
    rb_define_method(rb_cHash, "to_json", rb_yajl_json_ext_hash_to_json, -1);
    rb_define_method(rb_cArray, "to_json", rb_yajl_json_ext_array_to_json, -1);
    rb_define_method(rb_cInteger, "to_json", rb_yajl_json_ext_fixnum_to_json, -1);
    rb_define_method(rb_cFloat, "to_json", rb_yajl_json_ext_float_to_json, -1);
    rb_define_method(rb_cString, "to_json", rb_yajl_json_ext_string_to_json, -1);
    rb_define_method(rb_cTrueClass, "to_json", rb_yajl_json_ext_true_to_json, -1);
    rb_define_method(rb_cFalseClass, "to_json", rb_yajl_json_ext_false_to_json, -1);
    rb_define_method(rb_cNilClass, "to_json", rb_yajl_json_ext_nil_to_json, -1);
    return Qnil;
}


/* Ruby Extension initializer */
void Init_yajl(void) {
#ifdef HAVE_RB_RACTOR_LOCAL_STORAGE_PTR_NEWKEY
    recent_keys = rb_ractor_local_storage_ptr_newkey(&recent_keys_type);
#endif
    mYajl = rb_define_module("Yajl");

    rb_define_const(mYajl, "MAX_DEPTH", INT2NUM(YAJL_MAX_DEPTH));

    cParseError = rb_define_class_under(mYajl, "ParseError", rb_eStandardError);
    cEncodeError = rb_define_class_under(mYajl, "EncodeError", rb_eStandardError);
    cStandardError = rb_const_get(rb_cObject, rb_intern("StandardError"));

    cArgf = rb_obj_class(rb_const_get(rb_cObject, rb_intern("ARGF")));
    rb_gc_register_mark_object(cArgf);

    cParser = rb_define_class_under(mYajl, "Parser", rb_cObject);
    rb_undef_alloc_func(cParser);
    rb_define_singleton_method(cParser, "new", rb_yajl_parser_new, -1);
    rb_define_singleton_method(cParser, "parse", rb_yajl_parser_s_parse, -1);
    rb_define_method(cParser, "initialize", rb_yajl_parser_init, -1);
    rb_define_method(cParser, "parse", rb_yajl_parser_parse, -1);
    rb_define_method(cParser, "parse_chunk", rb_yajl_parser_parse_chunk, 1);
    rb_define_method(cParser, "<<", rb_yajl_parser_parse_chunk, 1);
    rb_define_method(cParser, "on_parse_complete=", rb_yajl_parser_set_complete_cb, 1);

    cProjector = rb_define_class_under(mYajl, "Projector", rb_cObject);
    rb_define_method(cProjector, "project", rb_yajl_projector_project, 1);

    yajl_enc_register_buffers();
    cEncoder = rb_define_class_under(mYajl, "Encoder", rb_cObject);
    rb_undef_alloc_func(cEncoder);
    rb_define_singleton_method(cEncoder, "new", rb_yajl_encoder_new, -1);
    rb_define_singleton_method(cEncoder, "encode", rb_yajl_encoder_s_encode, -1);
    rb_define_method(cEncoder, "initialize", rb_yajl_encoder_init, -1);
    rb_define_method(cEncoder, "encode", rb_yajl_encoder_encode, -1);
    rb_define_method(cEncoder, "on_progress=", rb_yajl_encoder_set_progress_cb, 1);

    rb_define_singleton_method(cEncoder, "enable_json_gem_compatability", rb_yajl_encoder_enable_json_gem_ext, 0);

    intern_io_read = rb_intern("read");
    intern_call = rb_intern("call");
    intern_keys = rb_intern("keys");
    intern_to_s = rb_intern("to_s");
    intern_to_json = rb_intern("to_json");
    intern_to_sym = rb_intern("to_sym");
    intern_has_key = rb_intern("has_key?");
    intern_as_json = rb_intern("as_json");
    intern_write = rb_intern("write");
    intern_flatten_bang = rb_intern("flatten!");
    intern_new = rb_intern("new");
    intern_encode = rb_intern("encode");
    intern_parse = rb_intern("parse");
    intern_initialize = rb_intern("initialize");

    sym_allow_comments = ID2SYM(rb_intern("allow_comments"));
    sym_check_utf8 = ID2SYM(rb_intern("check_utf8"));
    sym_pretty = ID2SYM(rb_intern("pretty"));
    sym_indent = ID2SYM(rb_intern("indent"));
    sym_html_safe = ID2SYM(rb_intern("html_safe"));
    sym_entities = ID2SYM(rb_intern("entities"));
    sym_terminator = ID2SYM(rb_intern("terminator"));
    sym_symbolize_keys = ID2SYM(rb_intern("symbolize_keys"));
    sym_symbolize_names = ID2SYM(rb_intern("symbolize_names"));

    utf8Encoding = rb_utf8_encoding();

    /* Last, so that the hooks don't see the methods defined above. */
    yajl_watch_methods(cParser);
    yajl_watch_methods(cEncoder);
}
