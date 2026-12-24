/* Small graphs: every row of a roster, and the same rows without memory for the state, and parked at every turn. */
#include "alg_test.h"

/* 1 -> 2, 1 -> 3, 2 -> 4, 3 -> 4, 4 -> 5, 5 -> 4, and 6 alone. */
static void graph_small(bool weighted)
{
    dg_reset();
    for (uint64_t id = 1; id <= 6; id++) dg_node(id, 1);
    static const uint64_t ends[6][2] = {{1, 2}, {1, 3}, {2, 4}, {3, 4}, {4, 5}, {5, 4}};
    static const double weights[6] = {1, 5, 1, 1, 2, 1};
    for (uint32_t i = 0; i < 6; i++) {
        if (weighted)
            dg_rel_w(ends[i][0], 1, ends[i][1], 10 + i, weights[i]);
        else
            dg_rel(ends[i][0], 1, ends[i][1], 10 + i);
    }
    dg_finish();
}

/* Two 4-cliques 1-4 and 5-8 joined by 4 - 5, written once each way with a parallel copy of 1 - 2 and a self-loop. */
static void graph_cliques(void)
{
    dg_reset();
    for (uint64_t id = 1; id <= 8; id++) dg_node(id, 1);
    uint64_t rel = 100;
    for (uint64_t base = 1; base <= 5; base += 4)
        for (uint64_t lhs = base; lhs < base + 4; lhs++)
            for (uint64_t rhs = lhs + 1; rhs < base + 4; rhs++) dg_rel(lhs, 1, rhs, rel++);
    dg_rel(4, 1, 5, rel++);
    dg_rel(2, 1, 1, rel++);
    dg_rel(3, 1, 3, rel++);
    dg_finish();
}

static int64_t col_i(const struct alg_test *test, int64_t id, uint32_t col)
{
    const struct alg_test_row *row = alg_test_find(test, id);
    return row == nullptr ? INT64_MIN : row->i[col];
}

static double col_f(const struct alg_test *test, int64_t id, uint32_t col)
{
    const struct alg_test_row *row = alg_test_find(test, id);
    return row == nullptr ? NAN : row->f[col];
}

static void roster_traversals(struct alg_test *test, int *failed)
{
    graph_small(false);
    struct alg_args args = alg_test_args();
    const uint64_t one[1] = {1};
    args.sources = alg_test_list(test->list_buf[0], 1024, one, 1);
    CN_CHECK(alg_test_run(test, "bfs", &args) == CN_OK);
    CN_CHECK(test->n_rows == 5 && col_i(test, 1, 1) == 0 && col_i(test, 3, 1) == 1 && col_i(test, 4, 1) == 2);
    CN_CHECK(col_i(test, 5, 1) == 3 && alg_test_find(test, 6) == nullptr);
    CN_CHECK(test->rows[3].pos.major == 2 && test->rows[3].pos.minor == 0 && test->rows[2].pos.minor == 1);
    CN_CHECK(alg_test_run(test, "khop", &args) == CN_OK);
    CN_CHECK(test->n_rows == 3);

    CN_CHECK(alg_test_run(test, "closeness", &args) == CN_OK);
    // Node 1 reaches 4 of 5 others at 1 + 1 + 2 + 3 = 7: (4/5) * (4/7).
    CN_CHECK(test->n_rows == 1 && col_f(test, 1, 1) == (4.0 / 5.0) * (4.0 / 7.0));
    CN_CHECK(alg_test_run(test, "harmonic", &args) == CN_OK);
    CN_CHECK(col_f(test, 1, 1) == 1.0 + 1.0 + 0.5 + 1.0 / 3.0);
    CN_CHECK(alg_test_run(test, "apsp", &args) == CN_OK);
    CN_CHECK(test->n_rows == 5 && test->rows[4].i[1] == 5 && test->rows[4].f[2] == 3.0);

    graph_small(true);
    args.weight_prop = ALG_TEST_WEIGHT;
    CN_CHECK(alg_test_run(test, "sssp", &args) == CN_OK);
    // 1 -> 3 costs 5, but 1 -> 2 -> 4 costs 2, so 3 stays at 5 and 5 is at 4.
    CN_CHECK(test->n_rows == 5 && col_f(test, 3, 1) == 5.0 && col_f(test, 4, 1) == 2.0 && col_f(test, 5, 1) == 4.0);
    CN_CHECK(col_i(test, 4, 2) == 2 && alg_test_find(test, 1)->tag[2] == FMT_TAG_NULL);
}

