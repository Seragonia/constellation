/* The limit checks: estimates, cancel, budget, large ids and counts, hubs, a full sink and the generator. */
#include "alg_test.h"

static const char *const roster[] = {"bfs",
                                     "khop",
                                     "sssp",
                                     "closeness",
                                     "harmonic",
                                     "apsp",
                                     "wcc",
                                     "scc",
                                     "kcore",
                                     "msf",
                                     "topological_sort",
                                     "has_cycle",
                                     "coloring",
                                     "triangle_count",
                                     "local_clustering",
                                     "pagerank",
                                     "label_propagation",
                                     "random_walk",
                                     "similarity",
                                     "betweenness",
                                     "louvain",
                                     "leiden",
                                     "max_flow",
                                     "min_cut",
                                     "matching_bipartite",
                                     "matching_general"};
enum : uint32_t { ROSTER_N = sizeof roster / sizeof roster[0] };

CN_TEST(u_alg_names_lint)
{
    for (uint32_t i = 0; i < ROSTER_N; i++) {
        const struct alg_desc *desc = alg_find((cn_slice){(const uint8_t *)roster[i], strlen(roster[i])});
        CN_CHECK(desc != nullptr && strcmp(desc->name, roster[i]) == 0);
        CN_CHECK(desc->self_bytes <= ALG_SELF_MAX && desc->n_cols <= ALG_COLS_MAX);
        for (uint32_t j = 0; j < i; j++) CN_CHECK(strcmp(roster[i], roster[j]) != 0);
    }
    CN_CHECK(alg_find((cn_slice){(const uint8_t *)"betweenness_sampled", 19}) == nullptr);
}

/* Arguments that every entry accepts on the small graph: one source, a target, and a weight where one is needed. */
static void entry_args(struct alg_test *test, const char *name, struct alg_args *args)
{
    *args = alg_test_args();
    static const uint64_t one[1] = {1};
    bool flow = strcmp(name, "max_flow") == 0 || strcmp(name, "min_cut") == 0;
    if (strcmp(name, "sssp") == 0 || flow) args->sources = alg_test_list(test->list_buf[0], 1024, one, 1);
    if (flow) {
        static const char *const keys[1] = {"target"};
        const val_ref values[1] = {alg_test_int(4)};
        args->options = alg_test_map(test->list_buf[1], 1024, keys, values, 1);
    }
}

static void graph_line(uint64_t n)
{
    dg_reset();
    for (uint64_t id = 1; id <= n; id++) dg_node(id, 1);
    for (uint64_t id = 1; id < n; id++) dg_rel(id, 1, id + 1, id);
    dg_finish();
}

static void estimate_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    graph_line(6);
    for (uint32_t i = 0; i < ROSTER_N; i++) {
        struct alg_args args;
        entry_args(test, roster[i], &args);
        struct alg_input input = alg_test_input(test);
        struct alg_estimate est;
        const struct alg_desc *desc = alg_find((cn_slice){(const uint8_t *)roster[i], strlen(roster[i])});
        CN_CHECK(alg_estimate(desc, &args, &input, &est) == CN_OK);
        CN_CHECK(est.passes > 0 && est.seconds >= 0.0 && est.fits);
        CN_CHECK(alg_test_hold(test, 0));
        CN_CHECK(alg_estimate(desc, &args, &input, &est) == CN_OK && !est.fits);
        alg_test_release(test);
    }
    CN_CHECK(tmp_test_slabs(&test->base.base) == 1);
}

CN_TEST(u_alg_estimate_present)
{
    CN_CHECK(alg_test_body(estimate_body));
}

static void cancel_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    graph_line(6);
    for (uint32_t i = 0; i < ROSTER_N; i++) {
        struct alg_args args;
        entry_args(test, roster[i], &args);
        struct alg_input input = alg_test_input(test);
        const struct alg_sink sink = {alg_test_sink_row, test};
        const struct alg_desc *desc = alg_find((cn_slice){(const uint8_t *)roster[i], strlen(roster[i])});
        struct alg_run run;
        test->n_rows = 0;
        CN_CHECK(alg_run_open(&run, desc, &args, &input, &sink) == CN_OK);
        bool done = false;
        CN_CHECK(alg_run_step(&run, nullptr, &done) == CN_OK);
        test->base.cancel = 1;
        cn_status status = alg_run_step(&run, nullptr, &done);
        test->base.cancel = 0;
        // A run that is already done answers done. Any other run stops at the next turn and stays stopped.
        CN_CHECK(done || status == CN_ERR_CANCELLED);
        if (!done) CN_CHECK(alg_run_step(&run, nullptr, &done) == CN_ERR_CANCELLED);
        alg_run_close(&run);
        CN_CHECK(tmp_test_slabs(&test->base.base) == 1 && dg_open_iters() == 0);
    }
}

