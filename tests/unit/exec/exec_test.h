/* Helpers for the exec tests: a statement context over the tmp test space, hand-built plans and expressions, and a
 * driver that runs a statement to its end and collects the rows as text. */
#ifndef CN_EXEC_TEST_H
#define CN_EXEC_TEST_H

#include "exec_internal.h"
#include "tmp/tmp_test.h"
#ifdef EXEC_TEST_STORE_DOUBLE
#include "store_double.h"
#endif

#include <stdarg.h>

struct exec_test {
    struct tmp_test base;
    _Atomic uint32_t cancel;
    struct plan_arena arena;
    struct val_ctx vals;
    struct exec_ctx ctx;
    bool open; /* between exec_test_open and exec_test_close */
};

static inline cn_status exec_test_start_n(struct exec_test *t, uint64_t temp_max_bytes, uint32_t workers)
{
    memset(t, 0, sizeof *t);
    CN_TRY(tmp_test_start(&t->base, workers, temp_max_bytes));
    t->base.ctx.runtime = t->base.base.runtime;
    t->base.ctx.cancel = &t->cancel;
    t->vals.zones = val_tz_table();
    t->ctx = (struct exec_ctx){.run = t->base.ctx, .sch = t->base.base.sch, .arena = &t->arena, .vals = &t->vals};
    t->vals.pool = t->ctx.run.pool;
    return CN_OK;
}

static inline cn_status exec_test_start(struct exec_test *t, uint64_t temp_max_bytes)
{
    return exec_test_start_n(t, temp_max_bytes, 1);
}

/* Worker: arena, large-value table, and registry. */
static inline cn_status exec_test_open(struct exec_test *t)
{
    t->open = true;
    CN_TRY(plan_arena_open(&t->arena, &t->ctx.run));
    CN_TRY(exec_lobs_open(&t->ctx.lobs, &t->ctx.run));
    struct exec_funcs *funcs = nullptr;
    CN_TRY(exec_funcs_open(&funcs, t->ctx.run.runtime, t->ctx.run.account));
    t->ctx.funcs = funcs;
#ifdef EXEC_TEST_STORE_DOUBLE
    store_dbl.sch = t->ctx.sch;
#endif
    return CN_OK;
}

/* Worker: closes what open made. Returns true when every extent went back. */
static inline bool exec_test_close(struct exec_test *t)
{
    t->open = false;
    exec_lobs_close(t->ctx.lobs);
    exec_funcs_close((struct exec_funcs *)(uintptr_t)t->ctx.funcs);
    plan_arena_close(&t->arena);
    t->ctx.lobs = nullptr;
    t->ctx.funcs = nullptr;
#ifdef EXEC_TEST_STORE_DOUBLE
    store_dbl.sch = nullptr;
#endif
    return tmp_test_balanced(&t->base, 0);
}

static inline void exec_test_close_body(void *arg, uint32_t, int *)
{
    (void)exec_test_close(arg);
}

/* A body that failed a check returned before its close. What it left open is given back here, so the temp space and the
 * account close instead of waiting for it. */
static inline void exec_test_stop(struct exec_test *t)
{
    if (t->open) (void)buf_test_run(&t->base.base, 1, exec_test_close_body, t);
    tmp_test_stop(&t->base);
}

/* Runs body on one worker. The body opens and closes. */
static inline bool exec_test_run(struct exec_test *t, buf_test_body *body)
{
    return buf_test_run(&t->base.base, 1, body, t);
}

struct exec_test_sink {
    struct val_sink base;
    uint8_t buf[1100];
    uint32_t len;
};

static inline cn_status exec_test_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct exec_test_sink *s = (struct exec_test_sink *)sink;
    if (n > sizeof s->buf - s->len) return CN_ERR_ARGUMENT;
    memcpy(s->buf + s->len, bytes, n);
    s->len += n;
    return CN_OK;
}

/* An arena object that holds bytes, and its reference. */
static inline plan_ref exec_test_object(struct exec_test *t, const void *bytes, uint32_t n)
{
    plan_ref ref = 0;
    void *pinned = nullptr;
    if (plan_arena_alloc(&t->arena, n, &ref) != CN_OK || plan_arena_pin(&t->arena, ref, &pinned) != CN_OK) return 0;
    memcpy(pinned, bytes, n);
    plan_arena_unpin(&t->arena, ref);
    return ref;
}

/* An expression node, with children as plan_refs. */
static inline plan_ref exec_test_expr(struct exec_test *t, uint8_t kind, uint8_t op, uint64_t arg, uint64_t aux,
                                      uint32_t n_children, ...)
{
    struct plan_expr e = {.kind = kind, .op = op, .child_count = n_children, .arg = arg, .aux = aux};
    va_list args;
    va_start(args, n_children);
    bool ok = true;
    for (uint32_t i = 0; ok && i < n_children; i++)
        ok = plan_list_append(&t->arena, &e.children, va_arg(args, plan_ref)) == CN_OK;
    va_end(args);
    return ok ? exec_test_object(t, &e, sizeof e) : 0;
}