static void roster_components(struct alg_test *test, int *failed)
{
    graph_small(false);
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "wcc", &args) == CN_OK);
    CN_CHECK(test->n_rows == 6 && col_i(test, 5, 1) == 1 && col_i(test, 6, 1) == 6);
    CN_CHECK(alg_test_run(test, "scc", &args) == CN_OK);
    CN_CHECK(col_i(test, 5, 1) == 4 && col_i(test, 4, 1) == 4 && col_i(test, 2, 1) == 2 && col_i(test, 1, 1) == 1);
    CN_CHECK(alg_test_run(test, "has_cycle", &args) == CN_OK);
    CN_CHECK(test->n_rows == 1 && test->rows[0].tag[0] == FMT_TAG_TRUE);
    CN_CHECK(alg_test_run(test, "topological_sort", &args) == CN_ERR_ARGUMENT);

    dg_reset();
    for (uint64_t id = 1; id <= 6; id++) dg_node(id, 1);
    dg_rel(1, 1, 3, 1);
    dg_rel(1, 1, 2, 2);
    dg_rel(2, 1, 4, 3);
    dg_rel(3, 1, 4, 4);
    dg_rel(6, 1, 5, 5);
    dg_finish();
    CN_CHECK(alg_test_run(test, "topological_sort", &args) == CN_OK);
    // Ready nodes in id order: 1, then 2 and 3 before 4, while 6 waits until it is the smallest.
    static const int64_t order[6] = {1, 2, 3, 4, 6, 5};
    CN_CHECK(test->n_rows == 6);
    for (uint32_t i = 0; i < 6; i++) CN_CHECK(test->rows[i].i[0] == order[i] && test->rows[i].i[1] == i);
    CN_CHECK(alg_test_run(test, "has_cycle", &args) == CN_OK);
    CN_CHECK(test->rows[0].tag[0] == FMT_TAG_FALSE);

    graph_small(true);
    args.weight_prop = ALG_TEST_WEIGHT;
    CN_CHECK(alg_test_run(test, "msf", &args) == CN_OK);
    // Weights 1 (10), 1 (12), 1 (13) and 1 (15) are kept, then 2 (14) closes 4 - 5 again and 5 (11) closes 1 - 3.
    CN_CHECK(test->n_rows == 4 && test->rows[0].i[0] == 10 && test->rows[1].i[0] == 12);
    CN_CHECK(test->rows[2].i[0] == 13 && test->rows[3].i[0] == 15);
}

