/* ANALYZE through exec over a real delta, transaction manager and store: the rows that it writes to KS_HIST, and a
 * second run that deletes and puts the same keys in one statement. */
#include <string.h>

#include "exec_internal.h"
#include "opt.h"
#include "opt_internal.h"
#include "store_internal.h"
#include "txn_test.h"

#include "cn_test.h"

enum : uint64_t { G = 100 };

struct an_test {
    struct txn_test txn;
    _Atomic uint32_t cancel;
    struct plan_arena arena;
    struct val_ctx vals;
    struct exec_ctx ctx;
};

static struct an_test an_fixture;

static cn_status an_commit(struct ckpt *ckpt, struct txn *txn, struct sch_wait_desc *)
{
    return txn_test_publish((struct txn_test *)(void *)ckpt, txn);
}

/* A body runs in one turn, so it waits for a task on another worker by spinning. */
static void spin(const struct sch_wait_desc *wait)
{
    while (atomic_load_explicit(wait->word, memory_order_acquire) == wait->value) cn_test_yield();
}

static struct txn *begin_stmt(struct an_test *test)
{
    struct txn *txn = nullptr;
    uint32_t stmt_no = 0;
    if (txn_begin(test->txn.mgr, 0, nullptr, 1, &txn) != CN_OK) return nullptr;
    if (txn_stmt_begin(txn, true, &stmt_no) != CN_OK || store_stmt_open(txn, &test->ctx.run) != CN_OK) return nullptr;
    return txn;
}

static bool end_commit(struct an_test *test, struct txn *txn)
{
    return txn_stmt_end(txn, CN_OK) == CN_OK && txn_test_commit(&test->txn, txn) == CN_OK;
}

static uint64_t name_id(struct txn *txn, uint8_t kind, const char *name)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const val_ref val = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)name, strlen(name)}};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_n(txn, &wst, &wait, FMT_KS_NAMES, kind, 0, 0, &val, 1, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static uint64_t set_id(struct txn *txn, const uint64_t *ids, uint32_t n)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    cn_status status = CN_OK;
    while ((status = store_intern_set(txn, &wst, &wait, FMT_NAME_LABEL_SET, ids, n, &id)) == CN_WAIT) spin(&wait);
    return status == CN_OK ? id : 0;
}

static uint64_t node(struct txn *txn, uint64_t set)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    return store_node_create(txn, &wst, &wait, G, set, &id) == CN_OK ? id : 0;
}

static bool rel(struct txn *txn, uint64_t src, uint64_t type, uint64_t dst)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    uint64_t id = 0;
    return store_rel_create(txn, &wst, &wait, G, src, type, dst, &id) == CN_OK;
}

static bool prop_value(struct txn *txn, uint64_t owner, uint64_t key, const val_ref *value)
{
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    const struct store_owner who = {.kind = FMT_TAG_NODE, .graph = G, .node = owner};
    cn_status status = CN_OK;
    while ((status = store_prop_set(txn, &wst, &wait, &who, key, value)) == CN_WAIT) spin(&wait);
    return status == CN_OK;
}

static bool prop(struct txn *txn, uint64_t owner, uint64_t key, int64_t value)
{
    return prop_value(txn, owner, key, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = value});
}

enum : uint32_t { BIG_LEN = 5000 };
static uint8_t big[BIG_LEN];

/* The key of a string of the first len bytes of big, by the 40-byte prefix that the histogram keeps. */
struct prefix_sink {
    struct val_sink base;
    uint8_t bytes[OPT_KEY_PREFIX];
    uint32_t len;
};

static cn_status prefix_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct prefix_sink *out = (struct prefix_sink *)sink;
    uint32_t take = n < OPT_KEY_PREFIX - out->len ? n : OPT_KEY_PREFIX - out->len;
    memcpy(out->bytes + out->len, bytes, take);
    out->len += take;
    return CN_OK;
}

