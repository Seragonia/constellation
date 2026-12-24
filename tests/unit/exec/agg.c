#include "cn_test.h"
#include "exec_test.h"
#include "refused.h"

#include <math.h>

enum : uint32_t { GROUPS = 2000, PER_GROUP = 3, BIG_ITEMS = 17, BIG_STATE = 4096 };

static struct exec_test fixture;

/* Test aggregates: count of non-null arguments (of rows with none), integer sum (null when empty), a sum of products
 * of two arguments, and a count with a 4,096-byte state that checks its own last bytes. */
static void cnt_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, 8);
}

static cn_status cnt_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t n)
{
    if (n == 0 || args[0].tag != FMT_TAG_NULL) (*(int64_t *)(void *)state)++;
    return CN_OK;
}

static cn_status cnt_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = *(const int64_t *)(const void *)state};
    return CN_OK;
}

static cn_status cnt_empty(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = 0};
    return CN_OK;
}

static void sum_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, 16);
}

static cn_status sum_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t n)
{
    int64_t value = args[0].u.i;
    if (n == 2) value *= args[1].u.i;
    ((int64_t *)(void *)state)[0] += value;
    ((int64_t *)(void *)state)[1] = 1;
    return CN_OK;
}

static cn_status sum_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    const int64_t *acc = (const int64_t *)(const void *)state;
    *out = acc[1] ? (val_ref){.tag = FMT_TAG_INTEGER, .u.i = acc[0]} : (val_ref){.tag = FMT_TAG_NULL};
    return CN_OK;
}

static void big_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, BIG_STATE);
    memset(state + BIG_STATE - 8, 0xA5, 8);
}

static cn_status big_step(struct exec_ctx *, uint8_t *state, const val_ref *, uint32_t)
{
    for (uint32_t i = BIG_STATE - 8; i < BIG_STATE; i++)
        if (state[i] != 0xA5) return CN_ERR_INTERNAL;
    (*(int64_t *)(void *)state)++;
    return CN_OK;
}

static const struct exec_agg_vtab cnt_vt = {
    .state_bytes = 8, .init = cnt_init, .step = cnt_step, .finalize = cnt_finalize, .empty = cnt_empty};
static const struct exec_agg_vtab sum_vt = {
    .state_bytes = 16, .init = sum_init, .step = sum_step, .finalize = sum_finalize};
static const struct exec_agg_vtab big_vt = {
    .state_bytes = BIG_STATE, .init = big_init, .step = big_step, .finalize = cnt_finalize, .empty = cnt_empty};

static uint32_t agg_register(const char *name, const struct exec_agg_vtab *vtab, uint16_t argc)
{
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    struct func_entry entry = {.name = name,
                               .impl = vtab,
                               .name_len = (uint32_t)strlen(name),
                               .langs = 1u << 1,
                               .argc_min = argc,
                               .argc_max = argc,
                               .kind = FUNC_AGGREGATE};
    const struct func_entry *found = nullptr;
    if (exec_func_register(funcs, &entry) != CN_OK ||
        exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, entry.name_len}, argc, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(funcs, found);
}

static plan_ref item(uint32_t func, uint32_t n_args, const plan_ref *args, bool distinct)
{
    struct plan_agg_item spec = {.func = func, .distinct = distinct, .args = exec_test_list(&fixture, n_args, args)};
    return exec_test_object(&fixture, &spec, sizeof spec);
}

/* Rows (gNNNN, x) ordered on g then x, three per group: x 4, 4, 7. */
static plan_ref input(uint32_t groups)
{
    static const uint32_t tags[] = {1u << FMT_TAG_STRING, 1u << FMT_TAG_INTEGER};
    static plan_ref cells[2 * GROUPS * PER_GROUP];
    for (uint32_t i = 0; i < groups * PER_GROUP; i++) {
        char name[8];
        snprintf(name, sizeof name, "g%04u", i / PER_GROUP);
        cells[(size_t)2 * i] = exec_test_str(&fixture, name);
        cells[(size_t)2 * i + 1] = exec_test_int(&fixture, i % PER_GROUP == 2 ? 7 : 4);
    }
    return exec_test_values(&fixture, groups * PER_GROUP, 2, cells, tags);
}

/* g, count(*), sum(x), sum(DISTINCT x), count(x), dot(x, x), grouped by g unless keyless. */
static plan_ref plan(uint32_t groups, bool keyless, const uint32_t *ids)
{
    plan_ref x_col = exec_test_col(&fixture, 1);
    const plan_ref squares[] = {x_col, x_col};
    const plan_ref items[] = {item(ids[0], 0, nullptr, false), item(ids[1], 1, &x_col, false),
                              item(ids[1], 1, &x_col, true), item(ids[3], 1, &x_col, false),
                              item(ids[2], 2, squares, false)};
    plan_ref key = exec_test_col(&fixture, 0);
    struct plan_aggregate params = {.keys = keyless ? 0 : exec_test_list(&fixture, 1, &key),
                                    .functions = exec_test_list(&fixture, 5, items)};
    static const uint32_t tags[] = {1u << FMT_TAG_STRING,  1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER,
                                    1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER};
    uint32_t n_out = keyless ? 5 : 6;
    const uint32_t *out_tags = keyless ? tags + 1 : tags;
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input(groups), &params, sizeof params, n_out, out_tags);
    return exec_test_result(&fixture, node, n_out, out_tags);
}

static void expected(char *out, size_t cap, uint32_t groups)
{
    size_t len = 0;
    out[0] = 0;
    for (uint32_t group = 0; group < groups; group++)
        len += (size_t)snprintf(out + len, cap - len, "g%04u,3,15,11,3,81;", group);
}

/* Runs root, parking the statement after every result batch, or after every turn. *parks counts the parks that gave
 * back slabs. */
static cn_status rows_parked(plan_ref root, uint32_t grant, char *got, size_t cap, uint32_t *parks, bool every_turn)
{
    struct exec_stmt stmt;
    size_t len = 0;
    got[0] = 0;
    *parks = 0;
    cn_status status = exec_stmt_open(&stmt, &fixture.ctx, root, grant);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING && (!every_turn || (status != CN_OK && status != CN_WAIT))) continue;
        if (status == CN_PENDING) {
            mem_slab slab;
            status = exec_result_take(&stmt, &slab);
            if (status != CN_OK) break;
            exec_test_text(&fixture.ctx, slab.ptr, got, cap, &len);
            exec_batch_unref(fixture.ctx.lobs, slab.ptr);
            mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
        }
        uint32_t before = tmp_test_slabs(&fixture.base);
        for (bool done = false; !done && status == CN_OK;) status = exec_stmt_park_step(&stmt, &done);
        if (tmp_test_slabs(&fixture.base) < before) (*parks)++;
    }
    exec_stmt_close(&stmt);
    return status == CN_EOF ? CN_OK : status;
}

