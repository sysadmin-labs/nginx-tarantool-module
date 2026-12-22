
/*
 * Redistribution and use in source and binary forms, with or
 * without modification, are permitted provided that the following
 * conditions are met:
 *
 * 1. Redistributions of source code must retain the above
 *    copyright notice, this list of conditions and the
 *    following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above
 *    copyright notice, this list of conditions and the following
 *    disclaimer in the documentation and/or other materials
 *    provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY AUTHORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
 * AUTHORS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
 * BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
 * LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
 * THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * Copyright (C) 2015-2019 Tarantool AUTHORS:
 * please see AUTHORS file.
 */

#if !defined(__STDC_FORMAT_MACROS)
#  define __STDC_FORMAT_MACROS 1
#endif /* !__STDC_FORMAT_MACROS */

#if !defined(GNU_SOURCES)
#  define GNU_SOURCES 1
#endif /* !GNU_SOURCES */

#include "tp_ext.h"
#include "tp_transcode.h"
#include "json_encoders.h"

#include <stdarg.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <math.h>

enum type {
    TYPE_MAP = 1,
    TYPE_ARRAY = 2,
    TYPE_KEY = 4
};

static inline void
say_error_(tp_transcode_t *t, int code, const char *e, size_t len)
{
    if (unlikely(t->errmsg != NULL))
        t->mf.free(t->mf.ctx, t->errmsg);
    t->errmsg = t->mf.alloc(t->mf.ctx, (len + 1) * sizeof(char));
    if (unlikely(t->errmsg != NULL)) {
        memcpy(t->errmsg, e, len);
        *(t->errmsg + len) = '\0';
    }
    t->errcode  = code;
}

#define say_error(ctx, c, e) \
    dd("line:%d, code:%d,  msg:%s\n", __LINE__, c, e); \
    say_error_((ctx)->tc, (c), (e), sizeof(e) - 1)

#define say_error_r(ctx, c, e) do { \
    say_error((ctx), (c), (e)); \
    return TP_TRANSCODE_ERROR; \
} while (0)

#define say_overflow_r_2(c) do { \
    say_error((c), -32603, "[BUG?] 'output' buffer overflow"); \
    return 0; \
} while (0)

#define say_wrong_params(ctx) \
            say_error((ctx), -32700, \
                  "'params' _must_ be array, 'params' _may_ be an empty array")

#define say_invalid_json(ctx) \
            say_error((ctx), -32700, "invalid json")

#define ALLOC(ctx_, size) \
    (ctx_)->tc->mf.alloc((ctx_)->tc->mf.ctx, (size))
#define REALLOC(ctx_, mem, size) \
    (ctx_)->tc->mf.realloc((ctx_)->tc->mf.ctx, (mem), (size))
#define FREE(ctx_, mem) \
    (ctx_)->tc->mf.free((ctx_)->tc->mf.ctx, (mem))

#if 0
# define dd(...) do { \
        fprintf(stderr, "tnt *** "); \
        fprintf(stderr, __VA_ARGS__); \
        fprintf(stderr, " at %s line %d.\n", __FILE__, __LINE__); \
      } while(0)
#else
# define dd(...)
#endif

/*
 * CODEC - YAJL_JSON_RPC
 */
#include <yajl/yajl_parse.h>
#include <yajl/yajl_gen.h>

enum { MAX_STACK_SIZE = 254 - 1 };
enum { MAX_BATCH_SIZE = 16384 };

enum stage {
    INIT        = 0,
    WAIT_NEXT   = 2,
    PARAMS      = 4,
    ID          = 8,
    METHOD      = 16
};

typedef struct {
    char *ptr;
    /**
     * The count should be more than uint16_t or
     * overflow can be happened like it was.
     *
     * Here is a issue with details
     *  https://github.com/tarantool/nginx_upstream_module/issues/84
     */
    uint32_t count;
    uint16_t type;
} stack_item_t;

typedef struct {
    yajl_handle hand;

    yajl_alloc_funcs *yaf;

    stack_item_t *stack;
    uint8_t size, allocated;

    char *b;
    size_t output_size;
    struct tp tp;

    enum stage stage;
    bool batch_mode_on;

    int been_stages;

    uint32_t id;

    tp_transcode_t *tc;

    /* True - read method from input json, False - method was set before
     */
    bool read_method;

    /* True - if yajl_json2tp_transcode called first time
     */
    bool transcode_first_enter;
} yajl_ctx_t;

static inline bool
stack_push(yajl_ctx_t *s, char *ptr, int mask)
{
    if (likely(s->size < MAX_STACK_SIZE)) {

        if (unlikely(s->allocated == s->size)) {
            s->allocated += 16;
            s->stack = REALLOC(s, s->stack,
                               sizeof(stack_item_t) * s->allocated);
            if (s->stack == NULL)
                return false;

            size_t i;
            for (i = s->size; i < s->allocated; ++i) {
                s->stack[i].ptr = 0;
                s->stack[i].count = 0;
                s->stack[i].type = 0;
            }
        }

        s->stack[s->size].ptr = ptr;
        s->stack[s->size].count = 0;
        s->stack[s->size].type = mask;

        ++s->size;

        return true;
    }

    return false;
}

static inline stack_item_t*
stack_top(yajl_ctx_t *s)
{
    if (likely(s->size > 0))
        return &s->stack[s->size - 1];
    return NULL;
}

static inline stack_item_t*
stack_pop(yajl_ctx_t *s)
{
    stack_item_t *ret = NULL;

    if (likely(s->size > 0)) {
        --s->size;
        ret = &s->stack[s->size];
    }

    return ret;
}

static inline void
stack_grow(yajl_ctx_t *s, int cond)
{
    stack_item_t *item = stack_top(s);
    if (likely(item && item->type & cond))
        ++item->count;
}
#define stack_grow_array(s) stack_grow((s), TYPE_ARRAY)
#define stack_grow_map(s) stack_grow((s), TYPE_MAP)