static plan_ref object(struct an_test *test, const void *bytes, uint32_t n)
{
    plan_ref ref = 0;
    void *pinned = nullptr;
    if (plan_arena_alloc(&test->arena, n, &ref) != CN_OK || plan_arena_pin(&test->arena, ref, &pinned) != CN_OK)
        return 0;
    memcpy(pinned, bytes, n);
    plan_arena_unpin(&test->arena, ref);
    return ref;
}

/* A node of one integer column. */
static plan_ref plan_node(struct an_test *test, uint16_t kind, plan_ref child, plan_ref params)
{
    const struct plan_column column = {
        .type = {.tags = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_NULL, .flags = PLAN_TYPE_NULLABLE},
        .kind = PLAN_COL_VALUE};
    plan_ref ref = 0, columns = 0;
    if (plan_list_append(&test->arena, &columns, object(test, &column, sizeof column)) != CN_OK) return 0;
    struct plan_node *pinned = nullptr;
    if (plan_node_new(&test->arena, kind, &ref) != CN_OK) return 0;
    if (child != 0 && plan_node_child_add(&test->arena, ref, child) != CN_OK) return 0;
    if (plan_node_pin(&test->arena, ref, &pinned) != CN_OK) return 0;
    pinned->params = params;
    pinned->columns = columns;
    plan_node_unpin(&test->arena, ref);
    return ref;
}

struct const_sink {
    struct val_sink base;
    uint8_t bytes[16];
    uint32_t len;
};

static cn_status const_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct const_sink *out = (struct const_sink *)sink;
    if (n > sizeof out->bytes - out->len) return CN_ERR_ARGUMENT;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* A Result over an Analyze of G over one row of the integer 1, run to its end in its own statement and committed. */
static cn_status analyze(struct an_test *test)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return CN_ERR_INTERNAL;
    struct const_sink sink = {.base.write = const_write};
    CN_TRY(val_encode(&(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 1}, &sink.base));
    plan_ref bytes = object(test, sink.bytes, sink.len), row = 0, rows = 0, columns = 0;
    const struct plan_expr constant = {.kind = PLAN_EXPR_CONST, .arg = bytes, .aux = sink.len};
    CN_TRY(plan_list_append(&test->arena, &row, object(test, &constant, sizeof constant)));
    CN_TRY(plan_list_append(&test->arena, &rows, row));
    CN_TRY(plan_list_append(&test->arena, &columns, 0));
    const struct plan_values values = {.n_rows = 1, .n_cols = 1, .rows = rows};
    const struct plan_procedure_call call = {.graph = G};
    const struct plan_result result = {.columns = columns};
    plan_ref root = plan_node(test, PLAN_OP_VALUES, 0, object(test, &values, sizeof values));
    root = plan_node(test, PLAN_OP_ANALYZE, root, object(test, &call, sizeof call));
    CN_TRY(plan_effect_add(&test->arena, root, true, PLAN_EFFECT_CATALOG, 0));
    root = plan_node(test, PLAN_OP_RESULT, root, object(test, &result, sizeof result));
    struct sch_wait_desc wait = {0};
    test->ctx.txn = txn;
    test->ctx.wait = &wait;
    static struct exec_stmt stmt;
    cn_status status = exec_stmt_open(&stmt, &test->ctx, root, 16);
    while (status == CN_OK || status == CN_PENDING || status == CN_WAIT) {
        if (status == CN_WAIT && wait.word != nullptr) spin(&wait);
        status = exec_stmt_turn(&stmt);
        if (status != CN_PENDING) continue;
        mem_slab slab;
        status = exec_result_take(&stmt, &slab);
        if (status != CN_OK) break;
        exec_batch_unref(test->ctx.lobs, slab.ptr);
        mem_slab_put(test->ctx.run.runtime, test->ctx.run.account, slab);
    }
    exec_stmt_close(&stmt);
    test->ctx.txn = nullptr;
    test->ctx.wait = nullptr;
    if (status != CN_EOF) return status;
    return end_commit(test, txn) ? CN_OK : CN_ERR_INTERNAL;
}

