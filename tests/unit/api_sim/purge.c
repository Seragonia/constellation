/* Dropped indexes, constraints and graphs give their pages back, whatever call of the purge the machine stops at. */
#include "sim_test.h"

enum : uint32_t { ROWS = 3000, CYCLES = 5, SLACK = 8 };

/* A commit, which starts the maintenance task, then a close, which checkpoints; the task may be cut short. */
static bool cycle(struct sim *sim, bool whole)
{
    return run(sim->conn, "MERGE (n:Beat) SET n.at = coalesce(n.at, 0) + 1") == CN_OK &&
           (!whole || maint_idle(sim->db)) && sim_close(sim) && sim_open(sim);
}

static uint64_t used_pages(struct sim *sim)
{
    for (uint32_t i = 0; i < CYCLES; i++)
        if (!cycle(sim, true)) return UINT64_MAX;
    uint64_t file = 0, spare = 0;
    if (run(sim->conn, "MERGE (n:Beat) SET n.at = coalesce(n.at, 0) + 1") != CN_OK || !maint_idle(sim->db))
        return UINT64_MAX;
    return api_db_pages(sim->db, &file, &spare) == CN_OK ? file - spare : UINT64_MAX;
}

static bool all_run(struct sim *sim, const char *const *texts, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        const cn_status status = run(sim->conn, texts[i]);
        if (status == CN_OK) continue;
        printf("  status %u: %s\n", (unsigned)status, texts[i]);
        return false;
    }
    return true;
}

static bool nodes_create(struct sim *sim)
{
    char text[256];
    snprintf(text, sizeof text,
             "UNWIND range(1, %u) AS i CREATE (:N {i: i, j: i, "
             "k: 'a key of some length, so that its tree has more than a few pages ' + toString(i)})",
             ROWS);
    return run(sim->conn, text) == CN_OK;
}

static const char *const creates[] = {
    "CREATE INDEX a FOR (n:N) ON (n.k)",
    "CREATE CONSTRAINT b FOR (n:N) REQUIRE (n.k, n.i) IS UNIQUE",
    "CREATE FULLTEXT INDEX t FOR (n:N) ON EACH [n.k]",
};
static const char *const drops[] = {
    "DROP INDEX a IF EXISTS",
    "DROP CONSTRAINT b IF EXISTS",
    "DROP INDEX t IF EXISTS",
};
enum : uint32_t { INDEXES = sizeof creates / sizeof *creates };

static bool setup(struct sim *sim, uint64_t seed)
{
    os_sim_reset(seed);
    *sim = (struct sim){0};
    return sim_open(sim) && nodes_create(sim) && run(sim->conn, "CREATE INDEX kept FOR (n:N) ON (n.j)") == CN_OK;
}

/* The machine stops at each call of the builds, or of the drops and the purges after them; then the drops run again.
 * The used pages are at most base, the full check finds nothing and an index is built again. */
static void crash_each(bool building, uint64_t base, int *failed)
{
    static const uint32_t classes[] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_SYNC, OS_SIM_CALL_RESIZE};
    uint32_t crashes = 0;
    for (uint32_t i = 0; i < 3; i++) {
        // A build writes many alike pages: every eleventh call of it.
        for (uint64_t nth = 1;; nth += building ? 11 : 1) {
            struct sim sim;
            CN_CHECK(setup(&sim, 61 + nth) && (building || all_run(&sim, creates, INDEXES)) && cycle(&sim, true));
            const uint64_t cut = os_sim_calls(classes[i]) + nth;
            os_sim_crash_at(classes[i], cut, nth % 2 == 0 ? OS_SIM_CRASH_RANDOM : OS_SIM_CRASH_KEEP, nth);
            bool going = true;
            for (uint32_t k = 0; going && k < INDEXES; k++)
                going = run(sim.conn, (building ? creates : drops)[k]) == CN_OK;
            // Every other run closes the database on a purge under way.
            for (uint32_t c = 0; going && c < CYCLES - 1; c++) going = cycle(&sim, c % 2 == nth % 2);
            const bool crashed = os_sim_calls(classes[i]) >= cut;
            os_sim_fail_clear();
            CN_CHECK(going || crashed);
            if (crashed) {
                (void)sim_close(&sim);
                CN_CHECK(sim_open(&sim));
            }
            CN_CHECK(all_run(&sim, drops, INDEXES));
            const uint64_t left = used_pages(&sim);
            const bool sound = whole(&sim);
            if (!sound || left > base + SLACK)
                printf("  class %u, call %llu: %llu pages\n", classes[i], (unsigned long long)nth,
                       (unsigned long long)left);
            CN_CHECK(sound && left <= base + SLACK);
            CN_CHECK(run(sim.conn, creates[0]) == CN_OK && run(sim.conn, "MATCH (n:N {j: 7}) SET n.j = 8") == CN_OK);
            CN_CHECK(whole(&sim) && sim_close(&sim));
            crashes += crashed;
            if (!crashed) break;
        }
    }
    printf("  %u crashes\n", crashes);
    CN_CHECK(crashes > 0);
}

