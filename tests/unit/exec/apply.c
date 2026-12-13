#include "cn_test.h"
#include "exec_test.h"
#include "store_double.h"

enum : uint64_t { GRAPH = 3, T1 = 21 };
enum : uint32_t {
    NODE_TAGS = 1u << FMT_TAG_NODE,
    REL_TAGS = 1u << FMT_TAG_RELATIONSHIP,
    INT_TAGS = 1u << FMT_TAG_INTEGER
};
enum : uint32_t { BOOL_TAGS = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE, MANY = 1200 };

static struct exec_test fixture;
static uint8_t fake_txn;
static uint32_t cnt;

/* 1 -> 2, 1 -> 3, 2 -> 3; 4 has no relationship. Rel ids 500 on. */
static void graph(void)
{
    sd_reset();
    for (uint64_t id = 1; id <= 4; id++) sd_node_add(GRAPH, id);
    sd_rel_add(GRAPH, 1, T1, 2);
    sd_rel_add(GRAPH, 1, T1, 3);
    sd_rel_add(GRAPH, 2, T1, 3);
}

static void cnt_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, 8);
}

static cn_status cnt_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t)
{
    if (args[0].tag != FMT_TAG_NULL) (*(int64_t *)(void *)state)++;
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

static const struct exec_agg_vtab cnt_vt = {
    .state_bytes = 8, .init = cnt_init, .step = cnt_step, .finalize = cnt_finalize, .empty = cnt_empty};

static uint32_t cnt_register(void)
{
    // NOLINTNEXTLINE(performance-no-int-to-ptr): the test registers into its own table
    struct exec_funcs *funcs = (struct exec_funcs *)(uintptr_t)fixture.ctx.funcs;
    struct func_entry entry = {.name = "cnt",
                               .impl = &cnt_vt,
                               .name_len = 3,
                               .langs = 1u << 1,
                               .argc_min = 1,
                               .argc_max = 1,
                               .kind = FUNC_AGGREGATE};
    const struct func_entry *found = nullptr;
    if (exec_func_register(funcs, &entry) != CN_OK ||
        exec_func_find(funcs, 1, (cn_slice){(const uint8_t *)"cnt", 3}, 1, &found) != CN_OK)
        return UINT32_MAX;
    return exec_func_id(funcs, found);
}

/* Outer rows: n nodes cycling 1, 3, 4, 2. */
static plan_ref outer(uint32_t n)
{
    static const uint64_t ids[] = {1, 3, 4, 2};
    static plan_ref cells[MANY];
    for (uint32_t i = 0; i < n; i++) {
        val_ref value = exec_element(FMT_TAG_NODE, (const uint64_t[]){GRAPH, ids[i % 4]}, 2);
        cells[i] = exec_test_const(&fixture, &value);
    }
    return exec_test_values(&fixture, n, 1, cells, (const uint32_t[]){NODE_TAGS});
}

static void first_outer_row(plan_ref node)
{
    struct plan_node *pinned = nullptr;
    plan_ref col_ref = 0;
    struct plan_column *col = nullptr;
    if (plan_node_pin(&fixture.arena, node, &pinned) != CN_OK) return;
    plan_ref cols = pinned->columns;
    plan_node_unpin(&fixture.arena, node);
    if (plan_list_get(&fixture.arena, cols, 0, &col_ref) != CN_OK ||
        plan_arena_pin(&fixture.arena, col_ref, (void **)&col) != CN_OK)
        return;
    col->kind = PLAN_COL_OUTER_ROW;
    plan_arena_unpin(&fixture.arena, col_ref);
}

/* The inner side: Argument, Expand out of the node, and with agg the count of the far nodes twice, the second
 * giving [] over no row. Tagged rows carry the
 * outer-row id first and group on it. */
static plan_ref inner(bool tagged, bool agg)
{
    uint32_t base = tagged ? 1 : 0;
    const uint32_t tags[] = {INT_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    plan_ref root = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, base + 1, tags + 1 - base);
    if (tagged) first_outer_row(root);
    struct plan_expand expand = {
        .from_col = base, .rel_col = base + 1, .to_col = base + 2, .direction = PLAN_DIR_OUT, .graph = GRAPH};
    root = exec_test_node(&fixture, PLAN_OP_EXPAND, root, &expand, sizeof expand, base + 3, tags + 1 - base);
    if (tagged) first_outer_row(root);
    if (!agg) return root;
    plan_ref far_col = exec_test_col(&fixture, base + 2);
    plan_ref items[2] = {0};
    for (uint32_t i = 0; i < 2; i++) {
        struct plan_agg_item spec = {.func = cnt,
                                     .empty_result = i == 0 ? PLAN_EMPTY_FUNCTION : PLAN_EMPTY_LIST,
                                     .args = exec_test_list(&fixture, 1, &far_col)};
        items[i] = exec_test_object(&fixture, &spec, sizeof spec);
    }
    plan_ref key = exec_test_col(&fixture, 0);
    struct plan_aggregate params = {.keys = tagged ? exec_test_list(&fixture, 1, &key) : 0,
                                    .functions = exec_test_list(&fixture, 2, items)};
    const uint32_t agg_tags[] = {INT_TAGS, INT_TAGS, PLAN_TYPE_ANY_TAGS};
    root = exec_test_node(&fixture, PLAN_OP_AGGREGATE, root, &params, sizeof params, base + 2, agg_tags + 1 - base);
    if (tagged) first_outer_row(root);
    return root;
}

/* The rows of child under ORDER BY a string that every row shares, so the order kept is the input's. */
static plan_ref by_text(plan_ref child, uint32_t n_out, const uint32_t *tags)
{
    struct plan_sort_key key = {.expr = exec_test_str(&fixture, "same")};
    plan_ref key_ref = exec_test_object(&fixture, &key, sizeof key);
    struct plan_sort sort = {.keys = exec_test_list(&fixture, 1, &key_ref)};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_SORT, child, &sort, sizeof sort, n_out, tags);
    return exec_test_result(&fixture, node, n_out, tags);
}

