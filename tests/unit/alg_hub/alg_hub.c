/* A hub of 10^6 neighbours within the 6-slab grant. It has its own executable, so it gets the whole test timeout. */
#include "alg_test.h"

// The optimized asan build runs the spec size. -O0 runs the same shape at a smaller size, to stay within the test
// timeout.
#ifdef __OPTIMIZE__
enum : uint32_t { HUB_LEAVES = 1000000 };
#else
enum : uint32_t { HUB_LEAVES = 100000 };
#endif

static void hub_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    enum : uint64_t { LEAVES = HUB_LEAVES };
    dg_reset();
    for (uint64_t id = 1; id <= LEAVES + 1; id++) dg_node(id, 1);
    for (uint64_t id = 2; id <= LEAVES + 1; id++) dg_rel(1, 1, id, id);
    dg_finish();
    CN_CHECK(alg_test_hold(test, 0));
    struct alg_args args = alg_test_args();
    CN_CHECK(alg_test_run(test, "coloring", &args) == CN_OK);
    CN_CHECK(test->n_rows == LEAVES + 1 && test->rows[0].i[1] == 0 && test->rows[LEAVES].i[1] == 1);
    CN_CHECK(alg_test_run(test, "label_propagation", &args) == CN_OK);
    // Round 1: the hub takes the smallest leaf label and the leaves take the hub's. The rounds alternate from there.
    CN_CHECK(test->n_rows == LEAVES + 1 && test->rows[0].i[1] == 1 && test->rows[1].i[1] == 2);
    // A leaf with r leaves left from it gains r / (2m^2) of modularity, so the last 2L^2 / 10^12 of them stay alone.
    const uint64_t alone = 2 * LEAVES * LEAVES / 1000000000000;
    const int64_t last = alone > 0 ? (int64_t)LEAVES + 1 : 1;
    // Leiden's hub refines through the sorter and the candidate queue.
    static const char *const modular[] = {"louvain", "leiden"};
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(alg_test_run(test, modular[i], &args) == CN_OK);
        CN_CHECK(test->rows[0].i[1] == 1 && test->rows[LEAVES - alone].i[1] == 1 && test->rows[LEAVES].i[1] == last);
        CN_CHECK(test->max_slabs <= test->base_slabs + ALG_SLABS_MIN);
    }
}

CN_TEST(u_alg_hub_count)
{
    CN_CHECK(alg_test_body(hub_body));
}