static void roster_simple_view(struct alg_test *test, int *failed)
{
    graph_cliques();
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "triangle_count", &args) == CN_OK);
    CN_CHECK(test->n_rows == 8 && col_i(test, 1, 1) == 3 && col_i(test, 4, 1) == 3 && col_i(test, 5, 1) == 3);
    CN_CHECK(alg_test_run(test, "local_clustering", &args) == CN_OK);
    CN_CHECK(col_f(test, 1, 1) == 1.0 && col_f(test, 4, 1) == 0.5);
    CN_CHECK(alg_test_run(test, "kcore", &args) == CN_OK);
    CN_CHECK(col_i(test, 1, 1) == 3 && col_i(test, 8, 1) == 3);
    CN_CHECK(alg_test_run(test, "coloring", &args) == CN_OK);
    CN_CHECK(col_i(test, 1, 1) == 0 && col_i(test, 2, 1) == 1 && col_i(test, 4, 1) == 3 && col_i(test, 5, 1) == 0);
    CN_CHECK(alg_test_run(test, "label_propagation", &args) == CN_OK);
    CN_CHECK(test->n_rows == 8);
    CN_CHECK(alg_test_run(test, "louvain", &args) == CN_OK);
    CN_CHECK(col_i(test, 1, 1) == 1 && col_i(test, 4, 1) == 1 && col_i(test, 5, 1) == 5 && col_i(test, 8, 1) == 5);
    CN_CHECK(alg_test_run(test, "leiden", &args) == CN_OK);
    CN_CHECK(col_i(test, 1, 1) == 1 && col_i(test, 4, 1) == 1 && col_i(test, 5, 1) == 5 && col_i(test, 8, 1) == 5);

    const uint64_t pair_a[1] = {1}, pair_b[1] = {2};
    args.sources = alg_test_list(test->list_buf[0], 1024, pair_a, 1);
    const char *const keys[2] = {"metric", "targets"};
    const val_ref values[2] = {alg_test_str("jaccard"), alg_test_list(test->list_buf[1], 1024, pair_b, 1)};
    args.options = alg_test_map(test->list_buf[2], 1024, keys, values, 2);
    CN_CHECK(alg_test_run(test, "similarity", &args) == CN_OK);
    // N(1) = {2, 3, 4}, N(2) = {1, 3, 4}: 2 in common out of 4.
    CN_CHECK(test->n_rows == 1 && test->rows[0].f[2] == 0.5);
    args.options = alg_test_map(test->list_buf[2], 1024, keys, values, 1);
    CN_CHECK(alg_test_run(test, "similarity", &args) == CN_OK);
    // Top k from 1: 2 and 3 score 2 / 4, 4 scores 2 / 5 and 5 scores 1 / 6.
    CN_CHECK(test->n_rows == 4 && test->rows[0].i[1] == 2 && test->rows[3].i[1] == 5);
}

static void roster_ranks(struct alg_test *test, int *failed)
{
    graph_small(false);
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "pagerank", &args) == CN_OK);
    double sum = 0;
    for (uint64_t row = 0; row < test->n_rows; row++) sum += test->rows[row].f[1];
    CN_CHECK(test->n_rows == 6 && fabs(sum - 1.0) < 1e-9 && col_f(test, 4, 1) > col_f(test, 2, 1));

    args.seed = 42;
    const char *const keys[1] = {"walk_length"};
    const val_ref values[1] = {alg_test_int(4)};
    args.options = alg_test_map(test->list_buf[2], 1024, keys, values, 1);
    CN_CHECK(alg_test_run(test, "random_walk", &args) == CN_OK);
    // Node 6 has no edge, so its walk is a single row. Each step follows a relationship.
    CN_CHECK(test->rows[test->n_rows - 1].i[2] == 6 && test->rows[test->n_rows - 1].i[1] == 0);
    for (uint64_t row = 1; row < test->n_rows; row++) {
        const struct alg_test_row *lhs = &test->rows[row - 1], *rhs = &test->rows[row];
        if (lhs->i[0] != rhs->i[0]) continue;
        bool edge = (lhs->i[2] == 1 && (rhs->i[2] == 2 || rhs->i[2] == 3)) ||
                    ((lhs->i[2] == 2 || lhs->i[2] == 3) && rhs->i[2] == 4) || (lhs->i[2] == 4 && rhs->i[2] == 5) ||
                    (lhs->i[2] == 5 && rhs->i[2] == 4);
        CN_CHECK(edge && rhs->i[1] == lhs->i[1] + 1);
    }

    args.options = alg_test_args().options;
    CN_CHECK(alg_test_run(test, "betweenness", &args) == CN_OK);
    // Paths through 4: 1-5, 2-5 and 3-5. Paths through 2 and through 3: half of 1-4 and of 1-5 each. Paths through 5:
    // none.
    CN_CHECK(col_f(test, 4, 1) == 3.0 && col_f(test, 2, 1) == 1.0 && col_f(test, 5, 1) == 0.0);
}

