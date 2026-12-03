/* Helpers for the optimizer tests: a store double for exact counts and tree shapes, hand-built plans with parameter
 * records, and the compile loop. */
#ifndef CN_OPT_TEST_H
#define CN_OPT_TEST_H

#include "opt_internal.h"
#include "plan_test.h"

enum : uint32_t { OT_COUNTS_MAX = 64, OT_INDEXES_MAX = 8, OT_HIST_MAX = 128, OT_HIST_VALUE_MAX = 160 };

/* One KS_HIST row: its key and its value encoding. */
struct ot_hist {
    uint8_t key[OPT_HIST_KEY_BYTES];
    uint8_t value[OT_HIST_VALUE_MAX];
    uint32_t len;
};

/* Counts by (stat, subject[0], subject[1]); absent ones are 0. A fault makes call number fail_call return fail_status.
 */
struct ot_store {
    struct {
        uint8_t stat;
        uint64_t subject, kind;
        int64_t value;
    } counts[OT_COUNTS_MAX];
    uint32_t n;
    uint64_t calls;
    uint64_t fail_call;
    cn_status fail_status;
    const char *known_name; /* the one name store_name_find resolves, of known_kind */
    uint8_t known_kind;
    struct cat_index indexes[OT_INDEXES_MAX];
    uint32_t n_indexes;
    struct cat_constraint constraints[OT_INDEXES_MAX]; /* listed after the indexes */
    uint32_t n_constraints;
    struct ot_hist hist[OT_HIST_MAX]; /* in key order */
    uint32_t n_hist;
};
extern struct ot_store ot_store;

static inline void ot_store_reset(void)
{
    memset(&ot_store, 0, sizeof ot_store);
}

static inline void ot_count(uint8_t stat, uint64_t subject, uint64_t kind, int64_t value)
{
    for (uint32_t i = 0; i < ot_store.n; i++) {
        if (ot_store.counts[i].stat == stat && ot_store.counts[i].subject == subject &&
            ot_store.counts[i].kind == kind) {
            ot_store.counts[i].value = value;
            return;
        }
    }
    CN_ASSERT(ot_store.n < OT_COUNTS_MAX);
    ot_store.counts[ot_store.n].stat = stat;
    ot_store.counts[ot_store.n].subject = subject;
    ot_store.counts[ot_store.n].kind = kind;
    ot_store.counts[ot_store.n++].value = value;
}

/* An expression with n children (plan_refs as varargs). */
static inline plan_ref ot_expr(struct plan_test *test, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux,
                               uint32_t n, ...)
{
    struct plan_expr expr = {.kind = kind, .op = oper, .arg = arg, .aux = aux, .child_count = n};
    va_list args;
    va_start(args, n);
    for (uint32_t i = 0; i < n; i++) {
        plan_ref child = va_arg(args, plan_ref);
        if (plan_list_append(&test->arena, &expr.children, child) != CN_OK) expr.kind = 0;
    }
    va_end(args);
    plan_ref ref = 0;
    void *bytes = nullptr;
    if (expr.kind == 0 || plan_arena_alloc(&test->arena, sizeof expr, &ref) != CN_OK) return 0;
    if (plan_arena_pin(&test->arena, ref, &bytes) != CN_OK) return 0;
    memcpy(bytes, &expr, sizeof expr);
    plan_arena_unpin(&test->arena, ref);
    return ref;
}

static inline plan_ref ot_record(struct plan_test *test, const void *src, uint32_t size)
{
    plan_ref ref = 0;
    void *bytes = nullptr;
    if (plan_arena_alloc(&test->arena, size, &ref) != CN_OK || plan_arena_pin(&test->arena, ref, &bytes) != CN_OK)
        return 0;
    memcpy(bytes, src, size);
    plan_arena_unpin(&test->arena, ref);
    return ref;
}
#define OT_PARAMS(test, ...) ot_record((test), &(__VA_ARGS__), sizeof(__VA_ARGS__))

/* Sets a node's parameters, join kind and flags. */
static inline plan_ref ot_set(struct plan_test *test, plan_ref node, plan_ref params, uint8_t join_kind, uint8_t flags)
{
    struct plan_node *pinned = nullptr;
    if (node == 0 || plan_node_pin(&test->arena, node, &pinned) != CN_OK) return 0;
    pinned->params = params;
    pinned->join_kind = join_kind;
    pinned->flags = flags;
    plan_node_unpin(&test->arena, node);
    return node;
}

/* A name record for text of kind. */
static inline plan_ref ot_name(struct plan_test *test, uint8_t kind, const char *text)
{
    uint32_t len = (uint32_t)strlen(text);
    struct plan_name name = {.len = len, .kind = kind, .bytes = ot_record(test, text, len)};
    return ot_record(test, &name, sizeof name);
}