/* Every KS_HIST row of G, with the commit number of each header zeroed: keys and values, one after the other. */
struct hist_rows {
    uint32_t n, len;
    uint32_t off[1024], size[1024];
    uint8_t bytes[65536];
};

static cn_status hist_read(struct an_test *test, struct hist_rows *out)
{
    struct txn *txn = begin_stmt(test);
    if (txn == nullptr) return CN_ERR_INTERNAL;
    const uint64_t none[3] = {0}, all[3] = {UINT64_MAX, UINT64_MAX, UINT64_MAX};
    uint8_t low[OPT_HIST_KEY_BYTES], high[OPT_HIST_KEY_BYTES];
    opt_hist_key(G, 0, none, 0, low);
    opt_hist_key(G, UINT8_MAX, all, UINT32_MAX, high);
    static struct store_iter iter;
    out->n = out->len = 0;
    cn_status status = store_iter_open(&iter, txn, &test->ctx.run, FMT_KS_HIST, G, 0, (cn_slice){low, sizeof low},
                                       (cn_slice){high, sizeof high}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            const struct store_row *item = &rows->row[i];
            base_cursor in = {item->value.ptr, item->value.ptr + item->value.len};
            val_ref value;
            if (item->key.len != OPT_HIST_KEY_BYTES || !val_decode(&in, &value) || value.tag != FMT_TAG_BYTES ||
                out->n == 1024 || out->len + OPT_HIST_KEY_BYTES + value.u.s.len > sizeof out->bytes) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            uint8_t *at = out->bytes + out->len;
            memcpy(at, item->key.ptr, OPT_HIST_KEY_BYTES);
            memcpy(at + OPT_HIST_KEY_BYTES, value.u.s.ptr, value.u.s.len);
            static const uint8_t bucket0[4] = {0};
            if (memcmp(item->key.ptr + OPT_HIST_KEY_BYTES - 4, bucket0, 4) == 0 && value.u.s.len == OPT_HIST_HEAD_BYTES)
                memset(at + OPT_HIST_KEY_BYTES + 32, 0, 8);
            out->off[out->n] = out->len;
            out->size[out->n++] = (uint32_t)value.u.s.len;
            out->len += OPT_HIST_KEY_BYTES + (uint32_t)value.u.s.len;
        }
    }
    store_iter_close(&iter);
    if (status != CN_EOF) return status;
    return end_commit(test, txn) ? CN_OK : CN_ERR_INTERNAL;
}

/* The header of one subject (found in rows). */
static bool head_of(const struct hist_rows *rows, uint8_t stat, const uint64_t subject[3], struct opt_hist_head *out)
{
    uint8_t key[OPT_HIST_KEY_BYTES];
    opt_hist_key(G, stat, subject, 0, key);
    for (uint32_t row = 0; row < rows->n; row++) {
        const uint8_t *at = rows->bytes + rows->off[row];
        if (memcmp(at, key, sizeof key) == 0)
            return opt_hist_head_decode((cn_slice){at + OPT_HIST_KEY_BYTES, rows->size[row]}, out) == CN_OK;
    }
    return false;
}

static uint64_t be64(const uint8_t *bytes)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < 8; i++) value = value << 8 | bytes[i];
    return value;
}

static struct hist_rows first, again;

