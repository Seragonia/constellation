/* f_api_open_sweep, f_api_call_sweep: the public calls on os_sim, with one failure at each fallible call in turn. */
#include "cn_test.h"
#include "constellation.h"
#include "mem.h"
#include "os_sim.h"
#include "os_sim_internal.h"
#include "sch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum phase : uint32_t { FIRST_OPEN, LATER_OPEN, CONNECT, PREPARE, EXECUTE, NEXT, PHASES };

/* The classes of calls that a fault can target: os_sim's, then the failure points of mem and sch where those layers
 * have them. A class with no hook makes no call. */
enum : uint32_t { CLASS_MEM = OS_SIM_CALLS, CLASS_SCH, CLASSES };

static const char statement[] = "UNWIND range(1, 2000) AS i CREATE (:N {i: i}) RETURN i";

static const char join[] = "MATCH (a:N), (b:N) WHERE b.i = a.i + 1 RETURN count(*)";

struct run {
    const char *query;
    uint64_t limit;
    cn_db db[2];
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    bool opened[2], connected, prepared, executed;
};

static const cn_open_options options = {
    .flags = CN_OPEN_ALLOW_UNVERIFIED_FS, .struct_size = sizeof options, .memory_limit = 32ull << 20, .threads = 2};

static uint64_t calls_of(uint32_t call_class)
{
    if (call_class < OS_SIM_CALLS) return os_sim_calls(call_class);
#ifdef MEM_TEST_FAULTS
    if (call_class == CLASS_MEM) return mem_test_calls();
#endif
#ifdef SCH_TEST_FAULTS
    if (call_class == CLASS_SCH) return sch_test_calls();
#endif
    return 0;
}

/* Fails call number nth of the class with the status that the real layer would give. */
static void arm(uint32_t call_class, uint64_t nth)
{
    if (call_class == OS_SIM_CALL_RESERVE || call_class == OS_SIM_CALL_COMMIT || call_class == OS_SIM_CALL_THREAD)
        os_sim_fail_nth(call_class, nth, OS_SIM_FAIL, CN_ERR_OS_COMMIT, false);
    else if (call_class < OS_SIM_CALLS)
        os_sim_fail_nth(call_class, nth, OS_SIM_FAIL, CN_ERR_IO, false);
#ifdef MEM_TEST_FAULTS
    if (call_class == CLASS_MEM) mem_test_fail_nth(nth);
#endif
#ifdef SCH_TEST_FAULTS
    if (call_class == CLASS_SCH) sch_test_fail_nth(nth);
#endif
}

static void disarm(void)
{
    os_sim_fail_clear();
#ifdef MEM_TEST_FAULTS
    mem_test_fail_nth(0);
#endif
#ifdef SCH_TEST_FAULTS
    sch_test_fail_nth(0);
#endif
}

static cn_status open_db(uint32_t i, struct run *run)
{
    const char *path = i == 0 ? "C:\\a.cndb" : "C:\\b.cndb";
    cn_open_options opts = options;
    opts.memory_limit = run->limit;
    cn_status status = cn_open(path, strlen(path), &opts, &run->db[i], nullptr);
    run->opened[i] = status == CN_OK;
    return status;
}

static cn_status made(cn_status status, bool *handle)
{
    *handle = status == CN_OK;
    return status;
}