static inline plan_ref ot_label(struct plan_test *test, uint64_t id)
{
    return ot_expr(test, PLAN_EXPR_LABEL, 0, id, 0, 0);
}

static inline plan_ref ot_scan(struct plan_test *test, plan_ref labels, plan_ref predicate)
{
    plan_ref node = plan_test_node(test, PLAN_OP_SCAN, 0, 1, PT_READ(NODE_EXISTENCE, PLAN_ID_ANY));
    return ot_set(
        test, node,
        OT_PARAMS(test, (struct plan_scan){.element = PLAN_ELEMENT_NODE, .labels = labels, .predicate = predicate}), 0,
        0);
}

/* The output width of a hand-built plan, and the column of the node its last step bound; a loop down the first
 * inputs, so a chain of a thousand steps needs no deep stack. */
static inline uint32_t ot_width(struct plan_test *test, plan_ref ref, uint32_t *last)
{
    uint32_t width = 0, shift = 0;
    bool found = false;
    *last = 0;
    while (ref != 0) {
        struct plan_node node;
        if (opt_node_read(&test->arena, ref, &node) != CN_OK) return 0;
        uint32_t end = 0, bound = UINT32_MAX;
        if (node.op == PLAN_OP_SCAN) {
            struct plan_scan params;
            if (opt_read(&test->arena, node.params, &params, sizeof params) != CN_OK) return 0;
            end = params.out_col + 1;
            bound = params.out_col;
        } else if (node.op == PLAN_OP_EXPAND) {
            struct plan_expand params;
            if (opt_read(&test->arena, node.params, &params, sizeof params) != CN_OK) return 0;
            end = params.rel_col + 1;
            if (!(params.flags & PLAN_PARAM_TO_BOUND)) {
                end = params.to_col + 1 > end ? params.to_col + 1 : end;
                bound = params.to_col;
            }
        } else if (node.op == PLAN_OP_ARGUMENT) {
            end = 1;
        }
        if (!found && bound != UINT32_MAX) {
            *last = bound + shift;
            found = true;
        }
        width = end + shift > width ? end + shift : width;
        plan_ref child = 0;
        if (node.child_count == 0 || plan_list_get(&test->arena, node.children, 0, &child) != CN_OK) break;
        if (node.op == PLAN_OP_JOIN) {
            // Join: the left side's columns, then the right side's after them.
            uint32_t right_last = 0, left_last = 0;
            plan_ref right = 0;
            if (plan_list_get(&test->arena, node.children, 1, &right) != CN_OK) return 0;
            uint32_t left = ot_width(test, child, &left_last);
            uint32_t total = left + ot_width(test, right, &right_last);
            if (!found) *last = left_last;
            return total > width ? total : width;
        }
        ref = child;
    }
    return width;
}

/* An Expand from columns from to to, its relationship in rel. */
static inline plan_ref ot_expand_at(struct plan_test *test, plan_ref input, uint32_t from, uint32_t rel, uint32_t to,
                                    uint64_t type, uint8_t direction, uint8_t flags)
{
    plan_ref types = type == 0 ? 0 : ot_label(test, type);
    plan_ref node = plan_test_node(test, PLAN_OP_EXPAND, 1, 1, input, PT_READ(REL_EXISTENCE, PLAN_ID_ANY));
    return ot_set(test, node,
                  OT_PARAMS(test, (struct plan_expand){.from_col = from,
                                                       .rel_col = rel,
                                                       .to_col = to,
                                                       .direction = direction,
                                                       .flags = flags,
                                                       .types = types}),
                  0, 0);
}

/* An Expand from the last bound node to a new one (or, with TO_BOUND, to column 0). */
static inline plan_ref ot_expand(struct plan_test *test, plan_ref input, uint64_t type, uint8_t direction,
                                 uint8_t flags)
{
    uint32_t last = 0, width = ot_width(test, input, &last);
    return ot_expand_at(test, input, last, width, (flags & PLAN_PARAM_TO_BOUND) ? 0 : width + 1, type, direction,
                        flags);
}

static inline plan_ref ot_sort(struct plan_test *test, plan_ref input)
{
    plan_ref keys = 0;
    struct plan_sort_key key = {.expr = ot_expr(test, PLAN_EXPR_COLUMN, 0, 0, 0, 0)};
    if (plan_list_append(&test->arena, &keys, OT_PARAMS(test, key)) != CN_OK) return 0;
    plan_ref node = plan_test_node(test, PLAN_OP_SORT, 1, 0, input);
    return ot_set(test, node, OT_PARAMS(test, (struct plan_sort){.keys = keys}), 0, 0);
}