static plan_ref apply_then(uint32_t n_outer, plan_ref inner_plan, uint8_t kind, uint8_t flags, uint32_t n_out,
                           const uint32_t *tags, bool sorted)
{
    plan_ref arg = 0;
    struct plan_apply params = {.arguments = exec_test_list(&fixture, 1, &arg), .mark_col = 1};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_APPLY, outer(n_outer), &params, sizeof params, n_out, tags);
    struct plan_node *pinned = nullptr;
    if (plan_node_child_add(&fixture.arena, node, inner_plan) != CN_OK ||
        plan_node_pin(&fixture.arena, node, &pinned) != CN_OK)
        return 0;
    pinned->join_kind = kind;
    pinned->flags = flags;
    plan_node_unpin(&fixture.arena, node);
    return sorted ? by_text(node, n_out, tags) : exec_test_result(&fixture, node, n_out, tags);
}

static plan_ref apply(uint32_t n_outer, plan_ref inner_plan, uint8_t kind, uint8_t flags, uint32_t n_out,
                      const uint32_t *tags)
{
    return apply_then(n_outer, inner_plan, kind, flags, n_out, tags, false);
}

static bool rows_are(plan_ref root, uint32_t grant, const char *want)
{
    static char text[MANY * 16];
    uint32_t batches = 0;
    cn_status status = exec_test_rows(&fixture, root, grant, text, sizeof text, &batches);
    bool same = status == CN_OK && store_dbl.open_iters == 0 && strcmp(text, want) == 0;
    if (!same) printf("  status %d got %.200s\n  want %.200s\n", (int)status, text, want);
    return same;
}

/* CALL { WITH n MATCH (n)-->(m) RETURN count(m) AS c }: every outer row gets its count, 0 for a node without
 * relationships, under inner and left Apply, run per outer row and over whole chunks (the empty-aggregate row). */