static inline plan_ref exec_test_const(struct exec_test *t, const val_ref *v)
{
    struct exec_test_sink sink = {{exec_test_sink_write}, {0}, 0};
    if (val_encode(v, &sink.base) != CN_OK) return 0;
    plan_ref bytes = exec_test_object(t, sink.buf, sink.len);
    return exec_test_expr(t, PLAN_EXPR_CONST, 0, bytes, sink.len, 0);
}

static inline plan_ref exec_test_int(struct exec_test *t, int64_t v)
{
    return exec_test_const(t, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = v});
}

static inline plan_ref exec_test_str(struct exec_test *t, const char *s)
{
    return exec_test_const(t, &(val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)s, strlen(s)}});
}

static inline plan_ref exec_test_col(struct exec_test *t, uint32_t col)
{
    return exec_test_expr(t, PLAN_EXPR_COLUMN, 0, col, 0, 0);
}

static inline plan_ref exec_test_list(struct exec_test *t, uint32_t n, const plan_ref *items)
{
    plan_ref list = 0;
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&t->arena, &list, items[i]) != CN_OK) return 0;
    return list;
}

/* A plan node of op over child (0 for none), with a parameter record and output columns of the given tag masks. */
static inline plan_ref exec_test_node(struct exec_test *t, uint16_t op, plan_ref child, const void *params,
                                      uint32_t params_bytes, uint32_t n_cols, const uint32_t *tags)
{
    plan_ref node = 0;
    struct plan_node *pinned = nullptr;
    if (plan_node_new(&t->arena, op, &node) != CN_OK) return 0;
    if (child != 0 && plan_node_child_add(&t->arena, node, child) != CN_OK) return 0;
    plan_ref p = params_bytes > 0 ? exec_test_object(t, params, params_bytes) : 0;
    plan_ref cols = 0;
    for (uint32_t i = 0; i < n_cols; i++) {
        struct plan_column c = {.type = {.tags = tags[i] | 1u << FMT_TAG_NULL, .flags = PLAN_TYPE_NULLABLE},
                                .group = i,
                                .kind = PLAN_COL_VALUE};
        if (plan_list_append(&t->arena, &cols, exec_test_object(t, &c, sizeof c)) != CN_OK) return 0;
    }
    if (plan_node_pin(&t->arena, node, &pinned) != CN_OK) return 0;
    pinned->params = p;
    pinned->columns = cols;
    plan_node_unpin(&t->arena, node);
    return node;
}

/* A Values node of n_rows rows of n_cols expressions, with the cells row by row. */
static inline plan_ref exec_test_values(struct exec_test *t, uint32_t n_rows, uint32_t n_cols, const plan_ref *cells,
                                        const uint32_t *tags)
{
    struct plan_values p = {.n_rows = n_rows, .n_cols = n_cols};
    for (uint32_t r = 0; r < n_rows; r++)
        if (plan_list_append(&t->arena, &p.rows, exec_test_list(t, n_cols, cells + r * n_cols)) != CN_OK) return 0;
    return exec_test_node(t, PLAN_OP_VALUES, 0, &p, sizeof p, n_cols, tags);
}

/* A Result node that passes columns 0 to n - 1 of its child. */
static inline plan_ref exec_test_result(struct exec_test *t, plan_ref child, uint32_t n, const uint32_t *tags)
{
    struct plan_result p = {0};
    for (uint32_t i = 0; i < n; i++)
        if (plan_list_append(&t->arena, &p.columns, i) != CN_OK) return 0;
    return exec_test_node(t, PLAN_OP_RESULT, child, &p, sizeof p, n, tags);
}

static inline void exec_test_put(char *out, size_t cap, size_t *len, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(out + *len, cap - *len, fmt, args);
    va_end(args);
    if (n > 0 && (size_t)n < cap - *len) *len += (size_t)n;
}

/* One value as text: a float always with a fraction (1.0), a list as [a,b] and a map as {k:a}, nested at most three
 * deep. depth is 0 for a cell. */
