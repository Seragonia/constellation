/* Helpers for the builtin library tests: calls by registry name, and values rendered as openCypher literals. */
#ifndef CN_FN_TEST_H
#define CN_FN_TEST_H

#include "exec/exec_test.h"

#include <math.h>
#include <stdio.h>

static struct exec_test fixture;

/* A registry row of lang (1 openCypher) by name and argument count, or nullptr. */
static inline const struct func_entry *fn_find(uint32_t lang, const char *name, uint32_t argc)
{
    const struct func_entry *entry = nullptr;
    cn_slice key = {(const uint8_t *)name, strlen(name)};
    return exec_func_find(fixture.ctx.funcs, lang, key, argc, &entry) == CN_OK ? entry : nullptr;
}

/* Library code runs inside an expression evaluation, where results take their bytes: a host function the test
 * registers runs the body, and a result's bytes are copied out so they outlive the evaluation. */
typedef cn_status fn_body(const void *arg, val_ref *out);

static struct {
    fn_body *body;
    const void *arg;
    uint32_t id; /* the host function's id plus one, 0 until registered */
    bool active;
    uint32_t used;
    uint8_t kept[1u << 16];
} fn_eval;

static inline cn_status fn_hook(struct exec_ctx *, const val_ref *, uint32_t, val_ref *out)
{
    return fn_eval.body(fn_eval.arg, out);
}

static inline cn_status fn_in_eval(fn_body *body, const void *arg, val_ref *out)
{
    if (fn_eval.active) return body(arg, out);
    if (fn_eval.id == 0) {
        // NOLINTNEXTLINE(performance-no-int-to-ptr): the test registers into its own table
        struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
        struct func_entry hook = {.name = "fn_test_hook",
                                  .impl = (const void *)(uintptr_t)fn_hook,
                                  .name_len = 12,
                                  .langs = 1u << 1,
                                  .kind = FUNC_SCALAR};
        const struct func_entry *found = nullptr;
        CN_TRY(exec_func_register(funcs, &hook));
        CN_TRY(exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)hook.name, hook.name_len}, 0, &found));
        fn_eval.id = exec_func_id(funcs, found) + 1;
    }
    plan_ref call = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, fn_eval.id - 1, 0, 0);
    struct exec_expr compiled;
    CN_TRY(exec_expr_open(&compiled, &fixture.ctx, call));
    fn_eval.body = body;
    fn_eval.arg = arg;
    fn_eval.active = true;
    cn_status status = exec_expr_eval(&compiled, nullptr, 0, out);
    fn_eval.active = false;
    if (status == CN_OK && out->tag != FMT_TAG_LOB_REF && exec_tag_body(out->tag) == EXEC_BODY_BYTES &&
        out->u.s.len > 0) {
        if (out->u.s.len > sizeof fn_eval.kept - fn_eval.used) fn_eval.used = 0;
        memcpy(fn_eval.kept + fn_eval.used, out->u.s.ptr, out->u.s.len);
        out->u.s.ptr = fn_eval.kept + fn_eval.used;
        fn_eval.used += (uint32_t)out->u.s.len;
    }
    exec_expr_close(&compiled);
    return status;
}

struct fn_call_args {
    const struct func_entry *entry;
    const val_ref *args;
    uint32_t n;
};

static inline cn_status fn_call_body(const void *arg, val_ref *out)
{
    const struct fn_call_args *call = arg;
    // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the function pointer
    return ((exec_func_fn *)(uintptr_t)call->entry->impl)(&fixture.ctx, call->args, call->n, out);
}

/* Calls a scalar of lang as the expression evaluator does, null in, null out included. */
static inline cn_status fn_call_in(uint32_t lang, const char *name, const val_ref *args, uint32_t n, val_ref *out)
{
    struct fn_call_args call = {fn_find(lang, name, n), args, n};
    if (call.entry == nullptr || call.entry->kind != FUNC_SCALAR) return CN_ERR_NOT_FOUND;
    if (call.entry->flags & FUNC_NULL_IN_NULL_OUT)
        for (uint32_t i = 0; i < n; i++)
            if (args[i].tag == FMT_TAG_NULL) {
                *out = (val_ref){.tag = FMT_TAG_NULL};
                return CN_OK;
            }
    return fn_in_eval(fn_call_body, &call, out);
}