static inline bool
bind_data(yajl_ctx_t *s_ctx)
{
    tp_transcode_t *tc = s_ctx->tc;
    if (tc->data.pos && tc->data.len) {
        if (s_ctx->tp.e - s_ctx->tp.p < (ptrdiff_t)tc->data.len)
            return false;
        memcpy(s_ctx->tp.p, tc->data.pos, tc->data.len);
        tp_add(&s_ctx->tp, tc->data.len);
    }
    return true;
}

static int
yajl_null(void *ctx)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    dd("null\n");

    stack_grow_array(s_ctx);
    if (unlikely(!tp_encode_nil(&s_ctx->tp)))
        say_overflow_r_2(s_ctx);

    return 1;
}

static int
yajl_boolean(void * ctx, int v)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    dd("bool: %s\n", v ? "true" : "false");

    stack_grow_array(s_ctx);
    if (unlikely(!tp_encode_bool(&s_ctx->tp, v)))
        say_overflow_r_2(s_ctx);

    return 1;
}

static int
yajl_integer(void *ctx, long long v)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    if (likely(s_ctx->stage == PARAMS)) {

        dd("integer: %lld\n", v);

        stack_grow_array(s_ctx);

        char *r = NULL;
        if (v < 0)
            r = tp_encode_int(&s_ctx->tp, (int64_t)v);
        else
            r = tp_encode_uint(&s_ctx->tp, (uint64_t)v);

        if (unlikely(!r))
            say_overflow_r_2(s_ctx);

    } else if (s_ctx->stage == ID) {

        dd ("id: %lld\n", v);

        if (unlikely(v > UINT32_MAX)) {
            say_error(s_ctx, -32600, "'id' _must_ be less than UINT32_t");
            return 0;
        }

        tp_reqid(&s_ctx->tp, v);
        s_ctx->been_stages |= ID;
        s_ctx->stage = WAIT_NEXT;
    }

    return 1;
}

static int
yajl_double(void *ctx, double v)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    dd("double: %g\n", v);

    stack_grow_array(s_ctx);

    if (unlikely(!tp_encode_double(&s_ctx->tp, v)))
        say_overflow_r_2(s_ctx);

    return 1;
}


static int
yajl_string(void *ctx, const unsigned char * str, size_t len)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    if (likely(s_ctx->stage == PARAMS)) {

        dd("string: %.*s\n", (int)len, str);

        stack_grow_array(s_ctx);

        if (len > 0) {
            if (unlikely(!tp_encode_str(&s_ctx->tp, (const char *)str, len)))
                say_overflow_r_2(s_ctx);
        } else {
            if (unlikely(!tp_encode_str(&s_ctx->tp, "", 0)))
                say_overflow_r_2(s_ctx);
        }

    } else if (s_ctx->read_method && s_ctx->stage == METHOD) {

        dd("METHOD: '%.*s' END\n", (int)len, str);

        if (unlikely(!tp_call_wof_add_func(&s_ctx->tp,
                                           (const char *)str, len)))
        {
            say_overflow_r_2(s_ctx);
        }

        s_ctx->stage = WAIT_NEXT;
        s_ctx->been_stages |= METHOD;

    } else
        s_ctx->stage = WAIT_NEXT;

    return 1;
}

static int
yajl_map_key(void *ctx, const unsigned char * key, size_t len)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    if (unlikely(s_ctx->stage == INIT)) {

        dd("MESSAGE START\n");

        if (unlikely(s_ctx->tc->batch_size > MAX_BATCH_SIZE)) {

            /* TODO '16384' -> MAX_BATCH_SIZE
             * Is this okay?
             */
            say_error(s_ctx, -32600,
                     "too large batch, max allowed 16384 calls per request");
            return 0;
        }

        if (unlikely(!tp_call_wof(&s_ctx->tp)))
            say_overflow_r_2(s_ctx);

        /** Set the method to this transcoding
         */
        if (!s_ctx->read_method) {
            tp_transcode_t *tc = s_ctx->tc;
            if (unlikely(!tp_call_wof_add_func(&s_ctx->tp,
                                             tc->method, tc->method_len)))
                say_overflow_r_2(s_ctx);
        }

        s_ctx->stage = WAIT_NEXT;
        ++s_ctx->tc->batch_size;
    }

    if (likely(s_ctx->stage == PARAMS)) {

        dd("key: %.*s\n", (int)len, key);

        stack_grow_map(s_ctx);

        if (unlikely(!tp_encode_str(&s_ctx->tp, (char *)key, len)))
            say_overflow_r_2(s_ctx);

    } else if (s_ctx->stage == WAIT_NEXT) {
        /**
         * {"params": []}
         */
        if (len == sizeof("params") - 1
            && key[0] == 'p'
            && key[1] == 'a'
            && key[2] == 'r'
            && key[3] == 'a'
            && key[4] == 'm'
            && key[5] == 's')
        {
            dd("PARAMS STAGE\n");
            if (unlikely(!tp_call_wof_add_params(&s_ctx->tp)))
                say_overflow_r_2(s_ctx);
            s_ctx->stage = PARAMS;
        }
        else if (len == sizeof("id") - 1
            && key[0] == 'i'
            && key[1] == 'd')
        {
            dd("ID STAGE\n");
            s_ctx->stage = ID;
        }
        /* {"method": STR}*
         *
         */
        else if (s_ctx->read_method
                && len == sizeof("method") - 1
                && key[0] == 'm'
                && key[1] == 'e'
                && key[2] == 't'
                && key[3] == 'h'
                && key[4] == 'o'
                && key[5] == 'd')
        {
            dd("METHOD STAGE\n");
            s_ctx->stage = METHOD;
        }
        else
        {
            dd("SKIPING: %.*s\n", (int)len, key);
        }
    } else
        s_ctx->stage = WAIT_NEXT;

    return 1;
}