static void pages_measure(uint64_t *base, int *failed)
{
    struct sim sim;
    CN_CHECK(setup(&sim, 61));
    *base = used_pages(&sim);
    CN_CHECK(all_run(&sim, creates, INDEXES));
    const uint64_t indexed = used_pages(&sim);
    printf("  used pages: %llu, with the indexes %llu\n", (unsigned long long)*base, (unsigned long long)indexed);
    CN_CHECK(*base != UINT64_MAX && indexed != UINT64_MAX && indexed > *base + 4 * SLACK && sim_close(&sim));
}

CN_TEST(f_purge_crash)
{
    uint64_t base = 0;
    pages_measure(&base, failed);
    if (!*failed) crash_each(false, base, failed);
}

CN_TEST(f_idx_building_reopen)
{
    uint64_t base = 0;
    pages_measure(&base, failed);
    if (!*failed) crash_each(true, base, failed);
}

/* A graph of its own whose rows pass the delta's cap: the drain they start folds what every earlier commit left
 * there. */
static bool graph_fill(struct sim *sim)
{
    static char text[1024];
    static const char list[] = "[1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20]";
    int at = snprintf(text, sizeof text, "USE g FOR a IN %s FOR b IN %s FOR c IN %s INSERT (:P {k: a, pad: '", list,
                      list, list);
    memset(text + at, 'x', 600);
    snprintf(text + at + 600, sizeof text - (size_t)at - 600, "'})");
    return run_as(sim->conn, CN_LANG_GQL, "CREATE GRAPH g ANY") == CN_OK &&
           run_as(sim->conn, CN_LANG_GQL, text) == CN_OK && maint_idle(sim->db);
}

/* Three rounds of data under every kind of index, all of it dropped: the file uses no more pages than an empty one, and
 * the last round grows it no more than the one before. */
CN_TEST(u_api_drop_all_pages)
{
    const char *const more[] = {
        creates[0],
        creates[1],
        creates[2],
        "MATCH (n:N) SET n.e = [toFloat(n.i), 1.0, 2.0, 3.0]",
        "CREATE VECTOR INDEX v FOR (n:N) ON (n.e) OPTIONS {indexConfig: {`vector.dimensions`: 4, "
        "`vector.similarity_function`: 'euclidean'}}",
        "MATCH (a:N) WHERE a.i < 1000 MATCH (b:N {k: a.k}) CREATE (a)-[:R {w: a.i}]->(b)",
        "CREATE INDEX r FOR ()-[r:R]-() ON (r.w)",
    };
    const char *const less[] = {
        drops[0], drops[1], drops[2], "DROP INDEX v", "DROP INDEX r", "MATCH (n:N) DETACH DELETE n",
    };
    os_sim_reset(71);
    struct sim sim = {0};
    CN_CHECK(sim_open(&sim));
    const uint64_t empty = used_pages(&sim);
    uint64_t file[3] = {0};
    for (uint32_t round = 0; round < 3; round++) {
        CN_CHECK(nodes_create(&sim) && all_run(&sim, more, sizeof more / sizeof *more));
        const uint64_t full = used_pages(&sim);
        CN_CHECK(all_run(&sim, less, sizeof less / sizeof *less) && graph_fill(&sim));
        CN_CHECK(run_as(sim.conn, CN_LANG_GQL, "DROP GRAPH g") == CN_OK);
        const uint64_t left = used_pages(&sim);
        uint64_t spare = 0;
        CN_CHECK(api_db_pages(sim.db, &file[round], &spare) == CN_OK);
        printf("  round %u: empty %llu, full %llu, dropped %llu, file %llu\n", round, (unsigned long long)empty,
               (unsigned long long)full, (unsigned long long)left, (unsigned long long)file[round]);
        CN_CHECK(empty != UINT64_MAX && full != UINT64_MAX && full > empty + 4 * SLACK);
        // The outcomes of the commits stay, less than a page of them a round.
        CN_CHECK(left <= empty + 2 * SLACK + round && whole(&sim));
    }
    CN_CHECK(file[2] <= file[1] + SLACK && sim_close(&sim));
}