static void counts(int *failed)
{
    static char many[MANY * 12];
    size_t len = 0;
    for (uint32_t i = 0; i < MANY; i++)
        len += (size_t)snprintf(many + len, sizeof many - len, "%s",
                                (const char *[]){"n1,2,2;", "n3,0,[];", "n4,0,[];", "n2,1,1;"}[i % 4]);
    const uint32_t tags[] = {NODE_TAGS, INT_TAGS, PLAN_TYPE_ANY_TAGS};
    const char *four = "n1,2,2;n3,0,[];n4,0,[];n2,1,1;";
    for (uint32_t tagged = 0; tagged < 2; tagged++)
        for (uint8_t kind = PLAN_JOIN_INNER; kind <= PLAN_JOIN_LEFT; kind++) {
            CN_CHECK(rows_are(apply(4, inner(tagged, true), kind, 0, 3, tags), 40, four));
            CN_CHECK(rows_are(apply(MANY, inner(tagged, true), kind, 0, 3, tags), 16, many));
        }
    /* tagged rows run one outer row per chunk when the plan says so */
    fixture.ctx.identity_start = (1ull << 32) - 2;
    CN_CHECK(rows_are(apply(4, inner(true, true), PLAN_JOIN_INNER, 0, 3, tags), 16, four));
    fixture.ctx.identity_start = (1ull << 63) - 2;
    CN_CHECK(rows_are(apply(4, inner(true, true), PLAN_JOIN_INNER, 0, 3, tags), 16, four));
    fixture.ctx.identity_start = 0;
    CN_CHECK(rows_are(apply(4, inner(true, true), PLAN_JOIN_INNER, PLAN_NODE_ONE_ROW_PER_CHUNK, 3, tags), 16, four));
}

static void kinds(int *failed)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    const uint32_t mark_tags[] = {NODE_TAGS, BOOL_TAGS};
    const uint32_t count_tags[] = {NODE_TAGS, INT_TAGS};
    for (uint32_t tagged = 0; tagged < 2; tagged++) {
        uint32_t n_pair = 4;
        const char *pairs = "n1,n1,r500,n2;n1,n1,r501,n3;n2,n2,r502,n3;";
        CN_CHECK(rows_are(apply(4, inner(tagged, false), PLAN_JOIN_INNER, 0, n_pair, tags), 40, pairs));
        CN_CHECK(rows_are(apply(4, inner(tagged, false), PLAN_JOIN_CROSS, 0, n_pair, tags), 16, pairs));
        CN_CHECK(rows_are(apply(4, inner(tagged, false), PLAN_JOIN_LEFT, 0, n_pair, tags), 16,
                          "n1,n1,r500,n2;n1,n1,r501,n3;n3,-,-,-;n4,-,-,-;n2,n2,r502,n3;"));
        CN_CHECK(rows_are(apply(4, inner(tagged, false), PLAN_JOIN_SEMI, 0, 1, tags), 40, "n1;n2;"));
        CN_CHECK(rows_are(apply(4, inner(tagged, false), PLAN_JOIN_ANTI, 0, 1, tags), 16, "n3;n4;"));
        CN_CHECK(rows_are(apply(4, inner(tagged, false), PLAN_JOIN_MARK, 0, 2, mark_tags), 40, "n1,t;n3,f;n4,f;n2,t;"));
        CN_CHECK(
            rows_are(apply(4, inner(tagged, false), PLAN_JOIN_COUNT, 0, 2, count_tags), 16, "n1,2;n3,0;n4,0;n2,1;"));
    }
}

/* CALL { WITH p MATCH (p)-->(c) RETURN c LIMIT 1 }, with SKIP 1, and with ORDER BY c DESC LIMIT 1: one outer row
 * per chunk, so each counts per parent. */