CN_TEST(u_alg_cancel)
{
    CN_CHECK(alg_test_body(cancel_body));
}

/* Compares the rows and the status of name, with a save at every unit end that is restored into a fresh run, against a
 * run without stops. */
static bool resume_same(struct alg_test *test, const char *name, uint32_t *resumes)
{
    static struct alg_test_row plain[1u << 16];
    struct alg_args args;
    entry_args(test, name, &args);
    static const uint64_t first[1] = {5};
    if (args.sources.tag != FMT_TAG_NULL) args.sources = alg_test_list(test->list_buf[0], 1024, first, 1);
    cn_status want = alg_test_run(test, name, &args);
    uint64_t n = test->n_rows;
    if (n > sizeof plain / sizeof plain[0]) return false;
    memcpy(plain, test->rows, n * sizeof plain[0]);
    test->resume_each_unit = true;
    cn_status got = alg_test_run(test, name, &args);
    test->resume_each_unit = false;
    *resumes += test->resumes;
    bool same = got == want && test->n_rows == n && alg_test_rows_equal(plain, test->rows, n);
    if (!same) printf("  resume differs: %s\n", name);
    return same;
}

/* 200 nodes and 800 random relationships, all within the graph or, when split, from the first half to the second. */
static void resume_graph(bool split)
{
    dg_reset();
    for (uint64_t id = 1; id <= 200; id++) dg_node(id * 5, 1);
    uint64_t rng = 11;
    for (uint64_t rel = 0; rel < 800; rel++) {
        uint64_t lhs = tmp_test_next(&rng) % 200, rhs = tmp_test_next(&rng) % 200;
        if (split) lhs %= 100, rhs = 100 + rhs % 100;
        dg_rel(lhs * 5 + 5, 1, rhs * 5 + 5, rel);
    }
    dg_finish();
}

/* Every entry resumes to the rows of a run without stops. The restore rebuilds the rank map and the simple view from
 * the same input. matching_bipartite fails on the first graph, so a bipartite one gives it unit ends. */
static void resume_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    for (uint32_t paged = 0; paged < 2; paged++) {
        if (paged != 0) CN_CHECK(alg_test_hold(test, 0));
        resume_graph(false);
        bool all_same = true;
        uint32_t resumes = 0;
        for (uint32_t i = 0; i < ROSTER_N; i++) all_same &= resume_same(test, roster[i], &resumes);
        resume_graph(true);
        all_same &= resume_same(test, "matching_bipartite", &resumes);
        CN_CHECK(all_same && resumes > 0 && dg_open_iters() == 0);
    }
}

CN_TEST(u_alg_resume_equal)
{
    CN_CHECK(alg_test_body(resume_body));
}

static void index_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    const uint64_t big = 1ull << 33;
    dg_reset();
    for (uint64_t k = 0; k < 6; k++) dg_node(big + k * (1ull << 32), 1);
    // Two components, {0, 1, 2} and {3, 4, 5}, by index k. Some relationship ids are past 2^32 too.
    static const uint64_t ends[5][2] = {{0, 1}, {1, 2}, {0, 2}, {3, 4}, {4, 5}};
    for (uint32_t rep = 0; rep < 5; rep++)
        dg_rel_i(big + ends[rep][0] * (1ull << 32), 1, big + ends[rep][1] * (1ull << 32), big + rep, 2 + rep);
    dg_finish();
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "wcc", &args) == CN_OK);
    CN_CHECK(test->n_rows == 6 && test->rows[2].i[1] == (int64_t)big &&
             test->rows[5].i[1] == (int64_t)(big + (3ull << 32)));
    const uint64_t src[1] = {big};
    args.sources = alg_test_list(test->list_buf[0], 1024, src, 1);
    args.weight_prop = ALG_TEST_WEIGHT;
    static const char *const keys[1] = {"target"};
    const val_ref values[1] = {alg_test_int((int64_t)(big + (2ull << 32)))};
    args.options = alg_test_map(test->list_buf[1], 1024, keys, values, 1);
    // Relationship ordinals start 2 below 2^32, so the records and arcs of the flow cross it.
    alg_flow_first_ord = (1ull << 32) - 2;
    CN_CHECK(alg_test_run(test, "max_flow", &args) == CN_OK);
    // 0 -> 2 directly (4) plus 0 -> 1 -> 2 (min 2, 3).
    CN_CHECK(test->n_rows == 1 && test->rows[0].i[0] == 6);
    CN_CHECK(alg_test_run(test, "min_cut", &args) == CN_OK);
    CN_CHECK(test->n_rows == 2 && test->rows[0].i[0] == (int64_t)big && test->rows[1].i[0] == (int64_t)(big + 2));
    alg_flow_first_ord = 0;
}