/* BIG_ITEMS aggregates of 4,096-byte states, more than one slab holds, over the rows of two groups without a key. */
static plan_ref plan_big(uint32_t big)
{
    plan_ref items[BIG_ITEMS] = {0};
    uint32_t tags[BIG_ITEMS] = {0};
    for (uint32_t i = 0; i < BIG_ITEMS; i++) {
        items[i] = item(big, 0, nullptr, false);
        tags[i] = 1u << FMT_TAG_INTEGER;
    }
    struct plan_aggregate params = {.functions = exec_test_list(&fixture, BIG_ITEMS, items)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input(2), &params, sizeof params, BIG_ITEMS, tags);
    return exec_test_result(&fixture, node, BIG_ITEMS, tags);
}

/* A collecting test aggregate whose state owns a slab of the integers it took: its result is their sum times 1,000
 * plus their count; it fails on the value 99 and parks the integers, never the slab pointer. */
struct col_state {
    mem_slab slab;
    uint32_t n;
};

static void col_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct col_state));
}

static cn_status col_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct col_state *col = (struct col_state *)(void *)state;
    if (args[0].u.i == 99) return CN_ERR_ARGUMENT;
    if (col->slab.ptr == nullptr) CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &col->slab));
    ((int64_t *)col->slab.ptr)[col->n++] = args[0].u.i;
    return CN_OK;
}

static cn_status col_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    const struct col_state *col = (const struct col_state *)(const void *)state;
    int64_t sum = 0;
    for (uint32_t i = 0; i < col->n; i++) sum += ((const int64_t *)col->slab.ptr)[i];
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = sum * 1000 + col->n};
    return CN_OK;
}

static void col_close(struct exec_ctx *ctx, uint8_t *state)
{
    struct col_state *col = (struct col_state *)(void *)state;
    if (col->slab.ptr != nullptr) mem_slab_put(ctx->run.runtime, ctx->run.account, col->slab);
    col->slab = (mem_slab){0};
}

static cn_status col_park(struct exec_ctx *ctx, uint8_t *state, struct tmp_stream *image)
{
    struct col_state *col = (struct col_state *)(void *)state;
    CN_TRY(tmp_stream_append(image, (cn_slice){(const uint8_t *)&col->n, sizeof col->n}));
    if (col->n > 0) CN_TRY(tmp_stream_append(image, (cn_slice){col->slab.ptr, (size_t)col->n * sizeof(int64_t)}));
    col_close(ctx, state);
    return CN_OK;
}

static cn_status col_read(struct tmp_reader *image, void *dst, uint32_t len)
{
    for (uint32_t done = 0; done < len;) {
        uint32_t got = 0;
        CN_TRY(tmp_stream_read(image, (uint8_t *)dst + done, len - done, &got));
        done += got;
    }
    return CN_OK;
}

static cn_status col_unpark(struct exec_ctx *ctx, uint8_t *state, struct tmp_reader *image)
{
    struct col_state *col = (struct col_state *)(void *)state;
    col->slab = (mem_slab){0};
    CN_TRY(col_read(image, &col->n, sizeof col->n));
    if (col->n == 0) return CN_OK;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &col->slab));
    return col_read(image, col->slab.ptr, col->n * (uint32_t)sizeof(int64_t));
}

static const struct exec_agg_vtab col_vt = {.state_bytes = sizeof(struct col_state),
                                            .init = col_init,
                                            .step = col_step,
                                            .finalize = col_finalize,
                                            .empty = cnt_empty,
                                            .close = col_close,
                                            .park = col_park,
                                            .unpark = col_unpark};

/* g, col(x) grouped by g over the rows of input, with the value of row bad (if any) replaced by 99. */
static plan_ref plan_col(uint32_t groups, uint32_t col, uint32_t bad)
{
    static const uint32_t tags[] = {1u << FMT_TAG_STRING, 1u << FMT_TAG_INTEGER};
    static plan_ref cells[2 * GROUPS * PER_GROUP];
    for (uint32_t i = 0; i < groups * PER_GROUP; i++) {
        char name[8];
        snprintf(name, sizeof name, "g%04u", i / PER_GROUP);
        cells[(size_t)2 * i] = exec_test_str(&fixture, name);
        cells[(size_t)2 * i + 1] = exec_test_int(&fixture, i == bad ? 99 : i % PER_GROUP == 2 ? 7 : 4);
    }
    plan_ref x_col = exec_test_col(&fixture, 1);
    plan_ref key = exec_test_col(&fixture, 0);
    const plan_ref items[] = {item(col, 1, &x_col, false)};
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, 1, &key),
                                    .functions = exec_test_list(&fixture, 1, items)};
    plan_ref input_node = exec_test_values(&fixture, groups * PER_GROUP, 2, cells, tags);
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input_node, &params, sizeof params, 2, tags);
    return exec_test_result(&fixture, node, 2, tags);
}