static int
yajl_start_map(void *ctx)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    stack_grow_array(s_ctx);

    bool r = stack_push(s_ctx, s_ctx->tp.p, TYPE_MAP);
    if (unlikely(!r)) {
        say_error(s_ctx, -32603, "[BUG?] 'stack' overflow");
        return 0;
    }

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    if (unlikely(s_ctx->tp.e < s_ctx->tp.p + 1 + sizeof(uint32_t)))
        say_overflow_r_2(s_ctx);

    tp_add(&s_ctx->tp, 1 + sizeof(uint32_t));

    return 1;
}


static int
yajl_end_map(void *ctx)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    stack_item_t *item = stack_pop(s_ctx);
    if (item != NULL && s_ctx->size == 0) {
        if (!(s_ctx->been_stages & PARAMS)) {
            dd("ADDING EMPTY PARAMS\n");

            if (unlikely(!tp_call_wof_add_params(&s_ctx->tp)))
                say_overflow_r_2(s_ctx);

            if (s_ctx->tc->data.pos && s_ctx->tc->data.len
                    /*has data to bind*/) {
                tp_encode_array(&s_ctx->tp, 1);
                if (unlikely(!bind_data(s_ctx)))
                    say_overflow_r_2(s_ctx);
            } else
                tp_encode_array(&s_ctx->tp, 0);
        }

        dd("WAIT NEXT BATCH\n");
        s_ctx->stage = INIT;
        s_ctx->been_stages = 0;
    }

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    if (likely(item != NULL)) {
        dd("map close, count %d '}'\n", (int)item->count);

	/*
	 * A map instead of an array as "params" value.
	 *
	 * {<...>, "params": {<...>}}
	 */
	if (unlikely(s_ctx->size == 1)) {
	        say_wrong_params(s_ctx);
		return 0;
	}

        *(item->ptr++) = 0xdf;
        mp_store_u32(item->ptr, item->count);
    } else {
        say_wrong_params(s_ctx);
        return 0;
    }

    return 1;
}


static int
yajl_start_array(void *ctx)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    /*
     * Don't store a stack item for 'batching' array. This way we
     * unify processing of both cases: when this array is present
     * and when it does not.
     *
     * 1. {"method": <...>, "params": <...>, "id": <...>, <...>}
     * 2. [
     *        {"method": <...>, "params": <...>, "id": <...>, <...>},
     *        {<...>}
     *    ]
     *
     * All other arrays and maps are tracked in the stack.
     */
    if (s_ctx->stage == INIT) {
        s_ctx->batch_mode_on = true;
        return 1;
    }

    dd("array open '['\n");
    stack_grow_array(s_ctx);

    bool push_ok = stack_push(s_ctx, s_ctx->tp.p, TYPE_ARRAY);
    if (unlikely(!push_ok)) {
        say_error(s_ctx, -32603, "[BUG?] 'stack' overflow");
        return 0;
    }

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    if (unlikely(s_ctx->tp.e < (s_ctx->tp.p + 1 + sizeof(uint32_t))))
        say_overflow_r_2(s_ctx);

    tp_add(&s_ctx->tp, 1 + sizeof(uint32_t));

    // Here is bind data
    // e.g. http request
    // [
    if (s_ctx->size == 2) {
        if (unlikely(!bind_data(s_ctx)))
            say_overflow_r_2(s_ctx);
    }
    // ]

    return 1;
}

static int
yajl_end_array(void *ctx)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    stack_item_t *item = stack_pop(s_ctx);

    if (unlikely(s_ctx->stage != PARAMS))
        return 1;

    if (likely(item != NULL)) {
        dd("array close, count %d ']'\n", item->count);

        size_t item_count = item->count;

	/*
	 * An end of "params" array.
	 *
	 * {<...>, "params": [<...>]}.
	 */
        if (unlikely(s_ctx->size == 1)) {
            dd("PARAMS END\n");
            s_ctx->stage = WAIT_NEXT;
            s_ctx->been_stages |= PARAMS;
            // Increase number of args for binded data [
            tp_transcode_t *tc = s_ctx->tc;
            if (tc->data.pos && tc->data.len)
              ++item_count;
            // ]
        }

        *(item->ptr++) = 0xdd;
        mp_store_u32(item->ptr, item_count);

    } else {
        say_wrong_params(s_ctx);
        return 0;
    }

    return 1;
}


static void yajl_json2tp_free(void *ctx);


static void *
yajl_json2tp_create(tp_transcode_t *tc, char *output, size_t output_size)
{
    static yajl_callbacks callbacks = {
        yajl_null,
        yajl_boolean,
        yajl_integer,
        yajl_double,
        NULL,
        yajl_string,
        yajl_start_map,
        yajl_map_key,
        yajl_end_map,
        yajl_start_array,
        yajl_end_array
    };

    yajl_ctx_t *ctx = tc->mf.alloc(tc->mf.ctx, sizeof(yajl_ctx_t));
    if (unlikely(!ctx))
        goto error_exit;

    memset(ctx, 0 , sizeof(yajl_ctx_t));

    ctx->stage = INIT;

    ctx->output_size = output_size;
    tp_init(&ctx->tp, (char *)output, output_size, NULL, NULL);

    ctx->size = 0;
    ctx->allocated = 16;
    ctx->stack = tc->mf.alloc(tc->mf.ctx, sizeof(stack_item_t) * 16);
    if (unlikely(!ctx->stack))
        goto error_exit;

    size_t i = 0;
    for (i = 0; i < ctx->allocated; ++i) {
        ctx->stack[i].ptr = NULL;
        ctx->stack[i].count = -1;
        ctx->stack[i].type = 0;
    }

    ctx->yaf = tc->mf.alloc(tc->mf.ctx, sizeof(yajl_alloc_funcs));
    if (unlikely(!ctx->yaf))
        goto error_exit;

    *ctx->yaf = (yajl_alloc_funcs) {
        tc->mf.alloc,
        tc->mf.realloc,
        tc->mf.free,
        tc->mf.ctx
    };

    ctx->hand = yajl_alloc(&callbacks, ctx->yaf, (void *)ctx);
    if (unlikely(!ctx->hand))
        goto error_exit;

    ctx->read_method = true;
    if (tc->method && tc->method_len)
        ctx->read_method = false;

    ctx->transcode_first_enter = false;

    ctx->tc = tc;

    return ctx;

error_exit:
    yajl_json2tp_free(ctx);
    return ctx->tc = NULL;
}