static void limits(int *failed)
{
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    struct plan_limit first = {.limit = exec_test_int(&fixture, 1)};
    struct plan_limit skip = {.skip = exec_test_int(&fixture, 1)};
    struct plan_sort_key key = {.expr = exec_test_col(&fixture, 2), .descending = 1};
    plan_ref key_ref = exec_test_object(&fixture, &key, sizeof key);
    struct plan_sort top = {.keys = exec_test_list(&fixture, 1, &key_ref), .limit = exec_test_int(&fixture, 1)};
    plan_ref limit_plan =
        exec_test_node(&fixture, PLAN_OP_LIMIT, inner(false, false), &first, sizeof first, 3, tags + 1);
    plan_ref skip_plan = exec_test_node(&fixture, PLAN_OP_LIMIT, inner(false, false), &skip, sizeof skip, 3, tags + 1);
    plan_ref top_plan = exec_test_node(&fixture, PLAN_OP_TOP_K, inner(false, false), &top, sizeof top, 3, tags + 1);
    uint8_t one = PLAN_NODE_ONE_ROW_PER_CHUNK;
    CN_CHECK(rows_are(apply(4, limit_plan, PLAN_JOIN_INNER, one, 4, tags), 16, "n1,n1,r500,n2;n2,n2,r502,n3;"));
    CN_CHECK(rows_are(apply(4, skip_plan, PLAN_JOIN_INNER, one, 4, tags), 40, "n1,n1,r501,n3;"));
    CN_CHECK(rows_are(apply(4, top_plan, PLAN_JOIN_INNER, one, 4, tags), 16, "n1,n1,r501,n3;n2,n2,r502,n3;"));
}

/* A per-row Apply over 20,000 outer rows with a Filter inside, alone or under a COUNT, compiles its sub-plan once:
 * the arena grows no more than over 200 rows. */
static plan_ref probe(void)
{
    plan_ref ref = 0;
    return plan_arena_alloc(&fixture.arena, 8, &ref) == CN_OK ? ref : 0;
}

static uint64_t apply_growth(uint32_t n_rows, bool counted, uint32_t *batches)
{
    static char text[20000 * 6];
    plan_ref cell = exec_test_const(&fixture, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = 7});
    struct plan_values values = {.n_rows = n_rows, .n_cols = 1};
    plan_ref row = exec_test_list(&fixture, 1, &cell);
    for (uint32_t i = 0; i < n_rows; i++)
        if (plan_list_append(&fixture.arena, &values.rows, row) != CN_OK) return UINT64_MAX;
    plan_ref outer_plan =
        exec_test_node(&fixture, PLAN_OP_VALUES, 0, &values, sizeof values, 1, (const uint32_t[]){INT_TAGS});
    plan_ref inner_plan = exec_test_node(&fixture, PLAN_OP_ARGUMENT, 0, nullptr, 0, 1, (const uint32_t[]){INT_TAGS});
    struct plan_filter filter = {.predicate = exec_test_expr(&fixture, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, 0, 2,
                                                             exec_test_col(&fixture, 0), exec_test_int(&fixture, 7))};
    inner_plan =
        exec_test_node(&fixture, PLAN_OP_FILTER, inner_plan, &filter, sizeof filter, 1, (const uint32_t[]){INT_TAGS});
    plan_ref arg = 0;
    if (counted) {
        plan_ref col = exec_test_col(&fixture, 0);
        struct plan_agg_item spec = {.func = cnt, .args = exec_test_list(&fixture, 1, &col)};
        plan_ref item = exec_test_object(&fixture, &spec, sizeof spec);
        struct plan_aggregate agg = {.functions = exec_test_list(&fixture, 1, &item)};
        inner_plan =
            exec_test_node(&fixture, PLAN_OP_AGGREGATE, inner_plan, &agg, sizeof agg, 1, (const uint32_t[]){INT_TAGS});
    }
    uint32_t n_out = counted ? 2 : 1;
    const uint32_t out_tags[] = {INT_TAGS, INT_TAGS};
    struct plan_apply params = {.arguments = exec_test_list(&fixture, 1, &arg), .mark_col = PLAN_COL_NONE};
    plan_ref node = exec_test_node(&fixture, PLAN_OP_APPLY, outer_plan, &params, sizeof params, n_out, out_tags);
    struct plan_node *pinned = nullptr;
    if (plan_node_child_add(&fixture.arena, node, inner_plan) != CN_OK ||
        plan_node_pin(&fixture.arena, node, &pinned) != CN_OK)
        return UINT64_MAX;
    pinned->join_kind = counted ? PLAN_JOIN_INNER : PLAN_JOIN_SEMI;
    pinned->flags = PLAN_NODE_ONE_ROW_PER_CHUNK;
    plan_node_unpin(&fixture.arena, node);
    plan_ref root = exec_test_result(&fixture, node, n_out, out_tags);
    plan_ref before = probe();
    cn_status status = exec_test_rows(&fixture, root, 16, text, sizeof text, batches);
    plan_ref after = probe();
    size_t want = (size_t)n_rows * (counted ? 4 : 2);
    if (status != CN_OK || strlen(text) != want || before == 0 || after == 0) return UINT64_MAX;
    return after - before;
}