static void aggregate_body(void *, uint32_t, int *failed)
{
    static char want[64 * GROUPS], got[64 * GROUPS];
    uint32_t batches = 0;
    uint32_t parks = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t ids[] = {agg_register("cnt0", &cnt_vt, 0), agg_register("tsum", &sum_vt, 1),
                            agg_register("dot", &sum_vt, 2), agg_register("cnt1", &cnt_vt, 1)};
    uint32_t big = agg_register("big", &big_vt, 0);
    for (uint32_t i = 0; i < 4; i++) CN_CHECK(ids[i] != UINT32_MAX);
    CN_CHECK(big != UINT32_MAX);

    /* Groups across input and output batches, at a large grant, at the minimum, and parked after every batch. */
    plan_ref root = plan(GROUPS, false, ids);
    expected(want, sizeof want, GROUPS);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(batches > 2);
    CN_CHECK(exec_test_rows(&fixture, root, 16, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(rows_parked(root, 16, got, sizeof got, &parks, false) == CN_OK && strcmp(got, want) == 0 && parks > 0);

    /* Without a key: one row over all input, and the empty-aggregate row over none. Grouped: no row over none. */
    CN_CHECK(exec_test_rows(&fixture, plan(1, true, ids), 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "3,15,11,3,81;") == 0);
    CN_CHECK(exec_test_rows(&fixture, plan(0, true, ids), 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "0,-,-,0,-;") == 0);
    CN_CHECK(exec_test_rows(&fixture, plan(0, false, ids), 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "") == 0);

    /* States past one slab go through the paged array, also when parked. */
    char big_want[BIG_ITEMS * 2 + 1] = {0};
    for (uint32_t i = 0; i < BIG_ITEMS; i++) memcpy(big_want + (size_t)2 * i, i + 1 == BIG_ITEMS ? "6;" : "6,", 2);
    CN_CHECK(exec_test_rows(&fixture, plan_big(big), 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, big_want) == 0);
    CN_CHECK(rows_parked(plan_big(big), 16, got, sizeof got, &parks, false) == CN_OK && strcmp(got, big_want) == 0);

    /* A state that owns a slab: parked through its own hooks, released after each group and when a step fails. */
    uint32_t col = agg_register("col", &col_vt, 1);
    CN_CHECK(col != UINT32_MAX);
    static char col_want[32 * 300];
    size_t col_len = 0;
    for (uint32_t group = 0; group < 300; group++)
        col_len += (size_t)snprintf(col_want + col_len, sizeof col_want - col_len, "g%04u,15003;", group);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    CN_CHECK(rows_parked(plan_col(300, col, UINT32_MAX), 16, got, sizeof got, &parks, false) == CN_OK);
    CN_CHECK(strcmp(got, col_want) == 0 && parks > 0);
    CN_CHECK(exec_test_rows(&fixture, plan_col(300, col, 400), 40, got, sizeof got, &batches) == CN_ERR_ARGUMENT);
    CN_CHECK(exec_test_rows(&fixture, plan_col(300, col, 401), 16, got, sizeof got, &batches) == CN_ERR_ARGUMENT);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_aggregate_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, aggregate_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* AggFanout, with a combining Sort and an Aggregate over it. wide counts like cnt with a 2,048-byte state, so two of
 * them pass the combining bound and the second is collected. lst keeps the last value it took and has no merge. */
enum : uint32_t {
    FAN_GROUPS = 300,
    LONG_GROUPS = 40,
    WIDE_GROUPS = 30,
    WIDE_KEYS = 600,
    WIDE_STATE = 2048,
    NAME_LEN = 990,
    FAN_ITEMS = 9,
    FAN_PAGED = 40 /* the wide ones past FAN_ITEMS take the states past a slab */
};

static cn_status cnt_merge(struct exec_ctx *, uint8_t *state, const uint8_t *other)
{
    *(int64_t *)(void *)state += *(const int64_t *)(const void *)other;
    return CN_OK;
}

static cn_status sum_merge(struct exec_ctx *, uint8_t *state, const uint8_t *other)
{
    const int64_t *from = (const int64_t *)(const void *)other;
    ((int64_t *)(void *)state)[0] += from[0];
    ((int64_t *)(void *)state)[1] |= from[1];
    return CN_OK;
}

static void wide_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, WIDE_STATE);
    memset(state + WIDE_STATE - 8, 0xA5, 8);
}

static bool wide_ok(const uint8_t *state)
{
    for (uint32_t i = WIDE_STATE - 8; i < WIDE_STATE; i++)
        if (state[i] != 0xA5) return false;
    return true;
}

static cn_status wide_step(struct exec_ctx *, uint8_t *state, const val_ref *, uint32_t)
{
    if (!wide_ok(state)) return CN_ERR_INTERNAL;
    (*(int64_t *)(void *)state)++;
    return CN_OK;
}

static cn_status wide_merge(struct exec_ctx *ctx, uint8_t *state, const uint8_t *other)
{
    if (!wide_ok(state) || !wide_ok(other)) return CN_ERR_INTERNAL;
    return cnt_merge(ctx, state, other);
}

static cn_status lst_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t)
{
    ((int64_t *)(void *)state)[0] = args[0].u.i;
    ((int64_t *)(void *)state)[1] = 1;
    return CN_OK;
}

static const struct exec_agg_vtab cntm_vt = {.state_bytes = 8,
                                             .init = cnt_init,
                                             .step = cnt_step,
                                             .merge = cnt_merge,
                                             .finalize = cnt_finalize,
                                             .empty = cnt_empty};
static const struct exec_agg_vtab summ_vt = {
    .state_bytes = 16, .init = sum_init, .step = sum_step, .merge = sum_merge, .finalize = sum_finalize};
static const struct exec_agg_vtab wide_vt = {.state_bytes = WIDE_STATE,
                                             .init = wide_init,
                                             .step = wide_step,
                                             .merge = wide_merge,
                                             .finalize = cnt_finalize,
                                             .empty = cnt_empty};
static const struct exec_agg_vtab lst_vt = {
    .state_bytes = 16, .init = sum_init, .step = lst_step, .finalize = sum_finalize};

/* Rows (name, x) with the groups interleaved: x 4, 4, 7 per group. A long name pads gNNNN to 990 bytes. */
static plan_ref fan_input(uint32_t groups, bool long_names)
{
    static const uint32_t tags[] = {1u << FMT_TAG_STRING, 1u << FMT_TAG_INTEGER};
    static plan_ref cells[2 * FAN_GROUPS * PER_GROUP];
    static char name[NAME_LEN + 1];
    if (groups == 0) return exec_test_values(&fixture, 0, 2, cells, tags);
    for (uint32_t i = 0; i < groups * PER_GROUP; i++) {
        memset(name, 'x', NAME_LEN);
        snprintf(name, 6, "g%04u", i % groups);
        name[5] = 'x';
        name[long_names ? NAME_LEN : 5] = 0;
        cells[(size_t)2 * i] = exec_test_str(&fixture, name);
        cells[(size_t)2 * i + 1] = exec_test_int(&fixture, i / groups == 2 ? 7 : 4);
    }
    return exec_test_values(&fixture, groups * PER_GROUP, 2, cells, tags);
}

static plan_ref sort_key_of(plan_ref expr)
{
    struct plan_sort_key key = {.expr = expr};
    return exec_test_object(&fixture, &key, sizeof key);
}

/* AggFanout, Sort with combine on every column but STATE, and Aggregate, over n_keys copies of the name. */
static plan_ref fan_plan(plan_ref input_node, uint32_t n_keys, uint32_t n_items, const plan_ref *items)
{
    static uint32_t tags[WIDE_KEYS + PLAN_FANOUT_COLUMNS + FAN_PAGED];
    static plan_ref keys[WIDE_KEYS];
    static plan_ref sort_keys[WIDE_KEYS + PLAN_FANOUT_STATE];
    for (uint32_t i = 0; i < WIDE_KEYS + PLAN_FANOUT_COLUMNS + FAN_PAGED; i++) tags[i] = PLAN_TYPE_ANY_TAGS;
    for (uint32_t i = 0; i < n_keys; i++) keys[i] = exec_test_col(&fixture, 0);
    for (uint32_t i = 0; i < n_keys + PLAN_FANOUT_STATE; i++) sort_keys[i] = sort_key_of(exec_test_col(&fixture, i));
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, n_keys, keys),
                                    .functions = exec_test_list(&fixture, n_items, items)};
    uint32_t n_fan = n_keys + PLAN_FANOUT_COLUMNS;
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGG_FANOUT, input_node, &params, sizeof params, n_fan, tags);
    struct plan_sort sort = {.keys = exec_test_list(&fixture, n_keys + PLAN_FANOUT_STATE, sort_keys),
                             .combine = exec_test_object(&fixture, &params, sizeof params)};
    node = exec_test_node(&fixture, PLAN_OP_SORT, node, &sort, sizeof sort, n_fan, tags);
    struct plan_node *pinned = nullptr;
    if (plan_node_pin(&fixture.arena, node, &pinned) != CN_OK) return 0;
    pinned->flags |= PLAN_NODE_SORT_COMBINE;
    plan_node_unpin(&fixture.arena, node);
    node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, node, &params, sizeof params, n_keys + n_items, tags);
    return exec_test_result(&fixture, node, n_keys + n_items, tags);
}

