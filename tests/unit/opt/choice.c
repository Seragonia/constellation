/* Chooser, clamped arithmetic and KS_HIST row codec. */
#include "opt_test.h"

#include <math.h>

static uint64_t pick_ordinal(const struct opt_cand *cands, uint32_t n)
{
    return cands[opt_pick(cands, n)].ordinal;
}

CN_TEST(u_opt_pick_order)
{
    // Ties at the lowest cost go to the smaller ordinal, in every presentation order.
    const struct opt_cand base[4] = {{50, 60, 3}, {20, 30, 9}, {20, 25, 4}, {90, 95, 1}};
    static const uint8_t perms[24][4] = {
        {0, 1, 2, 3}, {0, 1, 3, 2}, {0, 2, 1, 3}, {0, 2, 3, 1}, {0, 3, 1, 2}, {0, 3, 2, 1}, {1, 0, 2, 3}, {1, 0, 3, 2},
        {1, 2, 0, 3}, {1, 2, 3, 0}, {1, 3, 0, 2}, {1, 3, 2, 0}, {2, 0, 1, 3}, {2, 0, 3, 1}, {2, 1, 0, 3}, {2, 1, 3, 0},
        {2, 3, 0, 1}, {2, 3, 1, 0}, {3, 0, 1, 2}, {3, 0, 2, 1}, {3, 1, 0, 2}, {3, 1, 2, 0}, {3, 2, 0, 1}, {3, 2, 1, 0}};
    for (uint32_t perm = 0; perm < 24; perm++) {
        struct opt_cand item[4];
        for (uint32_t i = 0; i < 4; i++) item[i] = base[perms[perm][i]];
        CN_CHECK(pick_ordinal(item, 4) == 4);
    }
    // The upper bound of the winner is within 100x of its estimate, so it stays, though another candidate has a smaller
    // upper bound.
    const struct opt_cand calm[3] = {{10, 1000, 0}, {15, 20, 1}, {11, 11, 2}};
    CN_CHECK(pick_ordinal(calm, 3) == 0);
    // Past 100x: the smallest upper bound among the candidates within 2x of the cheapest wins, never one past 2x.
    const struct opt_cand risky[4] = {{10, 1e6, 0}, {15, 100, 1}, {19, 200, 2}, {30, 1, 3}};
    for (uint32_t perm = 0; perm < 24; perm++) {
        struct opt_cand item[4];
        for (uint32_t i = 0; i < 4; i++) item[i] = risky[perms[perm][i]];
        CN_CHECK(pick_ordinal(item, 4) == 1);
    }
    // The 2x branch alone: no other candidate is close enough, so the risky winner stays.
    const struct opt_cand alone[2] = {{10, 1e6, 0}, {21, 22, 1}};
    CN_CHECK(pick_ordinal(alone, 2) == 0);
    // Equal upper bounds in the safe pass go to the smaller ordinal.
    const struct opt_cand tied[3] = {{10, 1e6, 5}, {12, 50, 7}, {12, 50, 6}};
    CN_CHECK(pick_ordinal(tied, 3) == 6);
}

static void cost_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    ot_count(STAT_NODES, 0, 0, 1000000000000);
    ot_count(STAT_NODES, 3, 0, 1000000000);
    ot_count(STAT_RELS, 0, 0, 1000000000000000);
    // A cross product of 60 relations of 10^9 rows each (10^540) and a long path: every estimate is finite, and the
    // plan is built.
    plan_ref root = ot_scan(test, ot_label(test, 3), 0);
    for (uint32_t i = 1; i < 60; i++)
        root = ot_join(test, PLAN_JOIN_CROSS, root, ot_scan(test, ot_label(test, 3), 0), false);
    plan_ref path = plan_test_node(test, PLAN_OP_PATH_SEARCH, 1, 0, root);
    path = ot_set(test, path, OT_PARAMS(test, (struct plan_path_search){.from_col = 0, .path_col = 60, .to_col = 61}),
                  0, 0);
    root = plan_test_node(test, PLAN_OP_RESULT, 1, 0, path);
    plan_ref out = 0;
    CN_CHECK(ot_compile(test, root, 0, &out, nullptr) == CN_OK && out != 0);
    static struct ot_rows rows;
    // The 121 operators, reordered, under a Project that gives back the logical column order.
    CN_CHECK(ot_explain(test, out, &rows) && rows.n == 122 && rows.row[1].op == PLAN_OP_PROJECT);
    for (uint32_t i = 0; i < rows.n; i++) {
        struct plan_card item = rows.row[i].card;
        CN_CHECK(isfinite(item.est) && isfinite(item.upper) && item.upper <= OPT_CLAMP_MAX && item.lower <= item.est &&
                 item.est <= item.upper);
    }
    CN_CHECK(rows.row[0].card.upper == OPT_CLAMP_MAX && rows.row[2].card.est == OPT_CLAMP_MAX);
    plan_arena_unpin_all(&test->arena);
}