CN_TEST(u_alg_index_past_2_32)
{
    CN_CHECK(alg_test_body(index_body));
}

/* A chain of K diamonds from a_0: a_k -> b_k once and a_k -> c_k `parallel` times, then b_k, c_k -> a_(k+1). The ids
 * are a_k = 3k + 1, b_k = 3k + 2 and c_k = 3k + 3. Path counts are multiplied by 1 + parallel at each diamond. */
static void graph_diamonds(uint64_t k_max, uint32_t parallel)
{
    dg_reset();
    uint64_t rel = 1;
    for (uint64_t k = 0; k <= k_max; k++) {
        dg_node(3 * k + 1, 1);
        if (k == k_max) break;
        dg_node(3 * k + 2, 1);
        dg_node(3 * k + 3, 1);
        dg_rel(3 * k + 1, 1, 3 * k + 2, rel++);
        for (uint32_t lane = 0; lane < parallel; lane++) dg_rel(3 * k + 1, 1, 3 * k + 3, rel++);
        dg_rel(3 * k + 2, 1, 3 * k + 4, rel++);
        dg_rel(3 * k + 3, 1, 3 * k + 4, rel++);
    }
    dg_finish();
}

/* Betweenness from a_0 alone against the pull sums in adjacency order, with each ratio correctly rounded. */
static void diamonds_check(struct alg_test *test, uint64_t k_max, uint32_t parallel, int *failed)
{
    graph_diamonds(k_max, parallel);
    struct alg_args args = alg_test_args();
    const uint64_t src[1] = {1};
    args.sources = alg_test_list(test->list_buf[0], 1024, src, 1);
    CN_CHECK(alg_test_run(test, "betweenness", &args) == CN_OK);
    double ratio_b = 1.0 / (double)(1 + parallel), ratio_c = (double)parallel / (double)(1 + parallel);
    double ratio_to_c = 1.0 / (double)parallel;
    double delta_a = 0.0;
    for (uint64_t k = k_max; k-- > 0;) {
        double delta_b = 0.0 + ratio_b * (1.0 + delta_a);
        double delta_c = 0.0 + ratio_c * (1.0 + delta_a);
        CN_CHECK(test->rows[3 * k + 1].f[1] == delta_b && test->rows[3 * k + 2].f[1] == delta_c);
        double next = 0.0 + (1.0 + delta_b);
        for (uint32_t lane = 0; lane < parallel; lane++) next += ratio_to_c * (1.0 + delta_c);
        delta_a = next;
        CN_CHECK(test->rows[3 * k].f[1] == (k == 0 ? 0.0 : delta_a));
    }
}

static void sigma_overflow_body(void *arg, uint32_t, int *failed)
{
    // 2^70 and 3^60 paths reach the ends.
    diamonds_check(arg, 70, 1, failed);
    if (*failed) return;
    diamonds_check(arg, 60, 2, failed);
}

CN_TEST(u_alg_sigma_overflow)
{
    CN_CHECK(alg_test_body(sigma_overflow_body));
}

// The optimized asan build runs the spec size. -O0 runs the same shape at a smaller size, to stay within the test
// timeout.
#ifdef __OPTIMIZE__
enum : uint32_t { SIGMA_DIAMONDS = 2000 };
#else
enum : uint32_t { SIGMA_DIAMONDS = 400 };
#endif

static void sigma_bigint_body(void *arg, uint32_t, int *failed)
{
    // 3^2000, or about 2^3170 paths (3^400 at -O0): thirds stay correctly rounded through 50-limb counts.
    diamonds_check(arg, SIGMA_DIAMONDS, 2, failed);
}

CN_TEST(u_alg_sigma_bigint)
{
    CN_CHECK(alg_test_body(sigma_bigint_body));
}