static void
yajl_json2tp_free(void *ctx)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;
    if (unlikely(!s_ctx))
        return;

    tp_transcode_t * tc = s_ctx->tc;

    if (likely(s_ctx->stack != NULL))
        FREE(s_ctx, s_ctx->stack);

    if (likely(s_ctx->yaf != NULL))
        FREE(s_ctx, s_ctx->yaf);

    if (likely(s_ctx->hand != NULL))
        yajl_free(s_ctx->hand);

    tc->mf.free(tc->mf.ctx, s_ctx);
}


static enum tt_result
yajl_json2tp_transcode(void *ctx, const char *input, size_t input_size)
{
#if !defined MIN
# define MIN(a, b) ((a) > (b) ? (b) : (a))
#endif

    yajl_ctx_t *s_ctx = (yajl_ctx_t *)ctx;

    /* Some versions of YAJL does not handle properly [] and {}.
     * So, for fixing this I use a bool flag and some extra checks.
     *
     * NOTE
     *    Check the 'len(buffer)' is wrong.
     *    We may have a very large buffer which passed to this function by
     *    1-byte.
     */
    if (unlikely(!s_ctx->transcode_first_enter)) {
        s_ctx->transcode_first_enter = true;
        if (unlikely(
            strncmp(input, "[]", sizeof("[]") - 1) == 0 ||
            strncmp(input, "{}", sizeof("{}") - 1) == 0))
        {
            say_wrong_params(s_ctx);
            return TP_TRANSCODE_ERROR;
        }
    }

    const unsigned char *input_ = (const unsigned char *)input;
    yajl_status stat = yajl_parse(s_ctx->hand, input_, input_size);
    if (unlikely(stat != yajl_status_ok)) {

        if (s_ctx->tc->errmsg == NULL) {

            stat = yajl_complete_parse(s_ctx->hand);
            unsigned char *err = yajl_get_error(s_ctx->hand, 0,
                                                input_, input_size);
            const int l = strlen((char *) err) - 1 /* skip \n */;
            if (l > 0) {
                s_ctx->tc->errmsg = ALLOC(s_ctx, l);
                if (likely(s_ctx->tc->errmsg != NULL))
                    say_error_(s_ctx->tc, 0, (char *) err, l);
            }
            yajl_free_error(s_ctx->hand, err);
            s_ctx->tc->errcode = -32700;
        }

        return TP_TRANSCODE_ERROR;
    }

    return TP_TRANSCODE_OK;

#undef MIN
}

static enum tt_result
yajl_json2tp_complete(void *ctx, size_t *complete_msg_size)
{
    yajl_ctx_t *s_ctx = (yajl_ctx_t *) ctx;

    const yajl_status stat = yajl_complete_parse(s_ctx->hand);

    /* OK */
    if (likely(stat == yajl_status_ok)) {
        *complete_msg_size = tp_used(&s_ctx->tp);
        return TP_TRANSCODE_OK;
    }

    /* An error w/o message */
    if (s_ctx->tc->errmsg == NULL) {
        say_invalid_json(s_ctx);
    }

    /* ? */
    return TP_TRANSCODE_ERROR;
}

/**
 * CODEC - Tarantool message to JSON RPC
 */

typedef struct tp2json {

    struct tpresponse r;

    char *output;
    char *pos;
    char *end;

    bool first_entry;

    tp_transcode_t *tc;

    int state;

    /* Encode tarantool message w/o protocol.message
     * i.e. with protocol: {id:, result:TNT_RESULT, ...}, w/o TNT_RESULT
     */
    bool pure_result;

    size_t multireturn_skip_count;
    size_t multireturn_skiped;

} tp2json_t;

static inline int
code_conv(int code)
{
    switch (code) {
    case 0:
        break;
    case 32801:
        code = -32601;
        break;
    default:
        if (code > 0)
          code *= -1;
        break;
    }

    return code;
}

static void*
tp2json_create(tp_transcode_t *tc, char *output, size_t output_size)
{
    tp2json_t *ctx = tc->mf.alloc(tc->mf.ctx, sizeof(tp2json_t));
    if (unlikely(!ctx))
        return NULL;

    memset(ctx, 0, sizeof(tp2json_t));

    /* By memset
        ctx->pure_result = false;
    */

    ctx->pos = ctx->output = output;
    ctx->end = output + output_size;
    ctx->tc = tc;
    ctx->first_entry = true;

    return ctx;
}

static void
tp2json_free(void *ctx_)
{
    if (unlikely(!ctx_))
        return;
    tp2json_t *ctx = ctx_;
    tp_transcode_t * tc = ctx->tc;
    tc->mf.free(tc->mf.ctx, ctx);
}

/*
 * output_full tells the caller that the reply did not fit, as opposed to
 * a reply that is broken, so that it can try again with more room.
 */
#define OOM_TP2JSON do { \
    ctx->tc->output_full = 1; \
    say_error_r(ctx, -32603,  "json formatter: not enoght memory"); \
} while (0)

#define APPEND_STR(str) do { \
        if (unlikely(!append_str(&ctx->pos, &len, str, sizeof(str) - 1))) \
            OOM_TP2JSON; \
    } while (0)

#define APPEND_CH(ch) do { \
        if (unlikely(!append_ch(&ctx->pos, &len, ch))) \
            OOM_TP2JSON; \
    } while (0)