static void analyze_body(void *arg, uint32_t, int *failed)
{
    struct an_test *test = arg;
    CN_CHECK(plan_arena_open(&test->arena, &test->ctx.run) == CN_OK);
    CN_CHECK(exec_lobs_open(&test->ctx.lobs, &test->ctx.run) == CN_OK);
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(exec_funcs_open(&funcs, test->ctx.run.runtime, test->ctx.run.account) == CN_OK);
    test->ctx.funcs = funcs;

    struct sch_wait_desc wait = {0};
    struct store_wstate wst = {0};
    const cn_slice dname = {(const uint8_t *)"default", 7}, gname = {(const uint8_t *)"g", 1};
    const struct base_src dsrc = base_src_slice(&dname), gsrc = base_src_slice(&gname);
    struct txn *sys = nullptr;
    uint32_t sys_stmt = 0;
    CN_CHECK(txn_system_begin(test->txn.mgr, &sys) == CN_OK && txn_stmt_begin(sys, true, &sys_stmt) == CN_OK);
    CN_CHECK(store_graph_create(sys, &wst, &wait, &dsrc, 1) == CN_OK);
    CN_CHECK(txn_stmt_end(sys, CN_OK) == CN_OK && txn_test_publish(&test->txn, sys) == CN_OK);
    txn_system_end(sys);
    struct txn *txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    memset(&wst, 0, sizeof wst);
    cn_status status = CN_OK;
    while ((status = store_graph_replace(txn, &wst, &wait, &gsrc, G)) == CN_WAIT) spin(&wait);
    CN_CHECK(status == CN_OK && end_commit(test, txn));

    // Labels A and B on the sources (one node has both), X on the targets, one type and one integer property.
    txn = begin_stmt(test);
    CN_CHECK(txn != nullptr);
    const uint64_t label_a = name_id(txn, FMT_NAME_LABEL, "A"), label_b = name_id(txn, FMT_NAME_LABEL, "B");
    const uint64_t label_x = name_id(txn, FMT_NAME_LABEL, "X"), type = name_id(txn, FMT_NAME_RTYPE, "T");
    const uint64_t key = name_id(txn, FMT_NAME_PROPERTY, "p"), text = name_id(txn, FMT_NAME_PROPERTY, "s");
    const uint64_t both[2] = {label_a < label_b ? label_a : label_b, label_a < label_b ? label_b : label_a};
    const uint64_t set_a = set_id(txn, &label_a, 1), set_b = set_id(txn, &label_b, 1);
    const uint64_t set_ab = set_id(txn, both, 2), set_x = set_id(txn, &label_x, 1);
    CN_CHECK(label_a && label_b && label_x && type && key && set_a && set_b && set_ab && set_x);
    uint64_t a[4], b = node(txn, set_b), ab = node(txn, set_ab), x[3];
    for (uint32_t i = 0; i < 4; i++) a[i] = node(txn, set_a);
    for (uint32_t i = 0; i < 3; i++) x[i] = node(txn, set_x);
    CN_CHECK(rel(txn, a[0], type, x[0]) && rel(txn, a[0], type, x[1]) && rel(txn, a[1], type, x[0]));
    CN_CHECK(rel(txn, b, type, x[2]) && rel(txn, ab, type, x[0]) && rel(txn, ab, type, x[1]));
    CN_CHECK(rel(txn, ab, type, a[2]));
    CN_CHECK(prop(txn, a[0], key, 1) && prop(txn, a[1], key, 2) && prop(txn, a[2], key, 2) && prop(txn, x[0], key, 3));
    // A 5,000-byte string is stored as a large value, with a short one beside it.
    memset(big, 'm', sizeof big);
    struct val_builder builder = {0};
    val_ref large;
    CN_CHECK(val_builder_init(&builder, &test->ctx.run, FMT_TAG_STRING) == CN_OK);
    CN_CHECK(val_builder_append(&builder, (cn_slice){big, BIG_LEN}) == CN_OK);
    CN_CHECK(val_builder_finish(&builder, &large) == CN_OK && large.tag == FMT_TAG_LOB_REF);
    CN_CHECK(prop_value(txn, a[3], text, &large));
    CN_CHECK(prop_value(txn, x[1], text, &(val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"a", 1}}));
    lob_loc temp;
    memcpy(&temp, large.u.raw, sizeof temp);
    lob_drop_temp(&test->ctx.run, &temp);
    val_builder_close(&builder);
    CN_CHECK(end_commit(test, txn));

    CN_CHECK(analyze(test) == CN_OK);
    CN_CHECK(hist_read(test, &first) == CN_OK);
    // Every relationship is sampled, so the count of each (source label, type, target label) is exact.
    struct opt_hist_head head;
    const uint64_t triples[4][4] = {{label_a, type, label_x, 5},
                                    {label_b, type, label_x, 3},
                                    {label_a, type, label_a, 1},
                                    {label_b, type, label_a, 1}};
    for (uint32_t i = 0; i < 4; i++) {
        CN_CHECK(head_of(&first, HIST_TRIPLE, triples[i], &head));
        CN_CHECK(head.sampled == triples[i][3] && head.rows == triples[i][3]);
    }
    CN_CHECK(!head_of(&first, HIST_TRIPLE, (const uint64_t[]){label_x, type, label_a}, &head));
    // The out-degrees of the 5 A nodes are 2, 1, 0, 0, 3, and the in-degrees of the X nodes are 3, 2, 1.
    CN_CHECK(head_of(&first, HIST_DEGREE, (const uint64_t[]){label_a, type, 1}, &head));
    CN_CHECK(head.rows == 5 && head.nulls == 2 && be64(head.max) == 3);
    CN_CHECK(head_of(&first, HIST_DEGREE, (const uint64_t[]){label_x, type, 2}, &head));
    CN_CHECK(head.rows == 3 && head.nulls == 0 && be64(head.max) == 3);
    CN_CHECK(head_of(&first, HIST_PROP, (const uint64_t[]){key, opt_type_class(FMT_TAG_INTEGER), 1}, &head));
    CN_CHECK(head.sampled == 4 && head.rows == 4 && head.distinct == 3);
    // The large string is keyed through the pool like its inline twin: the maximum is the prefix of 'm' x 5,000.
    struct prefix_sink twin = {.base.write = prefix_write};
    CN_CHECK(val_key(&(val_ref){.tag = FMT_TAG_STRING, .u.s = {big, FMT_INLINE_VALUE_MAX / 2}}, VAL_CMP_CYPHER, nullptr,
                     &twin.base) == CN_OK);
    CN_CHECK(head_of(&first, HIST_PROP, (const uint64_t[]){text, opt_type_class(FMT_TAG_STRING), 1}, &head));
    CN_CHECK(head.sampled == 2 && head.distinct == 2 && memcmp(head.max, twin.bytes, OPT_KEY_PREFIX) == 0);
    // Every row is still in the delta, which names no leaf, so there is no clustering factor yet.
    uint32_t clusters = 0;
    for (uint32_t row = 0; row < first.n; row++) clusters += first.bytes[first.off[row] + 10] == HIST_CLUSTER;
    CN_CHECK(clusters == 0);

    // A second run deletes those rows and puts the same keys in one statement. The rows are the same, apart from the
    // commit.
    CN_CHECK(analyze(test) == CN_OK);
    CN_CHECK(hist_read(test, &again) == CN_OK);
    CN_CHECK(again.n == first.n && again.len == first.len && memcmp(again.bytes, first.bytes, first.len) == 0);

    exec_lobs_close(test->ctx.lobs);
    exec_funcs_close(funcs);
    plan_arena_close(&test->arena);
}

CN_TEST(u_stats_analyze_store)
{
    struct an_test *test = &an_fixture;
    CN_CHECK(txn_test_start_n(&test->txn, 2, 0) == CN_OK);
    struct store *store = nullptr;
    const uint8_t hash_key[FMT_KEY_HASH_BYTES] = {1, 2, 3};
    CN_CHECK(store_open(test->txn.b.s.base.runtime, test->txn.mgr, hash_key, 4, 64, &store) == CN_OK);
    CN_CHECK(store_start(store) == CN_OK);
    test->txn.env.store = store;
    test->txn.env.commit = an_commit;
    test->txn.env.stmt_clear = store_stmt_clear;
    CN_CHECK(opt_register() == CN_OK);
    test->vals.zones = val_tz_table();
    test->ctx = (struct exec_ctx){
        .run = test->txn.b.ctx, .sch = test->txn.b.s.base.sch, .arena = &test->arena, .vals = &test->vals};
    test->ctx.run.cancel = &test->cancel;
    CN_CHECK(buf_test_run(&test->txn.b.s.base, 1, analyze_body, test));
    store_close(store);
    txn_test_stop(&test->txn);
}
