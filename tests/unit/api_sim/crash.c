/* The machine stops at a write, sync or resize of a piece of work, and for some runs again during the recovery: what
 * was acknowledged is there, what was not is there whole or not at all, and the full check finds nothing. */
#include "sim_test.h"

struct crash_case {
    bool (*setup)(struct sim *sim);
    bool (*work)(struct sim *sim, uint32_t *acked); /* counts its acknowledged commits */
    bool (*right)(struct sim *sim, uint32_t acked);
    uint32_t stride; /* of the calls stopped at */
};

static bool count_is(struct sim *sim, const char *query, int64_t *count)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value value;
    if (cn_prepare(sim->conn, CN_LANG_OPENCYPHER, query, strlen(query), 0, &stmt, nullptr) != CN_OK) return false;
    bool good = cn_execute(stmt, &result, nullptr) == CN_OK;
    if (good) {
        good = cn_result_next(result, &batch, nullptr) == CN_OK;
        if (good) {
            good = cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64;
            *count = value.u.i64;
            cn_batch_release(batch);
        }
        good = cn_result_close(result) == CN_OK && good;
    }
    return cn_stmt_close(stmt) == CN_OK && good;
}

static void crash_sweep(const struct crash_case *test, int *failed)
{
    static const uint32_t classes[] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_SYNC, OS_SIM_CALL_RESIZE};
    static const uint32_t policies[] = {OS_SIM_CRASH_RANDOM, OS_SIM_CRASH_LOSE, OS_SIM_CRASH_KEEP};
    uint32_t crashes = 0, again = 0;
    for (uint32_t i = 0; i < 3; i++) {
        for (uint64_t nth = 1;; nth += test->stride) {
            struct sim sim = {0};
            uint32_t acked = 0;
            os_sim_reset(nth);
            CN_CHECK(sim_open(&sim) && test->setup(&sim));
            const uint64_t cut = os_sim_calls(classes[i]) + nth;
            os_sim_crash_at(classes[i], cut, policies[nth / test->stride % 3], nth);
            const bool done = test->work(&sim, &acked);
            const bool crashed = os_sim_calls(classes[i]) >= cut;
            os_sim_fail_clear();
            CN_CHECK(done || crashed);
            if (crashed) {
                (void)sim_close(&sim);
                const uint64_t write = os_sim_calls(OS_SIM_CALL_WRITE) + 1 + nth % 7;
                os_sim_crash_at(OS_SIM_CALL_WRITE, write, policies[nth % 3], nth);
                const bool opened = sim_open(&sim);
                const bool twice = os_sim_calls(OS_SIM_CALL_WRITE) >= write;
                os_sim_fail_clear();
                CN_CHECK(opened || twice);
                if (twice) {
                    (void)sim_close(&sim);
                    CN_CHECK(sim_open(&sim));
                }
                again += twice;
            }
            const bool right = test->right(&sim, acked) && whole(&sim);
            if (!right) printf("  class %u, call %llu, %u commits\n", classes[i], (unsigned long long)nth, acked);
            CN_CHECK(right && sim_close(&sim));
            crashes += crashed;
            if (!crashed) break;
        }
    }
    printf("  %u crashes, %u with another in the recovery\n", crashes, again);
    CN_CHECK(crashes > 0 && again > 0);
}

/* ---- commits ---- */

enum : uint32_t { COMMITS = 12 };

/* Every fourth commit fills several log blocks. */
static uint32_t commit_rows(uint32_t commit)
{
    return commit % 4 == 3 ? 400 : 1;
}

static bool nothing(struct sim *)
{
    return true;
}

static bool commits_run(struct sim *sim, uint32_t *acked)
{
    char text[160];
    for (uint32_t i = 0; i < COMMITS; i++) {
        snprintf(text, sizeof text, "UNWIND range(1, %u) AS i CREATE (:C {k: %u, pad: 'some bytes of a row'})",
                 commit_rows(i), i);
        if (run(sim->conn, text) != CN_OK) return false;
        ++*acked;
    }
    return true;
}

static bool commits_right(struct sim *sim, uint32_t acked)
{
    char text[96];
    bool ended = false;
    for (uint32_t i = 0; i < COMMITS; i++) {
        int64_t count = 0;
        snprintf(text, sizeof text, "MATCH (n:C {k: %u}) RETURN count(n)", i);
        if (!count_is(sim, text, &count)) return false;
        if (count != 0 && (ended || count != commit_rows(i) || i > acked)) return false;
        if (count == 0 && i < acked) return false;
        ended = ended || count == 0;
    }
    return true;
}