/*
 * Print into the output and advance only past what fitted.  A plain
 * "pos += snprintf(...)" advances by what the text would have needed, so
 * a value that did not fit left pos behind the end of the buffer.
 */
static bool
tp2json_printf(tp2json_t *ctx, const char *fmt, ...)
{
    va_list ap;
    int n;
    size_t room = ctx->end - ctx->pos;

    va_start(ap, fmt);
    n = vsnprintf(ctx->pos, room, fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t) n >= room)
        return false;

    ctx->pos += n;
    return true;
}

/*
 * A double in the shortest form that reads back as the same value.  "%f"
 * gave six decimals whatever the value, so 0.1234567 came back as
 * 0.123457 and 1e300 as a 301-digit number, printed past the end of
 * the output buffer, see tp2json_printf().  A float is held to the
 * precision it has, so 0.1f is 0.1 and not 0.100000001490116.
 */
static bool
tp2json_double(tp2json_t *ctx, double v, bool single)
{
    char buf[32];
    int prec, last;

    /*
     * JSON has no infinity and no NaN, and "%g" writes inf and nan, which
     * no JSON parser takes.  They are written as null, the way
     * JSON.stringify() does: the reply stays valid and keeps its shape,
     * where an error would throw the whole result away for one number.
     */
    if (!isfinite(v))
        return tp2json_printf(ctx, "null");

    prec = single ? 6 : 15;
    last = single ? 9 : 17;

    for ( ;; ) {
        snprintf(buf, sizeof(buf), "%.*g", prec, v);
        if (prec == last)
            break;
        if (single ? strtof(buf, NULL) == (float) v : strtod(buf, NULL) == v)
            break;
        ++prec;
    }

    return tp2json_printf(ctx, "%s", buf);
}

/*
 * Tarantool's msgpack extensions, numbered as in its
 * mp_extension_types.h.  Only the first two have a form here.
 */
enum {
    TNT_MP_DECIMAL = 1,
    TNT_MP_UUID = 2,
    TNT_MP_ERROR = 3,
    TNT_MP_DATETIME = 4,
    TNT_MP_INTERVAL = 6
};

/* The header of an ext value: its type and where its data is. */
static bool
tp2json_ext(const char **p, const char *end, int8_t *type,
            const char **data, uint32_t *len)
{
    const char *q = *p;
    uint32_t n;

    if (q >= end)
        return false;

    switch ((uint8_t) *q++) {
    case 0xd4: n = 1; break;
    case 0xd5: n = 2; break;
    case 0xd6: n = 4; break;
    case 0xd7: n = 8; break;
    case 0xd8: n = 16; break;
    case 0xc7:
        if (end - q < 1)
            return false;
        n = mp_load_u8(&q);
        break;
    case 0xc8:
        if (end - q < 2)
            return false;
        n = mp_load_u16(&q);
        break;
    case 0xc9:
        if (end - q < 4)
            return false;
        n = mp_load_u32(&q);
        break;
    default:
        return false;
    }

    if (end - q < 1 || (uint32_t) (end - q - 1) < n)
        return false;

    *type = (int8_t) *q++;
    *data = q;
    *len = n;
    *p = q + n;
    return true;
}

/*
 * A decimal as the text Tarantool itself gives it, tostring() and
 * json.encode() alike: the scale as a msgpack integer, then packed BCD
 * with the sign in the last nibble, written the way decNumber writes a
 * number, plain while the exponent is not positive and the adjusted
 * exponent not below -6, else with an exponent: -1.50, 0.000001, 1E-7,
 * 1.2345E+20.
 */
static bool
tp2json_decimal(tp2json_t *ctx, const char *d, uint32_t n)
{
    char digits[80], text[128];
    const char *e = d + n, *q = d;
    const char *dig;
    int64_t scale, exponent, adjusted;
    int ndig = 0, nibbles, i, pos;
    bool negative;
    uint8_t sign;
    char *t = text;

    if (mp_check(&q, e) != 0)
        return false;

    q = d;
    if (mp_typeof(*q) == MP_UINT) {
        uint64_t u = mp_decode_uint(&q);
        if (u > 1000)
            return false;
        scale = (int64_t) u;
    } else if (mp_typeof(*q) == MP_INT) {
        scale = mp_decode_int(&q);
        if (scale < -1000)
            return false;
    } else {
        return false;
    }

    nibbles = 2 * (int) (e - q);
    if (nibbles < 2 || nibbles - 1 > (int) sizeof(digits))
        return false;

    for (i = 0; i < nibbles - 1; i++) {
        uint8_t b = (uint8_t) q[i / 2];
        uint8_t v = (i % 2) ? (b & 0x0f) : (b >> 4);
        if (v > 9)
            return false;
        digits[ndig++] = '0' + v;
    }

    sign = (uint8_t) q[(nibbles - 1) / 2] & 0x0f;
    if (sign < 0x0a)
        return false;
    negative = sign == 0x0b || sign == 0x0d;

    dig = digits;
    while (ndig > 1 && *dig == '0') {
        ++dig;
        --ndig;
    }

    exponent = -scale;
    adjusted = exponent + ndig - 1;

    if (negative)
        *t++ = '-';

    if (exponent <= 0 && adjusted >= -6) {
        pos = ndig + (int) exponent;
        if (exponent == 0) {
            memcpy(t, dig, ndig);
            t += ndig;
        } else if (pos > 0) {
            memcpy(t, dig, pos);
            t += pos;
            *t++ = '.';
            memcpy(t, dig + pos, ndig - pos);
            t += ndig - pos;
        } else {
            *t++ = '0';
            *t++ = '.';
            for (i = 0; i < -pos; i++)
                *t++ = '0';
            memcpy(t, dig, ndig);
            t += ndig;
        }
        *t = '\0';
    } else {
        *t++ = dig[0];
        if (ndig > 1) {
            *t++ = '.';
            memcpy(t, dig + 1, ndig - 1);
            t += ndig - 1;
        }
        snprintf(t, text + sizeof(text) - t, "E%c%lld",
                 adjusted < 0 ? '-' : '+',
                 (long long) (adjusted < 0 ? -adjusted : adjusted));
    }

    return tp2json_printf(ctx, "\"%s\"", text);
}