static inline cn_status fn_call(const char *name, const val_ref *args, uint32_t n, val_ref *out)
{
    return fn_call_in(1, name, args, n, out);
}

static inline val_ref fn_s(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
}

static inline val_ref fn_i(int64_t value)
{
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = value};
}

static inline val_ref fn_f(double value)
{
    return (val_ref){.tag = FMT_TAG_FLOAT, .u.f = value};
}

struct fn_render {
    struct val_sink base;
    char *text;
    size_t len, cap;
};

static inline cn_status fn_render_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct fn_render *render = (struct fn_render *)(void *)sink;
    for (uint32_t i = 0; i < n; i++)
        if (render->len + 1 < render->cap) render->text[render->len++] = (char)bytes[i];
    render->text[render->len] = 0;
    return CN_OK;
}

static inline val_ref fn_dec(const char *text)
{
    static uint8_t slots[4][64];
    static uint32_t next;
    uint8_t *bytes = slots[next++ % 4];
    const cn_slice slice = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&slice);
    /* the render sink keeps the encoding's bytes as they come */
    struct fn_render render = {{fn_render_write}, (char *)bytes, 0, 64};
    val_ref out = {.tag = FMT_TAG_NULL};
    if (val_dec_parse(&src, &render.base) != CN_OK) return out;
    base_cursor cur = {bytes, bytes + render.len};
    return val_decode(&cur, &out) ? out : (val_ref){.tag = FMT_TAG_NULL};
}

static inline void fn_put(struct fn_render *render, const char *text)
{
    (void)fn_render_write(&render->base, (const uint8_t *)text, (uint32_t)strlen(text));
}

/* value as a literal: lists [a, b], maps {k: v}, strings quoted, large strings as <N bytes>. */
static inline cn_status fn_render_value(struct fn_render *render, const val_ref *value)
{
    char small[64];
    uint8_t tag = fn_tag(value);
    if (value->tag == FMT_TAG_LOB_REF && (tag == FMT_TAG_STRING)) {
        struct fn_text text;
        CN_TRY(fn_text_open(&text, &fixture.ctx, value));
        (void)snprintf(small, sizeof small, "<%llu bytes>", (unsigned long long)text.len);
        fn_put(render, small);
        return CN_OK;
    }
    if (tag == FMT_TAG_LIST || tag == FMT_TAG_SET || tag == FMT_TAG_MAP) {
        struct fn_iter iter;
        val_ref key, item;
        cn_status status = fn_iter_open(&iter, &fixture.ctx, value);
        fn_put(render, tag == FMT_TAG_MAP ? "{" : "[");
        for (uint32_t i = 0; status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK; i++) {
            if (i > 0) fn_put(render, ", ");
            if (tag == FMT_TAG_MAP) {
                (void)fn_render_write(&render->base, key.u.s.ptr, (uint32_t)key.u.s.len);
                fn_put(render, ": ");
            }
            status = fn_render_value(render, &item);
        }
        fn_iter_close(&iter);
        fn_put(render, tag == FMT_TAG_MAP ? "}" : "]");
        return status == CN_EOF ? CN_OK : status;
    }
    if (value->tag == FMT_TAG_UNBOUND) {
        fn_put(render, "error");
        return CN_OK;
    }
    if (value->tag == FMT_TAG_IRI) {
        fn_put(render, "<");
        (void)fn_render_write(&render->base, value->u.s.ptr, (uint32_t)value->u.s.len);
        fn_put(render, ">");
        return CN_OK;
    }
    if (value->tag == FMT_TAG_RDF_LITERAL) {
        base_cursor cur = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        uint64_t len = 0, datatype = 0;
        if (!base_rd_leb128(&cur, &len)) return CN_ERR_CORRUPT_TEMP;
        fn_put(render, "'");
        (void)fn_render_write(&render->base, cur.p, (uint32_t)len);
        fn_put(render, "'@");
        cur.p += len;
        if (!base_rd_u64le(&cur, &datatype) || !base_rd_leb128(&cur, &len)) return CN_ERR_CORRUPT_TEMP;
        (void)fn_render_write(&render->base, cur.p, (uint32_t)len);
        return CN_OK;
    }
    if (tag == FMT_TAG_STRING) {
        fn_put(render, "'");
        (void)fn_render_write(&render->base, value->u.s.ptr, (uint32_t)value->u.s.len);
        fn_put(render, "'");
        return CN_OK;
    }
    if (tag == FMT_TAG_NODE || tag == FMT_TAG_RELATIONSHIP) {
        (void)snprintf(small, sizeof small, "%s%llu", tag == FMT_TAG_NODE ? "n" : "r",
                       (unsigned long long)exec_u64_at(value->u.raw, tag == FMT_TAG_NODE ? 1 : 4));
        fn_put(render, small);
        return CN_OK;
    }
    if (tag == FMT_TAG_PATH) {
        fn_put(render, "path");
        return CN_OK;
    }
    return val_text(value, VAL_TEXT_PLAIN, &render->base);
}