/* cnt0, sum(x), sum(DISTINCT x), cnt1(x), dot(x,x), dot(DISTINCT x,x), lst(x), wide, wide. */
static void fan_items(const uint32_t *ids, plan_ref *items)
{
    plan_ref x_col = exec_test_col(&fixture, 1);
    const plan_ref squares[] = {x_col, x_col};
    items[0] = item(ids[0], 0, nullptr, false);
    items[1] = item(ids[1], 1, &x_col, false);
    items[2] = item(ids[1], 1, &x_col, true);
    items[3] = item(ids[3], 1, &x_col, false);
    items[4] = item(ids[2], 2, squares, false);
    items[5] = item(ids[2], 2, squares, true);
    items[6] = item(ids[4], 1, &x_col, false);
    items[7] = item(ids[5], 0, nullptr, false);
    items[8] = item(ids[5], 0, nullptr, false);
}

static void fan_expected(char *out, size_t cap, uint32_t groups, uint32_t n_keys, bool long_names)
{
    size_t len = 0;
    out[0] = 0;
    for (uint32_t group = 0; group < groups; group++) {
        for (uint32_t key = 0; key < n_keys; key++) {
            len += (size_t)snprintf(out + len, cap - len, "g%04u", group);
            for (uint32_t pad = long_names ? 5 : NAME_LEN; pad < NAME_LEN; pad++) out[len++] = 'x';
            out[len++] = ',';
        }
        len += (size_t)snprintf(out + len, cap - len, "3,15,11,3,81,65,7,3,3;");
    }
}

static void fanout_body(void *, uint32_t, int *failed)
{
    static char want[FAN_GROUPS * (4 * (NAME_LEN + 1) + 64)];
    static char got[sizeof want];
    uint32_t batches = 0;
    uint32_t parks = 0;
    plan_ref items[FAN_ITEMS] = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t ids[] = {agg_register("cnt0", &cntm_vt, 0), agg_register("tsum", &summ_vt, 1),
                            agg_register("dot", &summ_vt, 2),  agg_register("cnt1", &cntm_vt, 1),
                            agg_register("lst", &lst_vt, 1),   agg_register("wide", &wide_vt, 0)};
    for (uint32_t i = 0; i < 6; i++) CN_CHECK(ids[i] != UINT32_MAX);
    fan_items(ids, items);
    uint32_t slabs = tmp_test_slabs(&fixture.base);

    /* Interleaved groups are sorted and combined. Fixed states past the inline bound go as large values. */
    plan_ref root = fan_plan(fan_input(FAN_GROUPS, false), 1, FAN_ITEMS, items);
    fan_expected(want, sizeof want, FAN_GROUPS, 1, false);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(rows_parked(root, 16, got, sizeof got, &parks, false) == CN_OK && strcmp(got, want) == 0 && parks > 0);

    /* Four 990-byte keys make the records too long to combine in place, so they have to go through the side stream
     * (kept across parks after every turn) and the sorter's merges among them. */
    root = fan_plan(fan_input(LONG_GROUPS, true), 4, FAN_ITEMS, items);
    fan_expected(want, sizeof want, LONG_GROUPS, 4, true);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(rows_parked(root, 16, got, sizeof got, &parks, false) == CN_OK && strcmp(got, want) == 0 && parks > 0);
    CN_CHECK(rows_parked(root, 16, got, sizeof got, &parks, true) == CN_OK && strcmp(got, want) == 0 && parks > 0);

    /* 600 keys: the fanout rows are wide, with their keys and state past column 511 in the overflow body. */
    root = fan_plan(fan_input(WIDE_GROUPS, false), WIDE_KEYS, FAN_ITEMS, items);
    fan_expected(want, sizeof want, WIDE_GROUPS, WIDE_KEYS, false);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK && strcmp(got, want) == 0);
    CN_CHECK(rows_parked(root, 16, got, sizeof got, &parks, false) == CN_OK && strcmp(got, want) == 0 && parks > 0);

    /* Without a key: one row over all input, and the empty-aggregate row over none. */
    root = fan_plan(fan_input(1, false), 0, FAN_ITEMS, items);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "3,15,11,3,81,65,7,3,3;") == 0);
    root = fan_plan(fan_input(0, false), 0, FAN_ITEMS, items);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "0,-,-,0,-,-,-,0,0;") == 0);

    /* only a collecting item */
    plan_ref x_col = exec_test_col(&fixture, 1);
    plan_ref only = item(ids[3], 1, &x_col, true);
    CN_CHECK(exec_test_rows(&fixture, fan_plan(fan_input(3, false), 1, 1, &only), 40, got, sizeof got, &batches) ==
             CN_OK);
    CN_CHECK(strcmp(got, "g0000,2;g0001,2;g0002,2;") == 0);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_fanout_ops)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, fanout_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

enum : uint32_t { COL_ITEMS = 6, COL_TEXT = 4096 };

static plan_ref cell_float(double v)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = v});
}

static plan_ref cell_null(void)
{
    return exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_NULL});
}