static void roster_flows(struct alg_test *test, int *failed)
{
    // Capacities 1 -> 2 (3), 1 -> 3 (2), 2 -> 3 (1), 2 -> 4 (2) and 3 -> 4 (3), from 1 to 4.
    dg_reset();
    for (uint64_t id = 1; id <= 4; id++) dg_node(id, 1);
    dg_rel_i(1, 1, 2, 1, 3);
    dg_rel_i(1, 1, 3, 2, 2);
    dg_rel_i(2, 1, 3, 3, 1);
    dg_rel_i(2, 1, 4, 4, 2);
    dg_rel_i(3, 1, 4, 5, 3);
    dg_finish();
    struct alg_args args = alg_test_args();
    const uint64_t src[1] = {1};
    args.sources = alg_test_list(test->list_buf[0], 1024, src, 1);
    args.weight_prop = ALG_TEST_WEIGHT;
    const char *const keys[1] = {"target"};
    const val_ref values[1] = {alg_test_int(4)};
    args.options = alg_test_map(test->list_buf[2], 1024, keys, values, 1);
    CN_CHECK(alg_test_run(test, "max_flow", &args) == CN_OK);
    CN_CHECK(test->n_rows == 1 && test->rows[0].tag[0] == FMT_TAG_INTEGER && test->rows[0].i[0] == 5);
    CN_CHECK(alg_test_run(test, "min_cut", &args) == CN_OK);
    // Both relationships out of 1 are saturated, so the source side is {1}.
    CN_CHECK(test->n_rows == 2 && test->rows[0].i[0] == 1 && test->rows[1].i[0] == 2);

    // Decimal capacities stay exact: 0.1 + 0.2 leaves 1, not 0.30000000000000004.
    dg_reset();
    for (uint64_t id = 1; id <= 4; id++) dg_node(id, 1);
    dg_rel_dec(1, 1, 2, 1, "0.1");
    dg_rel_dec(1, 1, 3, 2, "0.20");
    dg_rel_i(2, 1, 3, 3, 1);
    dg_rel_dec(2, 1, 4, 4, "0.2");
    dg_rel_dec(3, 1, 4, 5, "3E-1");
    dg_finish();
    CN_CHECK(alg_test_run(test, "max_flow", &args) == CN_OK);
    CN_CHECK(test->n_rows == 1 && test->rows[0].tag[0] == FMT_TAG_DECIMAL && test->rows[0].i[0] == 3 &&
             test->rows[0].f[0] == 1.0);
    // Integers past int64 come out as decimals: two relationships of 2^62 + 2^62 + 2^62.
    dg_reset();
    for (uint64_t id = 1; id <= 4; id++) dg_node(id, 1);
    dg_rel_i(1, 1, 4, 1, INT64_C(1) << 62);
    dg_rel_i(1, 1, 4, 2, INT64_C(1) << 62);
    dg_rel_i(1, 1, 4, 3, INT64_C(1) << 62);
    dg_finish();
    CN_CHECK(alg_test_run(test, "max_flow", &args) == CN_OK);
    CN_CHECK(test->n_rows == 1 && test->rows[0].tag[0] == FMT_TAG_DECIMAL);

    // Left 1, 2, 3; right 4, 5, 6: 1 - 4, 1 - 5, 2 - 4, 3 - 5, 3 - 6.
    dg_reset();
    for (uint64_t id = 1; id <= 6; id++) dg_node(id, 1);
    dg_rel(1, 1, 4, 1);
    dg_rel(1, 1, 5, 2);
    dg_rel(4, 1, 2, 3);
    dg_rel(3, 1, 5, 4);
    dg_rel(3, 1, 6, 5);
    dg_finish();
    args = alg_test_args();
    CN_CHECK(alg_test_run(test, "matching_bipartite", &args) == CN_OK);
    CN_CHECK(test->n_rows == 3);
    dg_reset();
    for (uint64_t id = 1; id <= 3; id++) dg_node(id, 1);
    dg_rel(1, 1, 2, 1);
    dg_rel(2, 1, 3, 2);
    dg_rel(3, 1, 1, 3);
    dg_finish();
    CN_CHECK(alg_test_run(test, "matching_bipartite", &args) == CN_ERR_ARGUMENT);
    CN_CHECK(alg_test_run(test, "matching_general", &args) == CN_OK);
    CN_CHECK(test->n_rows == 1 && test->rows[0].i[0] == 1);

    // The cycle 1 - 2 - 3 - 4 - 5 - 1 with 6 on 1: the search from 5 meets the blossom {1 .. 5} before 6.
    dg_reset();
    for (uint64_t id = 1; id <= 6; id++) dg_node(id, 1);
    for (uint64_t id = 1; id <= 5; id++) dg_rel(id, 1, id % 5 + 1, id);
    dg_rel(6, 1, 1, 6);
    dg_rel(2, 1, 3, 7);
    dg_rel(6, 1, 6, 8);
    dg_finish();
    CN_CHECK(alg_test_run(test, "matching_general", &args) == CN_OK);
    CN_CHECK(test->n_rows == 3 && test->rows[0].i[0] == 6 && test->rows[1].i[0] == 2 && test->rows[2].i[0] == 4);
}