static inline plan_ref ot_limit(struct plan_test *test, plan_ref input, bool ties, bool skip)
{
    plan_ref value = ot_expr(test, PLAN_EXPR_PARAM, 0, 0, 0, 0);
    plan_ref node = plan_test_node(test, PLAN_OP_LIMIT, 1, 0, input);
    return ot_set(test, node,
                  OT_PARAMS(test, (struct plan_limit){.limit = value, .skip = skip ? value : 0, .ties = ties}), 0, 0);
}

/* Keyed: the left input's column 0 equals the right input's first column, column 1 of the pair row after a left input
 * of one column. */
static inline plan_ref ot_join(struct plan_test *test, uint8_t kind, plan_ref left, plan_ref right, bool keyed)
{
    plan_ref left_keys = 0, right_keys = 0;
    if (keyed && (plan_list_append(&test->arena, &left_keys, ot_expr(test, PLAN_EXPR_COLUMN, 0, 0, 0, 0)) != CN_OK ||
                  plan_list_append(&test->arena, &right_keys, ot_expr(test, PLAN_EXPR_COLUMN, 0, 1, 0, 0)) != CN_OK))
        return 0;
    plan_ref node = plan_test_node(test, PLAN_OP_JOIN, 2, 0, left, right);
    return ot_set(test, node, OT_PARAMS(test, (struct plan_join){.left_keys = left_keys, .right_keys = right_keys}),
                  kind, 0);
}

static inline plan_ref ot_filter(struct plan_test *test, plan_ref input, plan_ref predicate)
{
    plan_ref node = plan_test_node(test, PLAN_OP_FILTER, 1, 0, input);
    return ot_set(test, node, OT_PARAMS(test, (struct plan_filter){.predicate = predicate}), 0, 0);
}

static inline const struct opt_costs *ot_costs(void)
{
    static const struct opt_costs costs = {100, 3221.225472, 2147.483648, 0.05, 0.2};
    return &costs;
}

/* Compiles root to completion; turns counts the steps. Every step must return with no arena pin held. */
static inline cn_status ot_compile(struct plan_test *test, plan_ref root, uint32_t flags, plan_ref *out,
                                   uint32_t *turns)
{
    struct opt opt = {0};
    struct opt_env env = {
        .txn = (struct txn *)&ot_store, .run = &test->base.ctx, .graph = 7, .costs = ot_costs(), .flags = flags};
    *out = 0;
    cn_status status = opt_open(&opt, &test->arena, root, &env);
    bool done = false;
    uint32_t n = 0;
    while (status == CN_OK && !done) {
        status = opt_step(&opt, &done);
        n++;
        const struct plan_arena_state *st = plan_state(&test->arena);
        for (uint32_t i = 0; i < PLAN_PIN_MAX; i++)
            if (st->pin_count[i] != 0) status = CN_ERR_INTERNAL;
    }
    if (status == CN_OK) *out = opt_result(&opt);
    opt_close(&opt);
    if (turns != nullptr) *turns = n;
    return status;
}

/* The plan's rows, as EXPLAIN gives them. */
enum : uint32_t { OT_ROWS_MAX = 128 };
struct ot_rows {
    uint32_t n;
    struct {
        uint16_t op;
        uint32_t depth;
        uint8_t stats;
        struct plan_card card;
        double pages, temp_bytes;
    } row[OT_ROWS_MAX];
};

static inline cn_status ot_row(void *ctx, const struct plan_explain_row *row)
{
    struct ot_rows *rows = ctx;
    if (rows->n == OT_ROWS_MAX) return CN_OK;
    rows->row[rows->n].op = row->op;
    rows->row[rows->n].depth = row->depth;
    rows->row[rows->n].stats = row->stats_used;
    rows->row[rows->n].card = row->card;
    rows->row[rows->n].pages = row->pages;
    rows->row[rows->n++].temp_bytes = row->temp_bytes;
    return CN_OK;
}

static inline bool ot_explain(struct plan_test *test, plan_ref root, struct ot_rows *rows)
{
    memset(rows, 0, sizeof *rows);
    return plan_explain(&test->arena, root, 0, ot_row, rows) == CN_OK;
}

static inline bool ot_near(double lhs, double rhs)
{
    double d = lhs > rhs ? lhs - rhs : rhs - lhs;
    return d <= 1e-9 * (rhs > 1 ? rhs : 1);
}

/* Runs body on a worker over a fresh arena whose temp space holds temp_max_bytes (0: no limit); true when the body
 * passed and every extent went back. */
static inline bool ot_run_temp(buf_test_body *body, uint64_t temp_max_bytes)
{
    struct plan_test test;
    ot_store_reset();
    if (plan_test_start(&test, temp_max_bytes) != CN_OK) return false;
    bool ok = buf_test_run(&test.base.base, 1, body, &test);
    ok = plan_test_close(&test) && ok;
    plan_test_stop(&test);
    return ok;
}

static inline bool ot_run(buf_test_body *body)
{
    return ot_run_temp(body, 0);
}

#endif