static uint32_t builtin(const char *name, uint32_t argc)
{
    const struct func_entry *found = nullptr;
    const struct exec_funcs *funcs = fixture.ctx.funcs;
    if (exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(funcs, found);
}

/* The argument of each item: the input column, or the same value read through [x][0], which is not a column. */
static plan_ref col_arg(bool column)
{
    plan_ref x = exec_test_col(&fixture, 0);
    if (column) return x;
    plan_ref list = exec_test_expr(&fixture, PLAN_EXPR_LIST, 0, 0, 0, 1, x);
    return exec_test_expr(&fixture, PLAN_EXPR_INDEX, 0, 0, 0, 2, list, exec_test_int(&fixture, 0));
}

/* One row count(*) for min and max and collect, and sum and avg when numeric, over the cells in the input set; */
static plan_ref col_plan(const plan_ref *cells, uint32_t n, bool column, bool numeric)
{
    static const char *const numeric_names[COL_ITEMS] = {"count", "sum", "avg", "min", "max", "collect"};
    static const char *const other_names[] = {"count", "min", "max", "collect"};
    const char *const *names = numeric ? numeric_names : other_names;
    uint32_t n_items = numeric ? COL_ITEMS : 4;
    plan_ref arg = col_arg(column);
    plan_ref items[COL_ITEMS] = {0};
    uint32_t tags[COL_ITEMS] = {0};
    for (uint32_t i = 0; i < n_items; i++) {
        items[i] = item(builtin(names[i], 1), 1, &arg, false);
        tags[i] = UINT32_MAX;
    }
    static const uint32_t in_tags[] = {UINT32_MAX};
    struct plan_aggregate params = {.functions = exec_test_list(&fixture, n_items, items)};
    plan_ref input = exec_test_values(&fixture, n, 1, cells, in_tags);
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input, &params, sizeof params, n_items, tags);
    return exec_test_result(&fixture, node, n_items, tags);
}

static void col_args_body(void *, uint32_t, int *failed)
{
    static char column[COL_TEXT], expr[COL_TEXT];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    plan_ref ints[] = {exec_test_int(&fixture, 3), exec_test_int(&fixture, -7), exec_test_int(&fixture, 0),
                       exec_test_int(&fixture, 12), exec_test_int(&fixture, 3)};
    plan_ref floats[] = {cell_float(1.5), cell_float(NAN),   cell_float(-0.0),
                         cell_float(0.0), cell_float(-2.25), cell_float(INFINITY)};
    plan_ref zeros[] = {cell_float(-0.0), cell_float(0.0), cell_float(-0.0), cell_float(0.0)};
    plan_ref mixed[] = {exec_test_int(&fixture, 4), cell_float(2.5), cell_null(), exec_test_int(&fixture, -1),
                        cell_float(-0.0)};
    plan_ref nulls[] = {cell_null(), cell_null()};
    plan_ref strings[] = {exec_test_str(&fixture, "b"), exec_test_str(&fixture, "a"), exec_test_str(&fixture, "c"),
                          exec_test_str(&fixture, "a")};
    plan_ref kinds[] = {exec_test_str(&fixture, "b"), exec_test_int(&fixture, 3), exec_test_str(&fixture, "a"),
                        cell_null()};
    const struct {
        const plan_ref *cells;
        uint32_t n;
        bool numeric;
    } sets[] = {{ints, 5, true},  {floats, 6, true},   {zeros, 4, true}, {mixed, 5, true},
                {nulls, 2, true}, {strings, 4, false}, {kinds, 4, false}};
    const uint32_t n_sets = (uint32_t)(sizeof sets / sizeof sets[0]);
    for (uint32_t s = 0; s < n_sets; s++) {
        cn_status a = exec_test_rows(&fixture, col_plan(sets[s].cells, sets[s].n, true, sets[s].numeric), 40, column,
                                     COL_TEXT, &batches);
        cn_status b = exec_test_rows(&fixture, col_plan(sets[s].cells, sets[s].n, false, sets[s].numeric), 40, expr,
                                     COL_TEXT, &batches);
        CN_CHECK(a == CN_OK && b == CN_OK && strcmp(column, expr) == 0);
    }
    CN_CHECK(exec_test_close(&fixture));
}

static struct exec_test_sink reference;

static void identity_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.seed = 827;
    plan_ref two = exec_test_int(&fixture, 2);
    plan_ref random = exec_test_expr(&fixture, PLAN_EXPR_CALL, 0, builtin("rand", 0), 0, 0);
    plan_ref cells[] = {exec_test_int(&fixture, 1), cell_float(1.0), two,
                        exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_ADD, 0, 0, 2, two, random)};
    plan_ref root = col_plan(cells, 4, true, true);
    plan_ref zero = exec_test_int(&fixture, 0);
    plan_ref bad[] = {
        exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_DIV, 0, 0, 2, cells[0], zero),
        exec_test_expr(&fixture, PLAN_EXPR_ARITH, PLAN_ARITH_SUB, 0, 0, 2, exec_test_str(&fixture, "x"), zero)};
    const uint32_t tags[] = {UINT32_MAX};
    plan_ref error = exec_test_result(&fixture, exec_test_values(&fixture, 2, 1, bad, tags), 1, tags);
    const uint64_t starts[] = {0, (1ull << 32) - 2, (1ull << 63) - 2};
    for (uint32_t j = 0; j < 3; j++) {
        fixture.ctx.identity_start = starts[j];
        for (uint32_t grant = 16; grant <= 40; grant++) {
            struct exec_stmt stmt;
            CN_CHECK(exec_stmt_open(&stmt, &fixture.ctx, root, grant) == CN_OK);
            cn_status status = CN_OK;
            while (status == CN_OK) status = exec_stmt_turn(&stmt);
            CN_CHECK(status == CN_PENDING);
            mem_slab slab;
            CN_CHECK(exec_result_take(&stmt, &slab) == CN_OK);
            struct exec_batch *batch = slab.ptr;
            CN_CHECK(batch->rows == 1 && batch->morsel == starts[j] && batch->batch == starts[j]);
            struct exec_test_sink got = {.base = {exec_test_sink_write}};
            for (uint32_t i = 0; i < batch->n_cols; i++) {
                val_ref value;
                exec_cell_get(batch, i, 0, &value);
                if (i == 3) CN_CHECK(value.tag == FMT_TAG_INTEGER && value.u.i == 1);
                if (i == 5) CN_CHECK(value.tag == FMT_TAG_LIST);
                CN_CHECK(val_encode(&value, &got.base) == CN_OK);
            }
            if (reference.len == 0) reference = got;
            CN_CHECK(got.len == reference.len && memcmp(got.buf, reference.buf, got.len) == 0);
            exec_batch_unref(fixture.ctx.lobs, batch);
            mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
            exec_stmt_close(&stmt);
            char text[32];
            uint32_t batches = 0;
            CN_CHECK(exec_test_rows(&fixture, error, grant, text, sizeof text, &batches) == CN_ERR_ARGUMENT);
        }
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_identity_any_n)
{
    reference.len = 0;
    for (uint32_t n = 1; n <= 16; n *= 4) {
        CN_CHECK(exec_test_start_n(&fixture, 0, n) == CN_OK);
        bool ok = exec_test_run(&fixture, identity_body);
        exec_test_stop(&fixture);
        CN_CHECK(ok);
    }
}

CN_TEST(u_exec_agg_column_args)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, col_args_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Keyless count(*), count(x), sum(x), avg(x), min(x) and max(x) over input, whose column 1 is x and column 0 a flag.
 * filtered keeps the rows whose flag is 1, so the batches carry a selection vector. */