static cn_status drain(cn_result result)
{
    cn_batch batch;
    cn_status status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status call(enum phase phase, struct run *run)
{
    switch (phase) {
    case FIRST_OPEN: return open_db(0, run);
    case LATER_OPEN: return open_db(1, run);
    case CONNECT: {
        cn_status status = made(cn_connect(run->db[0], &run->conn, nullptr), &run->connected);
        if (status != CN_OK || run->query != join) return status;
        cn_stmt setup;
        cn_result rows;
        status = cn_prepare(run->conn, CN_LANG_OPENCYPHER, statement, strlen(statement), 0, &setup, nullptr);
        if (status != CN_OK) return status;
        status = cn_execute(setup, &rows, nullptr);
        if (status == CN_OK) {
            status = drain(rows);
            cn_result_close(rows);
        }
        cn_stmt_close(setup);
        return status;
    }
    case PREPARE:
        return made(cn_prepare(run->conn, CN_LANG_OPENCYPHER, run->query, strlen(run->query), 0, &run->stmt, nullptr),
                    &run->prepared);
    case EXECUTE: return made(cn_execute(run->stmt, &run->result, nullptr), &run->executed);
    case NEXT: return drain(run->result);
    default: return CN_ERR_INTERNAL;
    }
}

/* What a failed call must leave as it found it: open files and directories and, after a failed first open, the
 * committed memory, the runtime's threads and the process marker. */
struct held {
    uint64_t files;
    uint32_t dirs;
    uint64_t committed;
    uint32_t live;
    bool claimed;
};

static struct held held_now(void)
{
    return (struct held){.files = os_sim.files_used,
                         .dirs = os_sim.dirs_used,
                         .committed = os_sim.committed,
                         .live = os_sim.live,
                         .claimed = os_sim.claimed};
}

static void close_all(struct run *run, int *failed)
{
    if (run->executed) CN_CHECK(cn_result_close(run->result) == CN_OK);
    if (run->prepared) CN_CHECK(cn_stmt_close(run->stmt) == CN_OK);
    if (run->connected) CN_CHECK(cn_disconnect(run->conn) == CN_OK);
    for (uint32_t i = 2; i-- > 0;)
        if (run->opened[i]) CN_CHECK(cn_close(run->db[i]) == CN_OK);
    *run = (struct run){.query = run->query, .limit = run->limit};
}

/* After the call failed: a halted database is opened again, which recovers it, and the statement runs. A failed
 * cn_result_next leaves the connection able to run the statement again. Any other failed call succeeds when it is made
 * again. */
static cn_status again(enum phase phase, struct run *run, int *failed)
{
    struct cn_db_health health = {.struct_size = sizeof health};
    if (phase >= CONNECT && cn_db_health(run->db[0], &health) == CN_OK && health.halted != CN_OK) {
        close_all(run, failed);
        cn_status status = CN_OK;
        for (enum phase p = FIRST_OPEN; p <= NEXT && status == CN_OK; p++)
            if (p != LATER_OPEN) status = call(p, run);
        return status;
    }
    if (phase == NEXT) {
        if (cn_result_close(run->result) != CN_OK || cn_stmt_close(run->stmt) != CN_OK) return CN_ERR_INTERNAL;
        run->executed = run->prepared = false;
        cn_status status = CN_OK;
        for (enum phase p = PREPARE; p <= NEXT && status == CN_OK; p++) status = call(p, run);
        return status;
    }
    return call(phase, run);
}

/* For each class and each position n in it, from 1 until the phase makes fewer than n calls of the class: reset, run
 * the earlier phases, and fail call n of the class inside the phase. Then check what the failure left, that the call
 * then succeeds, and that the run closes clean. *fired counts the faults that fired. */
static void sweep(enum phase phase, const char *query, uint64_t limit, uint32_t *fired, int *failed)
{
    *fired = 0;
    for (uint32_t call_class = 0; call_class < CLASSES; call_class++) {
        for (uint64_t n = 1;; n++) {
            struct run run = {.query = query, .limit = limit};
            os_sim_reset(n * CLASSES + call_class);
            const struct held start = held_now();
            for (enum phase p = FIRST_OPEN; p < phase; p++) {
                if (p == LATER_OPEN && phase > LATER_OPEN) continue;
                CN_CHECK(call(p, &run) == CN_OK);
            }
            const struct held before = held_now();
            uint64_t base = calls_of(call_class);
            arm(call_class, base + n);
            cn_status status = call(phase, &run);
            bool hit = calls_of(call_class) >= base + n;
            disarm();
            if (status != CN_OK) {
                const struct held after = held_now();
                bool clean = after.files == before.files && after.dirs == before.dirs;
                if (phase == FIRST_OPEN)
                    clean = clean && after.committed == start.committed && after.live == 0 && !after.claimed;
                cn_status next = clean ? again(phase, &run, failed) : CN_OK;
                if (!clean || next != CN_OK)
                    printf("  phase %u, class %u, call %llu: status %u, then %u; files %llx dirs %x committed %llu "
                           "threads %u claimed %d\n",
                           (unsigned)phase, call_class, (unsigned long long)n, (unsigned)status, (unsigned)next,
                           (unsigned long long)after.files, after.dirs, (unsigned long long)after.committed, after.live,
                           (int)after.claimed);
                if (!clean || next != CN_OK) close_all(&run, failed);
                CN_CHECK(clean && next == CN_OK);
            }
            close_all(&run, failed);
            const struct held end = held_now();
            CN_CHECK(end.files == 0 && end.dirs == 0 && end.live == 0 && !end.claimed);
            CN_CHECK(end.committed == start.committed);
            *fired += hit;
            if (!hit || *failed) break;
        }
    }
}

CN_TEST(f_api_open_sweep)
{
    uint32_t fired = 0;
    for (enum phase phase = FIRST_OPEN; phase <= LATER_OPEN && !*failed; phase++) {
        sweep(phase, statement, options.memory_limit, &fired, failed);
        CN_CHECK(fired > 0);
    }
}

/* cn_connect and cn_result_next of a spooled result make no OS call, so their faults come from the points of mem and
 * sch. */
CN_TEST(f_api_call_sweep)
{
#if defined(MEM_TEST_FAULTS) && defined(SCH_TEST_FAULTS)
    const bool points = true;
#else
    const bool points = false;
#endif
    uint32_t fired = 0;
    for (enum phase phase = CONNECT; phase < PHASES && !*failed; phase++) {
        sweep(phase, statement, options.memory_limit, &fired, failed);
        CN_CHECK(fired > 0 || (!points && (phase == CONNECT || phase == NEXT)));
    }
}

#ifdef SCH_TEST_FAULTS
static int64_t count_rows(struct run *run)
{
    cn_batch batch;
    cn_value value = {0};
    if (call(EXECUTE, run) != CN_OK) return -1;
    if (cn_result_next(run->result, &batch, nullptr) == CN_OK) {
        (void)cn_batch_value(batch, 0, 0, &value);
        (void)cn_batch_release(batch);
    }
    (void)cn_result_close(run->result);
    return value.type == CN_TYPE_INT64 ? value.u.i64 : -1;
}

/* A commit, a rollback and a disconnect that find the scheduler full: only the commit may refuse, saying that the
 * transaction is still open, and the same call then ends it. */
CN_TEST(f_api_txn_end_full)
{
    static const char create[] = "CREATE (:N)";
    static const char count[] = "MATCH (n:N) RETURN count(n)";
    enum : uint32_t { ROLLBACK, COMMIT, DISCONNECT, ENDS };
    for (uint32_t way = 0; way < ENDS; way++) {
        const bool commit = way == COMMIT;
        bool hit = true;
        for (uint64_t n = 1; hit && !*failed; n++) {
            static cn_error error;
            os_sim_reset(60 + n);
            struct run run = {.query = create, .limit = options.memory_limit};
            CN_CHECK(open_db(0, &run) == CN_OK && call(CONNECT, &run) == CN_OK && call(PREPARE, &run) == CN_OK);
            CN_CHECK(cn_begin(run.conn, 0, nullptr) == CN_OK);
            CN_CHECK(call(EXECUTE, &run) == CN_OK && drain(run.result) == CN_OK &&
                     cn_result_close(run.result) == CN_OK);
            const uint64_t base = sch_test_calls();
            sch_test_fail_nth(base + n);
            if (way == DISCONNECT) CN_CHECK(cn_stmt_close(run.stmt) == CN_OK);
            cn_status status = commit            ? cn_commit(run.conn, nullptr, &error)
                               : way == ROLLBACK ? cn_rollback(run.conn)
                                                 : cn_disconnect(run.conn);
            hit = sch_test_calls() >= base + n;
            sch_test_fail_nth(0);
            if (status != CN_OK) {
                CN_CHECK(commit && status == CN_ERR_BUSY);
                CN_CHECK(strstr(cn_error_message(&error), "still open") != nullptr);
                CN_CHECK(cn_commit(run.conn, nullptr, nullptr) == CN_OK);
            }
            struct cn_memory_stats stats = {.struct_size = sizeof stats};
            os_sim.clock_ns += 5000000;
            CN_CHECK(cn_memory_stats(run.db[0], &stats) == CN_OK && stats.oldest_txn_age_ms == 0);
            if (way == DISCONNECT)
                CN_CHECK(call(CONNECT, &run) == CN_OK);
            else
                CN_CHECK(cn_stmt_close(run.stmt) == CN_OK);
            CN_CHECK(cn_begin(run.conn, 0, nullptr) == CN_OK && cn_rollback(run.conn) == CN_OK);
            run.query = count;
            CN_CHECK(call(PREPARE, &run) == CN_OK && count_rows(&run) == (int64_t)commit);
            run.executed = false;
            close_all(&run, failed);
        }
    }
}
#endif

#ifdef SCH_TEST_FAULTS
enum : uint32_t { LONG_TEXT = 40000 };

/* A builder or template call that finds the scheduler full says so, and what it reported done is what the statement
 * runs. */
CN_TEST(f_api_builder_full)
{
    static char text[LONG_TEXT]; // its end is past the piece kept in memory
    memset(text, ' ', sizeof text);
    memcpy(text, "RETURN 1", 8);
    memcpy(text + sizeof text - 3, "+ 1", 3);
    for (uint32_t template = 0; template < 2; template++) {
        bool hit = true;
        for (uint64_t n = 1; hit && !*failed; n++) {
            static cn_error error;
            os_sim_reset(80 + n);
            struct run run = {.limit = options.memory_limit};
            cn_stmt_builder builder = {0};
            CN_CHECK(open_db(0, &run) == CN_OK && call(CONNECT, &run) == CN_OK);
            const uint64_t base = sch_test_calls();
            sch_test_fail_nth(base + n);
            cn_status status = template ? cn_template_add_begin(run.db[0], "t", 1, CN_LANG_OPENCYPHER, &builder, &error)
                                        : cn_prepare_begin(run.conn, CN_LANG_OPENCYPHER, 0, &builder, &error);
            CN_CHECK((status == CN_OK) == (builder.v != 0));
            if (status == CN_OK)
                status = template ? cn_template_add_append(builder, text, sizeof text, &error)
                                  : cn_prepare_append(builder, text, sizeof text, &error);
            if (status != CN_OK && builder.v != 0) CN_CHECK(cn_stmt_builder_abort(builder) == CN_OK);
            if (status == CN_OK)
                status = template ? cn_template_add_end(builder, &error) : cn_prepare_end(builder, &run.stmt, &error);
            hit = sch_test_calls() >= base + n;
            sch_test_fail_nth(0);
            CN_CHECK(status == CN_OK || (status == cn_error_code(&error) && cn_error_message(&error)[0] != 0));
            if (template)
                CN_CHECK(cn_template_prepare(run.conn, "t", 1, &run.stmt, nullptr) ==
                         (status == CN_OK ? CN_OK : CN_ERR_ARGUMENT));
            if (status == CN_OK) {
                run.prepared = true;
                CN_CHECK(count_rows(&run) == 2);
                run.executed = false;
            }
            close_all(&run, failed);
        }
    }
}
#endif

CN_TEST(f_api_check_after_recovery_crash)
{
    static const char create[] = "CREATE (:N)";
    static const char count[] = "MATCH (n:N) RETURN count(n)";
    const uint32_t classes[] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_RESIZE, OS_SIM_CALL_SYNC};
    for (uint32_t i = 0; i < 3; i++) {
        for (uint64_t nth = 1;; nth++) {
            os_sim_reset(51);
            struct run run = {0};
            CN_CHECK(open_db(0, &run) == CN_OK && call(CONNECT, &run) == CN_OK);
            CN_CHECK(cn_prepare(run.conn, CN_LANG_OPENCYPHER, create, sizeof create - 1, 0, &run.stmt, nullptr) ==
                     CN_OK);
            for (uint32_t row = 0; row < 50; row++) {
                CN_CHECK(call(EXECUTE, &run) == CN_OK && drain(run.result) == CN_OK);
                CN_CHECK(cn_result_close(run.result) == CN_OK);
            }
            CN_CHECK(cn_stmt_close(run.stmt) == CN_OK && cn_disconnect(run.conn) == CN_OK);
            os_sim_crash(OS_SIM_CRASH_LOSE, 0);
            (void)cn_close(run.db[0]);
            uint64_t cut = os_sim_calls(classes[i]) + nth;
            os_sim_crash_at(classes[i], cut, OS_SIM_CRASH_LOSE, 0);
            cn_status status = open_db(0, &run);
            bool crashed = os_sim_calls(classes[i]) >= cut;
            os_sim_fail_clear();
            if (crashed) {
                if (status == CN_OK) (void)cn_close(run.db[0]);
                status = open_db(0, &run);
            }
            CN_CHECK(status == CN_OK && call(CONNECT, &run) == CN_OK);
            CN_CHECK(cn_prepare(run.conn, CN_LANG_OPENCYPHER, count, sizeof count - 1, 0, &run.stmt, nullptr) == CN_OK);
            cn_batch batch;
            cn_value value;
            CN_CHECK(call(EXECUTE, &run) == CN_OK && cn_result_next(run.result, &batch, nullptr) == CN_OK);
            CN_CHECK(cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64 && value.u.i64 == 50);
            CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(run.result) == CN_OK);
            CN_CHECK(cn_stmt_close(run.stmt) == CN_OK);
            CN_CHECK(cn_check(run.conn, CN_CHECK_FULL, &run.result, nullptr) == CN_OK);
            CN_CHECK(cn_result_next(run.result, &batch, nullptr) == CN_EOF && cn_result_close(run.result) == CN_OK);
            CN_CHECK(cn_disconnect(run.conn) == CN_OK && cn_close(run.db[0]) == CN_OK);
            if (!crashed) break;
        }
    }
}

CN_TEST(f_api_spill_sweep)
{
    static const char *const queries[] = {
        "UNWIND range(1, 20000) AS i RETURN i % 8000 AS g, count(*) ORDER BY g LIMIT 1", join};
    static cn_error error;
    cn_db database;
    cn_open_options opts = options;
    opts.memory_limit = 1u << 20;
    os_sim_reset(1);
    CN_CHECK(cn_open("C:\\a.cndb", 9, &opts, &database, &error) == CN_ERR_LIMIT_TOO_SMALL);
    const char *digits = strpbrk(cn_error_message(&error), "0123456789");
    CN_CHECK(digits != nullptr);
    const uint64_t limit = strtoull(digits, nullptr, 10);
    for (uint32_t i = 0; i < 2 && !*failed; i++) {
        uint32_t fired = 0;
        sweep(EXECUTE, queries[i], limit, &fired, failed);
        CN_CHECK(fired > 0);
        if (*failed) return;
        sweep(NEXT, queries[i], limit, &fired, failed);
    }
}