CN_TEST(f_log_crash_every_write)
{
    crash_sweep(&(struct crash_case){nothing, commits_run, commits_right, 1}, failed);
}

/* ---- a drain ---- */

enum : uint32_t { DRAIN_ROWS = 8000, PAD = 600 };

static bool pads_set(struct sim *sim, const char *head, char letter, const char *tail)
{
    static char text[PAD + 160];
    const int at = snprintf(text, sizeof text, "%s", head);
    memset(text + at, letter, PAD);
    snprintf(text + at + PAD, sizeof text - (size_t)at - PAD, "%s", tail);
    return run(sim->conn, text) == CN_OK;
}

static bool drain_setup(struct sim *sim)
{
    char head[96];
    snprintf(head, sizeof head, "UNWIND range(1, %u) AS i CREATE (:D {k: i, pad: '", DRAIN_ROWS);
    return pads_set(sim, head, 'a', "'})") && maint_idle(sim->db);
}

static bool drain_work(struct sim *sim, uint32_t *acked)
{
    if (!pads_set(sim, "MATCH (n:D) SET n.pad = '", 'b', "'")) return false;
    ++*acked;
    return maint_idle(sim->db) && sim_close(sim) && sim_open(sim);
}

static bool drain_right(struct sim *sim, uint32_t acked)
{
    int64_t old = 0, new = 0;
    return count_is(sim, "MATCH (n:D) WHERE n.pad STARTS WITH 'aaa' RETURN count(n)", &old) &&
           count_is(sim, "MATCH (n:D) WHERE n.pad STARTS WITH 'bbb' RETURN count(n)", &new) &&
           old + new == DRAIN_ROWS && (old == 0 || new == 0) && (acked == 0 || old == 0);
}

CN_TEST(f_drain_crash)
{
    crash_sweep(&(struct crash_case){drain_setup, drain_work, drain_right, 3}, failed);
}

/* ---- a load ---- */

enum : uint32_t { LOAD_ROWS = 20000 };

/* "k", then rows of seven digits, each ended by a line feed. */
static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    uint64_t *at = ctx;
    for (*n = 0; *n < cap && *at < 2 + 8ull * LOAD_ROWS; ++*n, ++*at) {
        const uint64_t digit = (*at + 6) % 8;
        uint64_t row = (*at - 2) / 8;
        for (uint64_t i = digit; i < 6; i++) row /= 10;
        dst[*n] = *at == 0 ? 'k' : digit == 7 ? '\n' : (uint8_t)('0' + row % 10);
    }
    return CN_OK;
}

static bool load(struct sim *sim)
{
    static const char text[] = "COPY T FROM $data {format: 'csv', key: 'k', header: true}";
    uint64_t at = 0;
    const cn_source source = {.struct_size = sizeof source, .read = source_read, .ctx = &at};
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    if (cn_prepare(sim->conn, CN_LANG_OPENCYPHER, text, sizeof text - 1, 0, &stmt, nullptr) != CN_OK) return false;
    cn_status status = cn_bind_source(stmt, "data", 4, &source);
    if (status == CN_OK) status = cn_execute(stmt, &result, nullptr);
    if (status == CN_OK) {
        while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
        cn_result_close(result);
    }
    return cn_stmt_close(stmt) == CN_OK && status == CN_EOF;
}

static bool load_work(struct sim *sim, uint32_t *acked)
{
    if (!load(sim)) return false;
    ++*acked;
    return true;
}

static bool load_right(struct sim *sim, uint32_t acked)
{
    static const char query[] = "MATCH (n:T) RETURN count(n)";
    int64_t count = 0;
    if (!count_is(sim, query, &count) || !(count == LOAD_ROWS || (count == 0 && acked == 0))) return false;
    // The pages of a load cut short come back, and the graph loads again.
    return count != 0 || (whole(sim) && load(sim) && count_is(sim, query, &count) && count == LOAD_ROWS);
}

CN_TEST(f_ld_crash)
{
    crash_sweep(&(struct crash_case){nothing, load_work, load_right, 3}, failed);
}