static plan_ref fixed_plan(plan_ref input, const uint32_t *in_tags, bool filtered)
{
    plan_ref flag = exec_test_col(&fixture, 0);
    plan_ref x_col = exec_test_col(&fixture, 1);
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr, false), item(builtin("count", 1), 1, &x_col, false),
                              item(builtin("sum", 1), 1, &x_col, false),    item(builtin("avg", 1), 1, &x_col, false),
                              item(builtin("min", 1), 1, &x_col, false),    item(builtin("max", 1), 1, &x_col, false)};
    if (filtered) {
        plan_ref keep =
            exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_GT, 0, 0, 2, flag, exec_test_int(&fixture, 0));
        struct plan_filter filter = {.predicate = keep};
        input = exec_test_node(&fixture, PLAN_OP_FILTER, input, &filter, sizeof filter, 2, in_tags);
    }
    struct plan_aggregate params = {.functions = exec_test_list(&fixture, 6, items)};
    uint32_t tags[6];
    for (uint32_t i = 0; i < 6; i++) tags[i] = UINT32_MAX;
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input, &params, sizeof params, 6, tags);
    return exec_test_result(&fixture, node, 6, tags);
}

enum : uint32_t { FIX_ROWS = 2000, FIX_SETS = 8 };
enum : uint32_t { FIX_NULL, FIX_ONE, FIX_MANY, FIX_WRAP, FIX_EXTREMES, FIX_ZERO_UP, FIX_ZERO_DOWN, FIX_NAN };
static const uint32_t fixed_rows[FIX_SETS] = {5, 1, FIX_ROWS, 3, 4, 4, 4, 3};

/* The argument x of row i in data set: integers (wrapping sums, extremes, nulls) or floats (signed zeros, a NaN). */
static plan_ref fixed_cell(uint32_t set, uint32_t i)
{
    static const int64_t wrap[] = {INT64_MAX, 10, -20};
    static const int64_t extremes[] = {INT64_MIN, INT64_MAX, 0, -1};
    static const double zero_up[] = {0.0, -0.0, 2.5, -0.0};
    static const double zero_down[] = {-0.0, 0.0, -2.5, 0.0};
    static const double with_nan[] = {1.0, NAN, -3.0};
    switch (set) {
    case FIX_NULL: return cell_null();
    case FIX_ONE: return exec_test_int(&fixture, 42);
    case FIX_MANY: return i % 5 == 0 ? cell_null() : exec_test_int(&fixture, (int64_t)i * 37 - 1000);
    case FIX_WRAP: return exec_test_int(&fixture, wrap[i]);
    case FIX_EXTREMES: return exec_test_int(&fixture, extremes[i]);
    case FIX_ZERO_UP: return cell_float(zero_up[i]);
    case FIX_ZERO_DOWN: return cell_float(zero_down[i]);
    default: return cell_float(with_nan[i]);
    }
}

static void fixed_equal_body(void *, uint32_t, int *failed)
{
    static plan_ref cells[2 * FIX_ROWS];
    static char fixed[COL_TEXT], cell[COL_TEXT];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static const double values[] = {0x1p1000, -0.0, 0x1p-1074, -0x1p1000, 1.25, -2.0, 0.0, 0x1p-70};
    for (uint32_t i = 0; i < FIX_ROWS; i++) cells[i] = cell_float(values[i % 8]);
    plan_ref col = exec_test_col(&fixture, 0);
    const char *names[] = {"count", "sum", "avg", "min", "max"};
    plan_ref items[5];
    uint32_t tags[5];
    for (uint32_t i = 0; i < 5; i++) {
        items[i] = item(builtin(names[i], 1), 1, &col, false);
        tags[i] = PLAN_TYPE_ANY_TAGS;
    }
    struct plan_aggregate params = {.functions = exec_test_list(&fixture, 5, items)};
    for (uint32_t i = 0; i < 2; i++) {
        uint32_t tag = i ? 1u << FMT_TAG_FLOAT : PLAN_TYPE_ANY_TAGS;
        plan_ref input = exec_test_values(&fixture, FIX_ROWS, 1, cells, &tag);
        plan_ref agg = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input, &params, sizeof params, 5, tags);
        CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, agg, 5, tags), 40, i ? fixed : cell, COL_TEXT,
                                &batches) == CN_OK);
    }
    CN_CHECK(cell[0] && strcmp(fixed, cell) == 0);
    for (uint32_t set = 0; set < FIX_SETS; set++) {
        const bool is_float = set == FIX_ZERO_UP || set == FIX_ZERO_DOWN || set == FIX_NAN;
        const uint32_t n = fixed_rows[set];
        for (uint32_t i = 0; i < n; i++) {
            cells[2 * i] = exec_test_int(&fixture, i % 3 == 0);
            cells[2 * i + 1] = fixed_cell(set, i);
        }
        const uint32_t fixed_tags[] = {1u << FMT_TAG_INTEGER, 1u << (is_float ? FMT_TAG_FLOAT : FMT_TAG_INTEGER)};
        const uint32_t cell_tags[] = {1u << FMT_TAG_INTEGER, PLAN_TYPE_ANY_TAGS};
        plan_ref fixed_in = exec_test_values(&fixture, n, 2, cells, fixed_tags);
        plan_ref cell_in = exec_test_values(&fixture, n, 2, cells, cell_tags);
        for (uint32_t filtered = 0; filtered < 2; filtered++) {
            if (filtered != 0 && set != FIX_MANY) continue;
            cn_status a = exec_test_rows(&fixture, fixed_plan(fixed_in, fixed_tags, filtered != 0), 40, fixed, COL_TEXT,
                                         &batches);
            cn_status b =
                exec_test_rows(&fixture, fixed_plan(cell_in, cell_tags, filtered != 0), 40, cell, COL_TEXT, &batches);
            CN_CHECK(a == CN_OK && b == CN_OK && strcmp(fixed, cell) == 0);
        }
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_fixed_equal)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, fixed_equal_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A step of wait_once gives CN_WAIT at its first call with the row unchanged. After that, the row is added to the
 * sum. */
static uint32_t wait_calls;

static void wait_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, 8);
}

static cn_status wait_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t)
{
    if (wait_calls++ == 0) return CN_WAIT;
    (*(int64_t *)(void *)state) += args[0].u.i;
    return CN_OK;
}

static cn_status wait_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = *(const int64_t *)(const void *)state};
    return CN_OK;
}

static const struct exec_agg_vtab wait_vt = {
    .state_bytes = 8, .init = wait_init, .step = wait_step, .finalize = wait_finalize, .empty = cnt_empty};

/* count(*), which steps the batch as a whole, and wait_once(x) in one keyless aggregate. The push returns CN_WAIT in
 * the middle of the batch, and the resume must not step count(*) again. */