static void flat(int *failed)
{
    uint32_t batches = 0;
    /* a one-row chunk never reaches a temp stream */
    struct base_obs obs = {0};
    base_obs_now = &obs;
    bool ran = apply_growth(200, false, &batches) != UINT64_MAX;
    base_obs_now = nullptr;
    CN_CHECK(ran && obs.n[BASE_OBS_TEMP_WRITTEN] == 0);
    for (uint32_t counted = 0; counted < 2; counted++) {
        uint64_t few = apply_growth(200, counted, &batches);
        uint64_t many = apply_growth(20000, counted, &batches);
        CN_CHECK(few != UINT64_MAX && many != UINT64_MAX && many <= few + 8192);
        CN_CHECK(batches > 1);
    }
}

/* Lets every output column of node, and of its first child, hold unbound. */
static void may_be_unbound(plan_ref node)
{
    for (uint32_t level = 0; level < 2; level++) {
        struct plan_node *pinned = nullptr;
        CN_ASSERT(plan_node_pin(&fixture.arena, node, &pinned) == CN_OK);
        plan_ref cols = pinned->columns, children = pinned->children;
        plan_node_unpin(&fixture.arena, node);
        uint64_t count = 0;
        CN_ASSERT(plan_list_count(&fixture.arena, cols, &count) == CN_OK);
        for (uint64_t i = 0; i < count; i++) {
            plan_ref ref = 0;
            struct plan_column *col = nullptr;
            CN_ASSERT(plan_list_get(&fixture.arena, cols, i, &ref) == CN_OK);
            CN_ASSERT(plan_arena_pin(&fixture.arena, ref, (void **)&col) == CN_OK);
            col->type.flags |= PLAN_TYPE_MAY_BE_UNBOUND;
            col->type.tags |= 1u << FMT_TAG_UNBOUND;
            plan_arena_unpin(&fixture.arena, ref);
        }
        CN_ASSERT(plan_list_get(&fixture.arena, children, 0, &node) == CN_OK);
    }
}

/* Under PLAN_MISSING_UNBOUND an outer row without inner rows pads the inner columns with unbound. */
static void padding(int *failed)
{
    struct plan_sem sem = {.cmp_mode = VAL_CMP_SPARQL_TERM, .missing = PLAN_MISSING_UNBOUND};
    CN_CHECK(plan_sem_set(&fixture.arena, &sem) == CN_OK);
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    plan_ref root = apply(4, inner(false, false), PLAN_JOIN_LEFT, 0, 4, tags);
    may_be_unbound(root);
    CN_CHECK(rows_are(root, 16, "n1,n1,r500,n2;n1,n1,r501,n3;n3,?28,?28,?28;n4,?28,?28,?28;n2,n2,r502,n3;"));
}