static inline void exec_test_value(struct exec_ctx *ctx, const val_ref *v, uint32_t depth, char *out, size_t cap,
                                   size_t *len)
{
    static struct val_items nest[4]; /* too large for a test frame */
    if (v->tag == FMT_TAG_INTEGER)
        exec_test_put(out, cap, len, "%lld", (long long)v->u.i);
    else if (v->tag == FMT_TAG_FLOAT)
        exec_test_put(out, cap, len,
                      v->u.f > -1e15 && v->u.f < 1e15 && v->u.f == (double)(int64_t)v->u.f ? "%.1f" : "%g", v->u.f);
    else if (v->tag == FMT_TAG_STRING)
        exec_test_put(out, cap, len, "%.*s", (int)v->u.s.len, (const char *)v->u.s.ptr);
    else if (v->tag == FMT_TAG_NODE || v->tag == FMT_TAG_RELATIONSHIP)
        exec_test_put(out, cap, len, "%c%llu", v->tag == FMT_TAG_NODE ? 'n' : 'r',
                      (unsigned long long)exec_u64_at(v->u.raw, v->tag == FMT_TAG_NODE ? 1 : 4));
    else if (v->tag == FMT_TAG_NULL)
        exec_test_put(out, cap, len, "-");
    else if (v->tag == FMT_TAG_TRUE || v->tag == FMT_TAG_FALSE)
        exec_test_put(out, cap, len, "%s", v->tag == FMT_TAG_TRUE ? "t" : "f");
    else if (((v->tag == FMT_TAG_LOB_REF ? depth == 0 && fn_tag(v) == FMT_TAG_LIST : v->tag == FMT_TAG_LIST) ||
              v->tag == FMT_TAG_SET || v->tag == FMT_TAG_MAP || v->tag == FMT_TAG_OBJECT_PATH) &&
             depth < 4) {
        struct val_items *items = &nest[depth];
        val_ref key, item;
        bool map = v->tag == FMT_TAG_MAP, first = true;
        cn_status status =
            depth > 0 ? val_items_open_item(items, &nest[depth - 1]) : val_items_open(items, v, ctx->run.pool);
        exec_test_put(out, cap, len, map ? "{" : v->tag == FMT_TAG_OBJECT_PATH ? "p[" : "[");
        while (status == CN_OK && (status = val_items_next(items, &key, &item)) == CN_OK) {
            if (!first) exec_test_put(out, cap, len, ",");
            first = false;
            if (map) exec_test_put(out, cap, len, "%.*s:", (int)key.u.s.len, (const char *)key.u.s.ptr);
            exec_test_value(ctx, &item, depth + 1, out, cap, len);
        }
        exec_test_put(out, cap, len, status != CN_EOF ? "!" : map ? "}" : "]");
    } else {
        exec_test_put(out, cap, len, "?%u", v->tag);
    }
}

/* Appends one row of a result batch as text: integers, floats, strings, n<id> nodes, r<rel_id> relationships, t and f,
 * lists, maps and - for null. Cells are separated by commas and rows end with ';'. */
static inline void exec_test_text(struct exec_ctx *ctx, const struct exec_batch *b, char *out, size_t cap, size_t *len)
{
    for (uint32_t row = 0; row < b->rows; row++)
        for (uint32_t col = 0; col < b->n_cols; col++) {
            uint8_t buf[FMT_INLINE_VALUE_MAX];
            val_ref v;
            if (exec_cell_read(ctx, b, col, row, buf, &v) != CN_OK) v = (val_ref){.tag = FMT_TAG_LOB_REF};
            exec_test_value(ctx, &v, 0, out, cap, len);
            exec_test_put(out, cap, len, col + 1 == b->n_cols ? ";" : ",");
        }
}

/* Runs the plan at grant_slabs to its end. Gives the rows as text, the number of result batches and the status. */
static inline cn_status exec_test_rows(struct exec_test *t, plan_ref root, uint32_t grant_slabs, char *out, size_t cap,
                                       uint32_t *batches)
{
    struct exec_stmt stmt;
    size_t len = 0;
    out[0] = 0;
    *batches = 0;
    cn_status status = exec_stmt_open(&stmt, &t->ctx, root, grant_slabs);
    /* No descriptor is armed under the test doubles, so a wait is turned again at once. */
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        exec_test_text(&t->ctx, slab.ptr, out, cap, &len);
        exec_batch_unref(t->ctx.lobs, slab.ptr);
        mem_slab_put(t->ctx.run.runtime, t->ctx.run.account, slab);
        (*batches)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

#ifdef EXEC_TEST_STORE_DOUBLE
/* The plan with one of the store's reads refused, the first ones each in turn and then ever fewer: the rows are want,
 * each given once. A statement refused at its open ends there. */
static inline bool exec_test_refused(struct exec_test *t, plan_ref root, uint32_t grant_slabs, const char *want)
{
    static struct store_double before;
    static char text[8192];
    memcpy(&before, &store_dbl, sizeof before);
    bool same = true, refused = true;
    for (uint32_t at = 1; same && refused; at += 1 + at / 4) {
        uint32_t batches = 0;
        store_dbl.refuse_at = at;
        const cn_status status = exec_test_rows(t, root, grant_slabs, text, sizeof text, &batches);
        refused = store_dbl.refuse_at == 0;
        same = store_dbl.open_iters == before.open_iters &&
               (status == CN_ERR_NO_FRAME || (status == CN_OK && strcmp(text, want) == 0));
        if (!same) printf("  read %u refused: status %d got %s\n  want %s\n", at, (int)status, text, want);
        memcpy(&store_dbl, &before, sizeof before);
    }
    return same;
}
#endif

#endif