static void fixed_resume_body(void *, uint32_t, int *failed)
{
    static char got[COL_TEXT];
    uint32_t batches = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t wait = agg_register("waity", &wait_vt, 1);
    CN_CHECK(wait != UINT32_MAX);
    wait_calls = 0;
    const plan_ref cells[] = {exec_test_int(&fixture, 4), exec_test_int(&fixture, 7), exec_test_int(&fixture, 9)};
    const uint32_t in_tags[] = {1u << FMT_TAG_INTEGER};
    plan_ref input = exec_test_values(&fixture, 3, 1, cells, in_tags);
    plan_ref x_col = exec_test_col(&fixture, 0);
    const plan_ref items[] = {item(builtin("count", 0), 0, nullptr, false), item(wait, 1, &x_col, false)};
    struct plan_aggregate params = {.functions = exec_test_list(&fixture, 2, items)};
    const uint32_t tags[] = {UINT32_MAX, UINT32_MAX};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, input, &params, sizeof params, 2, tags);
    plan_ref root = exec_test_result(&fixture, node, 2, tags);
    CN_CHECK(exec_test_rows(&fixture, root, 40, got, sizeof got, &batches) == CN_OK);
    CN_CHECK(strcmp(got, "3,20;") == 0);
    CN_CHECK(wait_calls == 4);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_fixed_resume)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, fixed_resume_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* The step_fixed of each function against its step over the same rows, from one init: the bytes of both states are
 * compared. took is what step_fixed must answer. When it declines, its state must still be the initial one. */
enum : uint32_t { STATE_CAP = 4096 };
static uint8_t state_row[STATE_CAP], state_fixed[STATE_CAP], state_init[STATE_CAP];

static uint64_t bits_of(double value)
{
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static const struct exec_agg_vtab *vtab_of(const char *name, uint32_t argc)
{
    const struct func_entry *found = nullptr;
    if (exec_func_find(fixture.ctx.funcs, 1, (cn_slice){(const uint8_t *)name, strlen(name)}, argc, &found) != CN_OK)
        return nullptr;
    return found->impl;
}

static bool fixed_match(const struct exec_agg_vtab *vt, uint32_t argc, const uint64_t *values, const uint64_t *valid,
                        const uint16_t *rows, uint32_t n, uint8_t tag, bool expect)
{
    memset(state_row, 0, vt->state_bytes);
    vt->init(&fixture.ctx, state_row);
    memcpy(state_fixed, state_row, vt->state_bytes);
    memcpy(state_init, state_row, vt->state_bytes);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t row = rows != nullptr ? rows[i] : i;
        val_ref arg = {.tag = FMT_TAG_NULL};
        if (values != nullptr && ((valid[row / 64] >> (row % 64)) & 1) != 0) {
            arg.tag = tag;
            if (tag == FMT_TAG_FLOAT)
                memcpy(&arg.u.f, &values[row], sizeof arg.u.f);
            else
                arg.u.i = (int64_t)values[row];
        }
        if (vt->step(&fixture.ctx, state_row, &arg, argc) != CN_OK) return false;
    }
    const bool took = vt->step_fixed(state_fixed, values, valid, rows, n, tag);
    if (took != expect) return false;
    return memcmp(state_fixed, took ? state_row : state_init, vt->state_bytes) == 0;
}

static void fixed_step_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const struct exec_agg_vtab *vts[] = {vtab_of("count", 0), vtab_of("count", 1), vtab_of("sum", 1),
                                         vtab_of("avg", 1),   vtab_of("min", 1),   vtab_of("max", 1)};
    const uint32_t argcs[] = {0, 1, 1, 1, 1, 1};
    const uint64_t ints[] = {5, 0, (uint64_t)-3, (uint64_t)INT64_MAX, 7};
    const uint64_t ints_valid[] = {0x1D};
    const uint64_t extremes[] = {(uint64_t)INT64_MIN, (uint64_t)INT64_MAX, 0, (uint64_t)-1};
    const uint64_t extremes_valid[] = {0xF};
    const uint64_t zeros[] = {bits_of(0.0), bits_of(-0.0), bits_of(2.5), bits_of(-0.0), bits_of(0.0)};
    const uint64_t zeros_valid[] = {0x1F};
    const uint64_t with_nan[] = {bits_of(1.0), bits_of(NAN), bits_of(2.0)};
    const uint64_t nan_valid[] = {0x7};
    const uint64_t nulls_valid[] = {0};
    const uint16_t picked[] = {0, 2, 4};
    for (uint32_t v = 0; v < 6; v++) {
        CN_CHECK(vts[v] != nullptr);
        const bool star = argcs[v] == 0;
        const bool best = v >= 4;
        const uint64_t *none = nullptr;
        CN_CHECK(fixed_match(vts[v], argcs[v], star ? none : ints, star ? none : ints_valid, nullptr, 5,
                             FMT_TAG_INTEGER, true));
        CN_CHECK(fixed_match(vts[v], argcs[v], star ? none : ints, star ? none : ints_valid, picked, 3, FMT_TAG_INTEGER,
                             true));
        CN_CHECK(fixed_match(vts[v], argcs[v], star ? none : ints, star ? none : nulls_valid, nullptr, 5,
                             FMT_TAG_INTEGER, true));
        CN_CHECK(fixed_match(vts[v], argcs[v], star ? none : extremes, star ? none : extremes_valid, nullptr, 4,
                             FMT_TAG_INTEGER, true));
        CN_CHECK(fixed_match(vts[v], argcs[v], star ? none : zeros, star ? none : zeros_valid, nullptr, 5,
                             FMT_TAG_FLOAT, true));
        CN_CHECK(fixed_match(vts[v], argcs[v], star ? none : with_nan, star ? none : nan_valid, nullptr, 3,
                             FMT_TAG_FLOAT, !best));
    }
    for (uint32_t v = 4; v < 6; v++) {
        const val_ref text = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"a", 1}};
        memset(state_row, 0, vts[v]->state_bytes);
        vts[v]->init(&fixture.ctx, state_row);
        CN_CHECK(vts[v]->step(&fixture.ctx, state_row, &text, 1) == CN_OK);
        memcpy(state_init, state_row, vts[v]->state_bytes);
        CN_CHECK(!vts[v]->step_fixed(state_row, ints, ints_valid, nullptr, 5, FMT_TAG_INTEGER));
        CN_CHECK(memcmp(state_row, state_init, vts[v]->state_bytes) == 0);
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_fixed_step)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, fixed_step_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* exec_reduce_dense on 1,024 floats against the row steps, state byte for state byte: wide exponents and subnormals,
 * 1,024 of the largest significand at one exponent, a batch it refuses for an infinity, which must leave the states as
 * they were, exponents within 10 of each other but for a few, as integers and one by one, then zeros of both signs and
 * equal values, then zeros alone: the minimum and maximum keep the row steps' choice of bits. The last round puts the
 * window's floor at a limb's top bit (exponent 1482), with the largest significands, both signs. */