static void hops_body(void *arg, uint32_t, int *failed)
{
    static struct alg_test_row plain[512];
    struct alg_test *test = arg;
    uint64_t rng = 11;
    for (uint32_t weighted = 0; weighted < 2; weighted++) {
        dg_reset();
        for (uint64_t id = 1; id <= 200; id++) dg_node(id, 1);
        uint64_t state = rng;
        for (uint64_t rel = 0; rel < 800; rel++) {
            uint64_t lhs = tmp_test_next(&state) % 200 + 1, rhs = tmp_test_next(&state) % 200 + 1;
            if (weighted != 0)
                dg_rel_w(lhs, 1, rhs, rel, 1.0);
            else
                dg_rel(lhs, 1, rhs, rel);
        }
        dg_finish();
        struct alg_args args = alg_test_args();
        args.weight_prop = weighted != 0 ? ALG_TEST_WEIGHT : 0;
        CN_CHECK(alg_test_run(test, "betweenness", &args) == CN_OK);
        CN_CHECK(test->n_rows == 200);
        if (weighted == 0)
            memcpy(plain, test->rows, 200 * sizeof plain[0]);
        else
            CN_CHECK(alg_test_rows_equal(plain, test->rows, 200));
        struct alg_input input = alg_test_input(test);
        struct alg_estimate est;
        CN_CHECK(alg_estimate(&alg_betweenness, &args, &input, &est) == CN_OK);
        // Hops are in the 56-byte node record, alongside the order slot and the result sum. Only the weights add
        // distance to the hop. The adjacency has 201 offsets, 800 ranks and, weighted, 800 weights.
        CN_CHECK(est.state_bytes == (56ull + 8 + VAL_XACC36_BYTES + (weighted != 0 ? VAL_XACC36_BYTES : 0)) * 200 +
                                        201 * 8 + 800 * (weighted != 0 ? 12 : 4));
    }
}

CN_TEST(u_alg_betweenness_hops)
{
    CN_CHECK(alg_test_body(hops_body));
}

static void budget_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    CN_CHECK(alg_test_hold(test, 0));
    // 10,000 sources, each with its own queue opened and closed.
    dg_reset();
    for (uint64_t id = 1; id <= 10000; id++) dg_node(id, 1);
    dg_finish();
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "harmonic", &args) == CN_OK);
    CN_CHECK(test->n_rows == 10000);
    struct val_builder builder = {0};
    struct run_ctx *ctx = &test->base.base.ctx;
    CN_CHECK(val_builder_init(&builder, ctx, FMT_TAG_LIST) == CN_OK);
    for (uint32_t i = 0; i < 2048; i++) {
        uint8_t bytes[16];
        struct alg_test_buf buf = {{alg_test_buf_write}, bytes, 0, sizeof bytes};
        val_ref id = alg_test_int(1 + i % 200);
        CN_CHECK(val_encode(&id, &buf.base) == CN_OK);
        CN_CHECK(val_builder_append(&builder, (cn_slice){bytes, buf.len}) == CN_OK);
    }
    CN_CHECK(val_builder_finish(&builder, &args.sources) == CN_OK && args.sources.tag == FMT_TAG_LOB_REF);
    val_builder_close(&builder);
    CN_CHECK(alg_test_run(test, "harmonic", &args) == CN_OK);
    CN_CHECK(test->n_rows == 200 && test->rows[0].i[0] == 1 && test->rows[199].i[0] == 200);
    lob_drop_temp(ctx, (const lob_loc *)(const void *)args.sources.u.raw);
    CN_CHECK(test->max_slabs <= test->base_slabs + ALG_SLABS_MIN);
    CN_CHECK(tmp_test_slabs(&test->base.base) == test->base_slabs);
}

CN_TEST(u_alg_state_budget)
{
    CN_CHECK(alg_test_body(budget_body));
}

static void bitmap_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    static const uint64_t ids[6] = {0, 5, 2047, 1ull << 32, (1ull << 32) + 1, 1ull << 62};
    dg_reset();
    for (uint32_t i = 0; i < 6; i++) dg_node(ids[i], 1);
    for (uint32_t i = 0; i + 1 < 6; i++) dg_rel(ids[i], 1, ids[i + 1], i);
    dg_finish();
    struct alg_args args = alg_test_args();
    const uint64_t src[1] = {1ull << 62};
    args.sources = alg_test_list(test->list_buf[0], 1024, src, 1);
    args.dir = ALG_DIR_IN;
    CN_CHECK(alg_test_run(test, "bfs", &args) == CN_OK);
    CN_CHECK(test->n_rows == 6);
    for (uint32_t i = 0; i < 6; i++) CN_CHECK(test->rows[i].i[0] == (int64_t)ids[5 - i] && test->rows[i].i[1] == i);
    // An id that lies between present ones is outside the view.
    const uint64_t hole[1] = {6};
    args.sources = alg_test_list(test->list_buf[0], 1024, hole, 1);
    CN_CHECK(alg_test_run(test, "bfs", &args) == CN_ERR_ARGUMENT);
}

CN_TEST(u_alg_rank_bitmap)
{
    CN_CHECK(alg_test_body(bitmap_body));
}