CN_TEST(u_opt_cost_finite)
{
    CN_CHECK(opt_mul(1e200, 1e200) == OPT_CLAMP_MAX && opt_add(OPT_CLAMP_MAX, OPT_CLAMP_MAX) == OPT_CLAMP_MAX);
    CN_CHECK(opt_clamp(NAN) == OPT_CLAMP_MAX && opt_clamp(-INFINITY) == 0 && opt_clamp(INFINITY) == OPT_CLAMP_MAX);
    CN_CHECK(opt_mul(OPT_CLAMP_MAX, 0) == 0);
    struct opt_work huge = {1e300, 0, 1e300, 1e300, 1e300, 1e300, 1e300};
    double item = opt_cost(ot_costs(), &huge);
    CN_CHECK(isfinite(item) && item == OPT_CLAMP_MAX);
    // 10 random pages at queue depth 1, 1 MiB read, 1,000 rows, nothing spilled.
    struct opt_work small = {10, 1, 1048576, 1000, 0.05, 0, 0};
    CN_CHECK(ot_near(opt_cost(ot_costs(), &small), 1000 + 1048576 / 3221.225472 + 50));
    CN_CHECK(ot_run(cost_body));
}

CN_TEST(u_opt_hist_row)
{
    struct opt_hist_row row = {.rows_le = 1ull << 40, .distinct = 12345};
    for (uint32_t i = 0; i < OPT_KEY_PREFIX; i++) row.bound[i] = (uint8_t)(i * 3 + 1);
    uint8_t bytes[OPT_HIST_ROW_BYTES];
    CN_CHECK(opt_hist_encode(&row, bytes) == CN_OK);
    CN_CHECK(bytes[OPT_KEY_PREFIX + 5] == 1 && bytes[OPT_KEY_PREFIX + 8] == 0x39);
    struct opt_hist_row back;
    CN_CHECK(opt_hist_decode((cn_slice){bytes, sizeof bytes}, &back) == CN_OK && memcmp(&back, &row, sizeof row) == 0);
    // Exact length only.
    CN_CHECK(opt_hist_decode((cn_slice){bytes, sizeof bytes - 1}, &back) == CN_ERR_CORRUPT_PAGE);
    uint8_t longer[OPT_HIST_ROW_BYTES + 1] = {0};
    memcpy(longer, bytes, sizeof bytes);
    CN_CHECK(opt_hist_decode((cn_slice){longer, sizeof longer}, &back) == CN_ERR_CORRUPT_PAGE);
    // More distinct values than rows, and a count past 2^63, are refused both ways.
    struct opt_hist_row bad = row;
    bad.distinct = bad.rows_le + 1;
    CN_CHECK(opt_hist_encode(&bad, bytes) == CN_ERR_CORRUPT_PAGE);
    bad = row;
    bad.rows_le = (uint64_t)INT64_MAX + 1;
    CN_CHECK(opt_hist_encode(&bad, bytes) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(opt_hist_encode(&row, bytes) == CN_OK);
    bytes[OPT_KEY_PREFIX + 8 + 7] = 0x80;
    CN_CHECK(opt_hist_decode((cn_slice){bytes, sizeof bytes}, &back) == CN_ERR_CORRUPT_PAGE);
}