static bool
tp2json_uuid(tp2json_t *ctx, const char *d, uint32_t n)
{
    const unsigned char *u = (const unsigned char *) d;

    if (n != 16)
        return false;

    return tp2json_printf(ctx,
        "\"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
        "%02x%02x%02x%02x%02x%02x\"",
        u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
        u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static enum tt_result
tp2json_transcode_internal(tp2json_t *ctx, const char **beg, const char *end)
{
    enum tt_result rc;
    const char *p = *beg;
    size_t len = ctx->end - ctx->pos;
    enum mp_type type;
    int saved_state;
    bool quote;

    if (p == end)
        return TP_TRANSCODE_OK;

    if (unlikely(ctx->pos == ctx->end))
        OOM_TP2JSON;

    type = mp_typeof(*p);

    /*
     * A JSON key is a string, a msgpack key can be anything.  A number,
     * a boolean or nil as a key is written as a string of what it would
     * be as a value: {[5] = 'x', [true] = 'y'} becomes {"5":"x",
     * "true":"y"}.  Only integers were, and only as long as no map had
     * been nested before them, because the end of a nested map cleared
     * the state of the one around it: {a = {b = 1}, [5] = 'x'} came out
     * as {"a":{"b":1},5:"x"}.  An array or a map as a key has no such
     * form and is refused.
     */
    quote = false;
    if (ctx->state & TYPE_KEY) {
        switch (type) {
        case MP_ARRAY:
        case MP_MAP:
            say_error_r(ctx, -32603,
                    "json formatter: a map key that is an array or a map "
                    "has no JSON form");
            break;
        case MP_NIL:
        case MP_UINT:
        case MP_INT:
        case MP_BOOL:
        case MP_FLOAT:
        case MP_DOUBLE:
            quote = true;
            APPEND_CH('"');
            break;
        default:
            break;
        }
    }

    switch (type) {
    case MP_NIL:
        APPEND_STR("null");
        mp_next(beg);
        break;
    case MP_UINT:
        if (!tp2json_printf(ctx, "%" PRIu64, mp_decode_uint(beg)))
            OOM_TP2JSON;
        break;
    case MP_INT:
        if (!tp2json_printf(ctx, "%" PRId64, mp_decode_int(beg)))
            OOM_TP2JSON;
        break;
    case MP_STR:
    {
        uint32_t str_len = 0;
        const char *str = mp_decode_str(beg, &str_len);
        const char *emsg = json_encode_string_ns(&ctx->pos, len, str, str_len);
        if (emsg) {
            ctx->tc->output_full = 1;
            say_error_(ctx->tc, -32603, emsg, strlen(emsg));
            return TP_TRANSCODE_ERROR;
        }
        break;
    }
    case MP_BIN:
    {
        uint32_t bin_len = 0;
        const char *bin = mp_decode_bin(beg, &bin_len);
        const char *emsg = json_encode_string_ns(&ctx->pos, len, bin, bin_len);
        if (emsg) {
            ctx->tc->output_full = 1;
            say_error_(ctx->tc, -32603, emsg, strlen(emsg));
            return TP_TRANSCODE_ERROR;
        }
        break;
    }
    case MP_ARRAY:
    {
        const uint32_t size = mp_decode_array(beg);

        if (ctx->multireturn_skiped > 0) {

            --ctx->multireturn_skiped;
             rc = tp2json_transcode_internal(ctx, beg, end);
             if (rc != TP_TRANSCODE_OK)
                 return rc;

        } else {

            if (unlikely(len < size + 2 /*,[]*/))
                OOM_TP2JSON;

            saved_state = ctx->state;
            ctx->state = TYPE_ARRAY;

            APPEND_CH('[');
            uint32_t i = 0;
            for (i = 0; i < size; i++) {
                if (i)
                    APPEND_CH(',');
                rc = tp2json_transcode_internal(ctx, beg, end);
                if (rc != TP_TRANSCODE_OK)
                    return rc;
                /*
                 * The element moved ctx->pos on, so what is left is
                 * counted again.  Kept from before the element, len
                 * let the next ',' or the ']' be written past the end
                 * of the buffer, and from there on every element was.
                 */
                len = ctx->end - ctx->pos;
            }
            APPEND_CH(']');

            ctx->state = saved_state;
        }
        break;
    }
    case MP_MAP:
    {
        const uint32_t size = mp_decode_map(beg);

        if (unlikely(len < size + 2/*,{}*/))
            OOM_TP2JSON;

        saved_state = ctx->state;

        APPEND_CH('{');
        uint32_t i = 0;
        for (i = 0; i < size; i++) {

            if (i)
                APPEND_CH(',');

            ctx->state = TYPE_MAP | TYPE_KEY;
            rc = tp2json_transcode_internal(ctx, beg, end);
            if (rc != TP_TRANSCODE_OK)
                return rc;
            len = ctx->end - ctx->pos;

            ctx->state = TYPE_MAP;

            APPEND_CH(':');
            rc = tp2json_transcode_internal(ctx, beg, end);
            if (rc != TP_TRANSCODE_OK)
                return rc;
            len = ctx->end - ctx->pos;
        }
        APPEND_CH('}');

        ctx->state = saved_state;

        break;
    }
    case MP_BOOL:
        if (mp_decode_bool(beg)) {
            APPEND_STR("true");
        } else {
            APPEND_STR("false");
        }
        break;
    case MP_FLOAT:
        if (!tp2json_double(ctx, mp_decode_float(beg), true))
            OOM_TP2JSON;
        break;
    case MP_DOUBLE:
        if (!tp2json_double(ctx, mp_decode_double(beg), false))
            OOM_TP2JSON;
        break;
    case MP_EXT:
    {
        /*
         * An ext value used to be stepped over without a word, so
         * [1, decimal, uuid, 2] came out as [1,,,2].  Decimal and uuid
         * are written as strings, the text Tarantool's own json.encode()
         * gives them.  The rest have forms of their own that are not
         * rebuilt here, and are refused with their name.
         */
        int8_t ext_type;
        const char *ext;
        uint32_t ext_len;
        char why[128];
        const char *name;

        if (!tp2json_ext(beg, end, &ext_type, &ext, &ext_len))
            say_error_r(ctx, -32603, "json formatter: a broken ext value");

        if (ext_type == TNT_MP_DECIMAL || ext_type == TNT_MP_UUID) {
            if (ctx->end - ctx->pos < 128)
                OOM_TP2JSON;
            if (!(ext_type == TNT_MP_DECIMAL
                  ? tp2json_decimal(ctx, ext, ext_len)
                  : tp2json_uuid(ctx, ext, ext_len)))
            {
                say_error_r(ctx, -32603, "json formatter: a broken ext value");
            }
            break;
        }

        switch (ext_type) {
        case TNT_MP_ERROR:    name = "an error object"; break;
        case TNT_MP_DATETIME: name = "a datetime"; break;
        case TNT_MP_INTERVAL: name = "an interval"; break;
        default:              name = NULL; break;
        }

        if (name != NULL) {
            snprintf(why, sizeof(why), "json formatter: %s has no JSON "
                     "form here, convert it in the function", name);
        } else {
            snprintf(why, sizeof(why), "json formatter: msgpack ext type %d "
                     "has no JSON form here", (int) ext_type);
        }
        say_error_(ctx->tc, -32603, why, strlen(why));
        return TP_TRANSCODE_ERROR;
    }
    default:
        mp_next(beg);
        break;
    }

    if (quote) {
        len = ctx->end - ctx->pos;
        APPEND_CH('"');
    }

    return TP_TRANSCODE_OK;

#undef PUT_CHAR
}

static enum tt_result
tp_reply2json_transcode(void *ctx_, const char *in, size_t in_size)
{
    tp2json_t *ctx = ctx_;
    enum tt_result rc = TP_TRANSCODE_OK;

    if (ctx->first_entry) {

        if (tp_reply(&ctx->r, in, in_size) <= 0) {
            say_error(ctx, -32603, "[BUG!] tp_reply() failed");
            goto error_exit;
        }

        ctx->first_entry = false;
        ctx->multireturn_skiped = ctx->multireturn_skip_count;
    }

    if (ctx->r.error) {

        /*
         * The message is Tarantool's text and goes out as a JSON string
         * like every other one.  It used to be printed in between two
         * quotes as it was, and Tarantool's own messages quote names,
         * as in: Duplicate key exists in unique index "primary" in space
         * "users".  So the reply was not JSON.
         */
        const char *emsg;

        if (!tp2json_printf(ctx, "{\"id\":%zu,\"error\":{\"message\":",
                            (size_t) tp_getreqid(&ctx->r)))
        {
            OOM_TP2JSON;
        }

        emsg = json_encode_string_ns(&ctx->pos, ctx->end - ctx->pos,
                                     ctx->r.error,
                                     ctx->r.error_end - ctx->r.error);
        if (emsg) {
            ctx->tc->output_full = 1;
            say_error_(ctx->tc, -32603, emsg, strlen(emsg));
            goto error_exit;
        }

        if (!tp2json_printf(ctx, ",\"code\":%d}", code_conv(ctx->r.code)))
            OOM_TP2JSON;

        rc = TP_TNT_ERROR;

    } else {

        if (!ctx->pure_result
            && !tp2json_printf(ctx, "{\"id\":%zu,\"result\":",
                               (size_t) tp_getreqid(&ctx->r)))
        {
            OOM_TP2JSON;
        }


        const char *it = ctx->r.data;
        rc = tp2json_transcode_internal(ctx, &it, ctx->r.data_end);
        if (unlikely(rc == TP_TRANSCODE_ERROR)) {

            const char *emsg, *why;

            if (ctx->tc->output_full)
                goto error_exit;

            /*
             * A result that has no JSON form.  The status line has gone
             * out by now, so the client learns it here, from a JSON-RPC
             * error in the place of this reply, the way it learns of an
             * error in Tarantool.  It used to be a "[BUG]" in the log
             * and a connection closed in the middle of the response.
             */
            why = ctx->tc->errmsg ? ctx->tc->errmsg : "json formatter: failed";

            ctx->pos = ctx->output;

            if (!tp2json_printf(ctx, "{\"id\":%zu,\"error\":{\"message\":",
                                (size_t) tp_getreqid(&ctx->r)))
            {
                OOM_TP2JSON;
            }

            emsg = json_encode_string_ns(&ctx->pos, ctx->end - ctx->pos,
                                         why, strlen(why));
            if (emsg) {
                ctx->tc->output_full = 1;
                goto error_exit;
            }

            if (!tp2json_printf(ctx, ",\"code\":%d}}", ctx->tc->errcode))
                OOM_TP2JSON;

            return TP_TNT_ERROR;
        }

    }

    if (!ctx->pure_result ||
        /* NOTE https://github.com/tarantool/nginx_upstream_module/issues/44
         */
        ctx->r.error)
    {
        if (unlikely(ctx->pos == ctx->end))
            OOM_TP2JSON;
        *ctx->pos = '}';
        ++ctx->pos;
    }

    return rc;

error_exit:
    ctx->pos = ctx->output;
    return rc;
}

static enum tt_result
tp2json_transcode(void *ctx_, const char *in, size_t in_size)
{
    tp2json_t *ctx = ctx_;

    const char *it = in, *end = in + in_size;

    /* TODO
     * I have to add tarantool message check like tp_reply does
     */

    /* Message len */
    enum tt_result rc = tp2json_transcode_internal(ctx, &it, end);
    if (unlikely(rc == TP_TRANSCODE_ERROR))
        goto error_exit;

    /* Header */
    rc = tp2json_transcode_internal(ctx, &it, end);
    if (unlikely(rc == TP_TRANSCODE_ERROR))
        goto error_exit;

    /* Body */
    rc = tp2json_transcode_internal(ctx, &it, end);
    if (unlikely(rc == TP_TRANSCODE_ERROR))
        goto error_exit;

    return TP_TRANSCODE_OK;

error_exit:
    ctx->tc->errcode = -32700;
    ctx->pos = ctx->output;
    return TP_TRANSCODE_ERROR;
}

static enum tt_result
tp2json_complete(void *ctx_, size_t *complete_msg_size)
{
    tp2json_t *ctx = ctx_;

    if (unlikely(ctx->pos == ctx->output)) {
        *complete_msg_size = 0;
        return TP_TRANSCODE_ERROR;
    }
    *complete_msg_size = ctx->pos - ctx->output;
    return TP_TRANSCODE_OK;
}

/**
 * List of codecs
 */
#define CODEC(create_, transcode_, complete_, free_) \
    (tp_codec_t) { \
        .create = (create_), \
        .transcode = (transcode_), \
        .complete = (complete_), \
        .free = (free_) \
}

tp_codec_t codecs[TP_CODEC_MAX] = {

    CODEC(&yajl_json2tp_create,
            &yajl_json2tp_transcode,
            &yajl_json2tp_complete,
            &yajl_json2tp_free),

    CODEC(&tp2json_create,
            &tp_reply2json_transcode,
            &tp2json_complete,
            &tp2json_free),

    CODEC(&tp2json_create,
            &tp2json_transcode,
            &tp2json_complete,
            &tp2json_free),

};
#undef CODEC

/*
 * Public API
 */

static void *
def_alloc(void *ctx, size_t s)
{
    (void) ctx;
    return malloc(s);
}

static void *
def_realloc(void *ctx, void *m, size_t s)
{
    (void) ctx;
    return realloc(m, s);
}

static void
def_free(void *ctx, void *m)
{
    (void) ctx;
    if (m)
        free(m);
}

enum tt_result
tp_transcode_init(tp_transcode_t *t, const tp_transcode_init_args_t *args)
{
    memset(t, 0, sizeof(tp_transcode_t));

    if (unlikely(args->codec == TP_CODEC_MAX))
        return TP_TRANSCODE_ERROR;

    t->codec = codecs[args->codec];
    if (unlikely(!t->codec.create))
        return TP_TRANSCODE_ERROR;

    t->mf.alloc = &def_alloc;
    t->mf.realloc = &def_realloc;
    t->mf.free = &def_free;
    if (likely(args->mf != NULL))
        t->mf = *args->mf;

    t->method = args->method;
    t->method_len = args->method_len;

    t->codec.ctx = t->codec.create(t, args->output, args->output_size);
    if (unlikely(!t->codec.ctx))
        return TP_TRANSCODE_ERROR;

    t->errcode = -32700;

    return TP_TRANSCODE_OK;
}

void
tp_transcode_free(tp_transcode_t *t)
{
    assert(t);
    assert(t->codec.ctx);

    if (unlikely(t->errmsg != NULL)) {
        t->mf.free(t->mf.ctx, t->errmsg);
        t->errmsg = NULL;
    }

    t->codec.free(t->codec.ctx);
    t->codec.ctx = NULL;

    t->method = NULL;
    t->method_len = 0;
}

enum tt_result
tp_transcode_complete(tp_transcode_t *t, size_t *complete_msg_size)
{
    assert(t);
    assert(t->codec.ctx);
    *complete_msg_size = 0;
    return t->codec.complete(t->codec.ctx, complete_msg_size);
}

enum tt_result
tp_transcode(tp_transcode_t *t, const char *b, size_t s)
{
    assert(t);
    assert(t->codec.ctx);
    return t->codec.transcode(t->codec.ctx, b, s);
}

void
tp_transcode_bind_data(tp_transcode_t *t,
                       const char *data_beg,
                       const char *data_end)
{
    assert(t);
    t->data.pos = data_beg;
    t->data.end = data_end;
    t->data.len = data_end - data_beg;
}

void
tp_reply_to_json_set_options(tp_transcode_t *t,
                             bool pure_result,
                             size_t multireturn_skip_count)
{
    assert(t);
    assert(t->codec.ctx);
    tp2json_t *ctx = t->codec.ctx;
    ctx->pure_result = pure_result;
    ctx->multireturn_skip_count = multireturn_skip_count;
}

bool
tp_dump(char *output, size_t output_size,
        const char *input, size_t input_size)
{
  tp_transcode_t t;
  tp_transcode_init_args_t args = {
        .output = output, .output_size = output_size,
        .method = NULL, .method_len = 0,
        .codec = TP_TO_JSON, .mf = NULL };

  if (tp_transcode_init(&t, &args) == TP_TRANSCODE_ERROR)
    return false;

  if (tp_transcode(&t, input, input_size) == TP_TRANSCODE_ERROR) {
    tp_transcode_free(&t);
    return false;
  }

  size_t complete_msg_size = 0;
  tp_transcode_complete(&t, &complete_msg_size);
  output[complete_msg_size] = '0';

  tp_transcode_free(&t);

  return complete_msg_size > 0;
}

ssize_t
tp_read_payload(const char * const buf, const char * const end)
{
    const size_t size = end - buf;
    if (size == 0 || size < 4)
        return -1;
    const char *p = buf, *test = buf;
    if (mp_check(&test, buf + size))
        return -1;
    if (mp_typeof(*p) != MP_UINT)
        return -1;
    return mp_decode_uint(&p) + 5;
}