/* ORDER BY a string above an Apply and above an Eager cut, at every grant from the smallest that runs: the rows come
 * out as without the Sort. At the smallest the Sort has a stage of its own, so nothing asks it to park while it takes
 * rows; with more, the Apply's stage holds it too, and its frame keeps what the Sort keeps. */
static void sort_above(int *failed)
{
    static char want[MANY * 16], got[MANY * 16];
    const uint32_t tags[] = {NODE_TAGS, NODE_TAGS, REL_TAGS, NODE_TAGS};
    uint32_t batches = 0, ran = 0;
    CN_CHECK(exec_test_rows(&fixture, apply(MANY, inner(false, false), PLAN_JOIN_INNER, 0, 4, tags), 40, want,
                            sizeof want, &batches) == CN_OK);
    exec_sort_test_input_parks = 0;
    for (uint32_t grant = 1; grant <= 40; grant++) {
        const plan_ref root = apply_then(MANY, inner(false, false), PLAN_JOIN_INNER, 0, 4, tags, true);
        const cn_status status = exec_test_rows(&fixture, root, grant, got, sizeof got, &batches);
        if (status == CN_ERR_MEMORY_LIMIT) continue;
        if (ran++ == 0) CN_CHECK(exec_sort_test_input_parks == 0);
        if (status != CN_OK || strcmp(want, got) != 0) printf("  Apply then Sort at %u slabs: status %d\n", grant, (int)status);
        CN_CHECK(status == CN_OK && strcmp(want, got) == 0);
    }
    CN_CHECK(ran >= 10);
    CN_CHECK(exec_test_rows(&fixture, exec_test_result(&fixture, outer(MANY), 1, tags), 40, want, sizeof want,
                            &batches) == CN_OK);
    ran = 0;
    exec_sort_test_input_parks = 0;
    for (uint32_t grant = 1; grant <= 40; grant++) {
        const plan_ref cut = exec_test_node(&fixture, PLAN_OP_EAGER, outer(MANY), nullptr, 0, 1, tags);
        const cn_status status = exec_test_rows(&fixture, by_text(cut, 1, tags), grant, got, sizeof got, &batches);
        if (status == CN_ERR_MEMORY_LIMIT) continue;
        if (ran++ == 0) CN_CHECK(exec_sort_test_input_parks == 0);
        if (status != CN_OK || strcmp(want, got) != 0) printf("  Eager then Sort at %u slabs: status %d\n", grant, (int)status);
        CN_CHECK(status == CN_OK && strcmp(want, got) == 0);
    }
    CN_CHECK(ran >= 10);
}

static void (*part)(int *failed);

static void apply_body(void *, uint32_t, int *failed)
{
    graph();
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    fixture.ctx.txn = (struct txn *)(void *)&fake_txn;
    cnt = cnt_register();
    CN_CHECK(cnt != UINT32_MAX);
    uint32_t slabs = tmp_test_slabs(&fixture.base);
    part(failed);
    CN_CHECK(tmp_test_slabs(&fixture.base) == slabs);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(exec_test_close(&fixture));
}

static bool run_part(void (*body)(int *failed))
{
    part = body;
    if (exec_test_start(&fixture, 0) != CN_OK) return false;
    bool ok = exec_test_run(&fixture, apply_body);
    exec_test_stop(&fixture);
    return ok;
}

CN_TEST(u_exec_apply_ops)
{
    CN_CHECK(run_part(kinds));
}

CN_TEST(u_op_apply_empty_agg)
{
    CN_CHECK(run_part(counts));
}

CN_TEST(u_exec_apply_compile_once)
{
    CN_CHECK(run_part(flat));
}

CN_TEST(u_op_apply_limit_per_parent)
{
    CN_CHECK(run_part(limits));
}

CN_TEST(u_exec_apply_unbound_padding)
{
    CN_CHECK(run_part(padding));
}

CN_TEST(u_exec_long_key_cut)
{
    CN_CHECK(run_part(sort_above));
}