static void pending_body(void *arg, uint32_t, int *failed)
{
    static struct alg_test_row plain[4096];
    struct alg_test *test = arg;
    static const char *const names[] = {"bfs",
                                        "wcc",
                                        "kcore",
                                        "apsp",
                                        "similarity",
                                        "random_walk",
                                        "louvain",
                                        "topological_sort",
                                        "msf",
                                        "matching_bipartite",
                                        "matching_general",
                                        "leiden"};
    dg_reset();
    for (uint64_t id = 1; id <= 30; id++) dg_node(id, 1);
    for (uint64_t id = 1; id < 30; id++) dg_rel(id, 1, id + 1, id);
    for (uint64_t id = 1; id + 2 <= 30; id += 2) dg_rel(id, 1, id + 3 > 30 ? 30 : id + 3, 100 + id);
    dg_finish();
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        struct alg_args args = alg_test_args();
        test->pending_every = 0;
        CN_CHECK(alg_test_run(test, names[i], &args) == CN_OK);
        uint64_t n = test->n_rows;
        CN_CHECK(n > 0);
        memcpy(plain, test->rows, n * sizeof plain[0]);
        test->pending_every = 1;
        CN_CHECK(alg_test_run(test, names[i], &args) == CN_OK);
        test->pending_every = 0;
        CN_CHECK(test->n_rows == n && alg_test_rows_equal(plain, test->rows, n));
    }
}

CN_TEST(u_alg_emit_pending)
{
    CN_CHECK(alg_test_body(pending_body));
}

static void simple_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    dg_reset();
    for (uint64_t id = 1; id <= 3; id++) dg_node(id, 1);
    for (uint64_t rel_id = 1; rel_id <= 3; rel_id++) dg_rel(1, 1, 2, rel_id);
    dg_rel(2, 2, 1, 4);
    dg_rel(1, 1, 1, 5);
    dg_rel(2, 1, 2, 6);
    dg_rel(3, 1, 3, 7);
    dg_finish();
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "kcore", &args) == CN_OK);
    CN_CHECK(test->rows[0].i[1] == 1 && test->rows[1].i[1] == 1 && test->rows[2].i[1] == 0);
    CN_CHECK(alg_test_run(test, "coloring", &args) == CN_OK);
    CN_CHECK(test->rows[0].i[1] == 0 && test->rows[1].i[1] == 1 && test->rows[2].i[1] == 0);
    CN_CHECK(alg_test_run(test, "triangle_count", &args) == CN_OK);
    CN_CHECK(test->rows[0].i[1] == 0 && test->rows[1].i[1] == 0);
    const uint64_t lhs[1] = {1}, rhs[1] = {2};
    args.sources = alg_test_list(test->list_buf[0], 1024, lhs, 1);
    static const char *const keys[2] = {"metric", "targets"};
    const val_ref values[2] = {alg_test_str("preferential_attachment"), alg_test_list(test->list_buf[1], 1024, rhs, 1)};
    args.options = alg_test_map(test->list_buf[2], 1024, keys, values, 2);
    CN_CHECK(alg_test_run(test, "similarity", &args) == CN_OK);
    CN_CHECK(test->n_rows == 1 && test->rows[0].f[2] == 1.0);
}

CN_TEST(u_alg_simple_view)
{
    CN_CHECK(alg_test_body(simple_body));
}

CN_TEST(u_alg_rng_fixed)
{
    // The word is SipHash-2-4, with the seed used twice as the key, of the two words in little-endian. It is pinned so
    // that no change slips by.
    static const uint64_t seeds[3] = {0, 42, UINT64_MAX};
    static const uint64_t pinned[3] = {0x3c6598d1f441f8a4, 0x06bede9615266967, 0x7c65cf3affb903da};
    for (uint32_t i = 0; i < 3; i++) {
        uint8_t key[16], msg[16];
        for (uint32_t byte = 0; byte < 8; byte++) {
            key[byte] = key[8 + byte] = (uint8_t)(seeds[i] >> (8 * byte));
            msg[byte] = (uint8_t)((uint64_t)i >> (8 * byte));
            msg[8 + byte] = (uint8_t)((uint64_t)(7 + i) >> (8 * byte));
        }
        base_siphash sip;
        base_siphash_init(&sip, key, 2, 4, false);
        base_siphash_update(&sip, msg, sizeof msg);
        uint64_t word = alg_rng(seeds[i], i, 7 + i);
        CN_CHECK(word == base_siphash_final(&sip, nullptr));
        CN_CHECK(word == pinned[i]);
    }
}