/* Whether value renders as want; prints both when not. */
static inline bool fn_is(const val_ref *value, const char *want)
{
    char text[2048];
    struct fn_render render = {{fn_render_write}, text, 0, sizeof text};
    text[0] = 0;
    if (fn_render_value(&render, value) != CN_OK) fn_put(&render, "<render failed>");
    if (strcmp(text, want) == 0) return true;
    printf("  got %s, want %s\n", text, want);
    return false;
}

/* Calls name and checks the rendered result. */
static inline bool fn_gives(const char *name, const val_ref *args, uint32_t n, const char *want)
{
    val_ref out;
    cn_status status = fn_call(name, args, n, &out);
    if (status == CN_OK) return fn_is(&out, want);
    printf("  %s: status %u %s\n", name, status, fixture.base.error.message);
    return false;
}

/* Calls name and checks it fails with code. */
static inline bool fn_fails(const char *name, const val_ref *args, uint32_t n, cn_status code)
{
    val_ref out;
    cn_status status = fn_call(name, args, n, &out);
    if (status == code) return true;
    printf("  %s: status %u, want %u\n", name, status, code);
    return false;
}

struct fn_repeat {
    const char *text;
    uint64_t n;
};

static inline cn_status fn_repeat_body(const void *arg, val_ref *out)
{
    const struct fn_repeat *repeat = arg;
    struct fn_out result;
    size_t len = strlen(repeat->text);
    fn_out_init(&result, &fixture.ctx, FMT_TAG_STRING);
    for (uint64_t done = 0; done < repeat->n; done += len) {
        uint64_t piece = repeat->n - done < len ? repeat->n - done : len;
        cn_status status = fn_out_add(&result, (const uint8_t *)repeat->text, piece);
        if (status != CN_OK) {
            fn_out_close(&result);
            return status;
        }
    }
    return fn_out_end(&result, out);
}

/* A string of n bytes repeating text, built through the library's own result path. */
static inline cn_status fn_long_string(const char *text, uint64_t n, val_ref *out)
{
    struct fn_repeat repeat = {text, n};
    return fn_in_eval(fn_repeat_body, &repeat, out);
}

static inline void fn_drop(const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF) exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)value->u.raw);
}

static inline bool fn_run(buf_test_body *body)
{
    fn_eval.id = 0;
    if (exec_test_start(&fixture, 0) != CN_OK) return false;
    bool ok = exec_test_run(&fixture, body);
    exec_test_stop(&fixture);
    return ok;
}

#endif