static void roster_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    roster_traversals(test, failed);
    if (*failed) return;
    roster_components(test, failed);
    if (*failed) return;
    roster_simple_view(test, failed);
    if (*failed) return;
    roster_ranks(test, failed);
    if (*failed) return;
    roster_flows(test, failed);
    CN_CHECK(dg_open_iters() == 0);
}

CN_TEST(u_alg_roster_small)
{
    CN_CHECK(alg_test_body(roster_body));
}

/* Each entry in memory, parked and unparked at every turn, and on pages from the start: the same rows. */
static void park_body(void *arg, uint32_t, int *failed)
{
    static struct alg_test_row plain[1u << 15];
    struct alg_test *test = arg;
    static const char *const names[] = {"bfs",
                                        "wcc",
                                        "scc",
                                        "kcore",
                                        "pagerank",
                                        "louvain",
                                        "coloring",
                                        "betweenness",
                                        "harmonic",
                                        "label_propagation",
                                        "triangle_count",
                                        "matching_general",
                                        "leiden"};
    // 2,000 nodes and 8,000 relationships, so a run takes several turns; the per-source ones start from 20 nodes.
    dg_reset();
    for (uint64_t id = 1; id <= 2000; id++) dg_node(id * 3, 1);
    uint64_t rng = 7;
    for (uint64_t rel = 0; rel < 8000; rel++) {
        uint64_t lhs = tmp_test_next(&rng) % 2000, rhs = tmp_test_next(&rng) % 2000;
        dg_rel(lhs * 3 + 3, 1, rhs * 3 + 3, rel);
    }
    dg_finish();
    uint64_t sources[20];
    for (uint32_t i = 0; i < 20; i++) sources[i] = 3 * (i * 97 % 2000) + 3;
    struct alg_args args = alg_test_args();
    args.sources = alg_test_list(test->list_buf[0], 1024, sources, 20);
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        test->park_each_turn = false;
        CN_CHECK(alg_test_run(test, names[i], &args) == CN_OK);
        CN_CHECK(test->steps > 2);
        uint64_t n = test->n_rows;
        memcpy(plain, test->rows, n * sizeof plain[0]);
        test->park_each_turn = true;
        CN_CHECK(alg_test_run(test, names[i], &args) == CN_OK);
        CN_CHECK(test->n_rows == n && alg_test_rows_equal(plain, test->rows, n));
        test->park_each_turn = false;
        // No memory to grow by, then too little for all: the arrays that do not get it are on pages.
        for (uint32_t room = 0; room <= 3; room += 3) {
            CN_CHECK(alg_test_hold(test, room));
            CN_CHECK(alg_test_run(test, names[i], &args) == CN_OK);
            CN_CHECK(test->max_slabs <= test->base_slabs + ALG_SLABS_MIN + room);
            alg_test_release(test);
            CN_CHECK(test->n_rows == n && alg_test_rows_equal(plain, test->rows, n));
        }
    }
}

CN_TEST(u_alg_park_equal)
{
    CN_CHECK(alg_test_body(park_body));
}