static void reduce_dense_body(void *, uint32_t, int *failed)
{
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    static uint64_t values[1024];
    static uint8_t dense[REDUCE_MAX + 1][STATE_CAP], rows[REDUCE_MAX + 1][STATE_CAP];
    const char *names[] = {nullptr, "count", "sum", "avg", "min", "max"};
    uint64_t seed = 7;
    for (uint32_t round = 0; round < 7; round++) {
        uint8_t *states[REDUCE_MAX + 1] = {0};
        for (uint32_t k = REDUCE_COUNT; k <= REDUCE_MAX; k++) {
            const struct exec_agg_vtab *vt = vtab_of(names[k], 1);
            CN_CHECK(vt != nullptr);
            memset(dense[k], 0, vt->state_bytes);
            vt->init(&fixture.ctx, dense[k]);
            memcpy(rows[k], dense[k], vt->state_bytes);
            states[k] = dense[k];
        }
        for (uint32_t i = 0; i < 1024; i++) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            const uint64_t exponent = round == 1   ? 1500
                                      : round == 3 ? 1020 + (seed >> 20) % 11 - (i % 100 == 0) * 40
                                      : round == 6 ? 1482 - (i % 7 == 0) * (i % 30)
                                                   : (seed >> 20) % 2047;
            const uint64_t significand = round == 1 || round == 6 ? (1ull << 52) - 1 : seed >> 12;
            values[i] = (seed & 1ull << 63) | exponent << 52 | significand;
        }
        if (round == 2) values[700] = bits_of(INFINITY);
        const double ties[] = {0.0, -0.0, 1.5, -1.5};
        for (uint32_t i = 0; (round == 4 || round == 5) && i < 1024; i++)
            values[i] = bits_of(ties[(i * 7 + i / 3) % (round == 4 ? 4 : 2)]);
        CN_CHECK(exec_reduce_dense(states, values, 1024, FMT_TAG_FLOAT) == (round != 2));
        for (uint32_t k = REDUCE_COUNT; round != 2 && k <= REDUCE_MAX; k++) {
            const struct exec_agg_vtab *vt = vtab_of(names[k], 1);
            for (uint32_t i = 0; i < 1024; i++) {
                val_ref arg = {.tag = FMT_TAG_FLOAT};
                memcpy(&arg.u.f, &values[i], 8);
                CN_CHECK(vt->step(&fixture.ctx, rows[k], &arg, 1) == CN_OK);
            }
        }
        for (uint32_t k = REDUCE_COUNT; k <= REDUCE_MAX; k++)
            CN_CHECK(memcmp(dense[k], rows[k], vtab_of(names[k], 1)->state_bytes) == 0);
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_reduce_dense)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, reduce_dense_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* g, then n times collect(x), over two groups of rows values, at most 200. */
static plan_ref plan_lists(uint32_t n, uint32_t rows)
{
    static plan_ref cells[800], items[FAN_PAGED * 2];
    static uint32_t tags[FAN_PAGED * 2 + 1];
    for (uint32_t i = 0; i < 2 * rows; i++) {
        cells[2 * i] = exec_test_int(&fixture, i / rows);
        cells[2 * i + 1] = exec_test_int(&fixture, i);
    }
    plan_ref key = exec_test_col(&fixture, 0), x_col = exec_test_col(&fixture, 1);
    for (uint32_t i = 0; i < n; i++) items[i] = item(builtin("collect", 1), 1, &x_col, false);
    for (uint32_t i = 0; i <= n; i++) tags[i] = PLAN_TYPE_ANY_TAGS;
    struct plan_aggregate params = {.keys = exec_test_list(&fixture, 1, &key),
                                    .functions = exec_test_list(&fixture, n, items)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_AGGREGATE, exec_test_values(&fixture, 2 * rows, 2, cells, tags),
                                   &params, sizeof params, n + 1, tags);
    return exec_test_result(&fixture, node, n + 1, tags);
}

/* A page refused at any call, also where a parked state is read back: the same rows, or the statement ends. */
static void refused_body(void *, uint32_t, int *failed)
{
    static char want[64 * GROUPS], got[64 * GROUPS];
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    const uint32_t ids[] = {agg_register("cnt0", &cntm_vt, 0), agg_register("tsum", &summ_vt, 1),
                            agg_register("dot", &summ_vt, 2),  agg_register("cnt1", &cntm_vt, 1),
                            agg_register("lst", &lst_vt, 1),   agg_register("wide", &wide_vt, 0)};
    plan_ref items[FAN_PAGED] = {0};
    fan_items(ids, items);
    for (uint32_t i = FAN_ITEMS; i < FAN_PAGED; i++) items[i] = items[FAN_ITEMS - 1];
    const struct {
        plan_ref root;
        enum exec_refusing source;
        uint32_t grant;
        bool ends; /* some refusals end the statement after it was opened */
        bool parked;
    } cases[] = {
        {plan(GROUPS, false, ids), REFUSE_AGG, 16, false, true},
        {plan_big(agg_register("big", &big_vt, 0)), REFUSE_AGG, 16, true, true},
        {plan_col(GROUPS, agg_register("col", &col_vt, 1), UINT32_MAX), REFUSE_AGG, 16, true, true},
        {fan_plan(fan_input(3, false), 1, FAN_PAGED, items), REFUSE_AGG, 40, true, false},
        {plan_lists(3, 200), REFUSE_OUT, 40, true, false}, /* past an inline value */
        {plan_lists(FAN_PAGED * 2, 60), REFUSE_AGG, 40, true, false},
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint32_t parks = 0, same = 0, ended = 0;
        CN_CHECK(rows_parked(cases[i].root, cases[i].grant, want, sizeof want, &parks, cases[i].parked) == CN_OK);
        CN_CHECK((parks > 0 || !cases[i].parked) && want[0] != 0 && strchr(want, '?') == nullptr);
        for (uint32_t at = 0; exec_refuse_next(cases[i].source, &at, 4);) {
            cn_status status = rows_parked(cases[i].root, cases[i].grant, got, sizeof got, &parks, cases[i].parked);
            CN_CHECK(status == CN_OK || status == CN_ERR_NO_FRAME || status == CN_ERR_MEMORY_LIMIT);
            CN_CHECK(status != CN_OK || strcmp(got, want) == 0);
            same += status == CN_OK;
            ended += status == CN_ERR_MEMORY_LIMIT;
        }
        CN_CHECK(same > 0 && (ended > 0) == cases[i].ends);
    }
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_agg_refused)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, refused_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
