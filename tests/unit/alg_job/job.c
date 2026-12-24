/* Jobs over the real checkpoint layer: submission, the task, TABLE output, the end state, drop and resume_all. */
#include "alg.h"
#include "ck_test.h"
#include "refused.h"

#include "cn_test.h"

enum : uint32_t { NODES = 6 };

struct job_test {
    struct ck_test *tst;
    struct alg_env env;
    struct txn *txn;
    bool resumable;
    bool different_version;
    bool unknown;     /* the commit is reported to job_after_commit as CN_COMMIT_UNKNOWN */
    bool disk_full;   /* from the commit on, no read-write transaction begins */
    bool tasks_full;  /* job_after_commit runs while the scheduler has no task left */
    const char *algo; /* the algorithm submitted; wcc when null */
    uint64_t job;
    uint64_t nodes[NODES];
    uint64_t found[NODES][2]; /* node, component */
    uint32_t n_found;
    struct alg_job_status status;
    cn_status result;
};

static struct job_test job_fixture;

/* Worker: serves completions while the word holds the armed value. */
static void await(const struct job_test *test, const struct sch_wait_desc *wait)
{
    sch_wait_frame(test->tst->base.sch, wait->word, UINT32_MAX, wait->value);
}

static enum sch_turn_result hold_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    _Atomic uint32_t *released = state;
    *status = CN_OK;
    if (atomic_load(released) != 0) return SCH_DONE;
    sch_wait_arm(wait, released, 0);
    return SCH_WAIT;
}

/* job_after_commit with every task of the scheduler taken. */
static bool after_commit_tasks_full(struct job_test *test, const struct txn *txn, bool committed)
{
    struct sch *sch = test->tst->base.sch;
    struct sch_owner *owner = nullptr;
    struct sch_task *task = nullptr;
    _Atomic uint32_t released = 0;
    if (sch_owner_open(sch, SCH_TICKETS_DEFAULT, nullptr, &owner) != CN_OK) return false;
    cn_status status = CN_OK;
    while (status == CN_OK) status = sch_task_spawn(sch, owner, SCH_CLASS_STATEMENT, hold_turn, &released, &task);
    job_after_commit(&test->env, txn, committed);
    atomic_store(&released, 1);
    sch_wake(sch, &released);
    sch_owner_close(sch, owner);
    return status == CN_ERR_BUSY;
}

/* ck_commit, with api's job_after_commit between the commit and the end of the transaction. */
static cn_status commit(struct job_test *test, struct txn *txn)
{
    struct ck_commit_run run = {.ckp = test->tst->ckp, .txn = txn};
    struct sch_request request = {.turn = commit_turn, .state = &run};
    if (sch_owner_open(test->tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner) != CN_OK)
        return CN_ERR_INTERNAL;
    cn_status status = sch_request_run(test->tst->base.sch, &request, 0, nullptr, nullptr);
    sch_owner_close(test->tst->base.sch, request.owner);
    if (test->disk_full) txn_begin_gate_set(test->env.mgr, TXN_GATE_DELTA, true, CN_ERR_DISK_FULL);
    const bool committed = status == CN_OK && !test->unknown;
    bool filled = true;
    if (test->tasks_full)
        filled = after_commit_tasks_full(test, txn, committed);
    else
        job_after_commit(&test->env, txn, committed);
    if (status == CN_OK)
        txn_end(txn);
    else if (status == CN_COMMIT_UNKNOWN)
        txn_abandon(txn);
    else
        txn_rollback(txn);
    return filled ? status : CN_ERR_INTERNAL;
}

/* Runs body in a statement of a new transaction, then commits it from the host thread (or rolls it back when read is
 * set). */
static cn_status statement(struct job_test *test, void (*body)(void *, uint32_t, int *), bool read)
{
    CN_TRY(txn_begin(ckpt_txn_mgr(test->tst->ckp), read ? TXN_READ_ONLY : 0, nullptr, 0, &test->txn));
    test->result = CN_ERR_INTERNAL;
    if (!buf_test_run(&test->tst->base, 1, body, test)) test->result = CN_ERR_INTERNAL;
    if (read || test->result != CN_OK) {
        if (!read) job_after_commit(&test->env, test->txn, false);
        txn_rollback(test->txn);
        return test->result;
    }
    return commit(test, test->txn);
}

static struct run_ctx ctx_open(struct job_test *test, mem_account *account, struct base_error *error)
{
    struct ck_test *tst = test->tst;
    if (mem_account_open(tst->base.runtime, 2, 4, account) != CN_OK) *account = 0;
    return (struct run_ctx){
        .runtime = tst->base.runtime, .account = *account, .temp = tst->temp, .pool = tst->base.pool, .error = error};
}

/* Nodes 0, 1 and 2 form a chain, 3 and 4 a pair, and 5 is alone, all in graph 1. */
static void graph_body(void *arg, uint32_t, int *)
{
    struct job_test *test = arg;
    struct base_error error = {0};
    mem_account account = 0;
    const struct run_ctx ctx = ctx_open(test, &account, &error);
    uint32_t stmt = 0;
    cn_status status = txn_stmt_begin(test->txn, true, &stmt);
    if (status == CN_OK) status = store_stmt_open(test->txn, &ctx);
    struct sch_wait_desc wait = {0};
    for (uint32_t i = 0; i < NODES && status == CN_OK; i++) {
        struct store_wstate wst = {0};
        status = store_node_create(test->txn, &wst, &wait, 1, 0, &test->nodes[i]);
    }
    static const uint32_t ends[3][2] = {{0, 1}, {2, 1}, {4, 3}};
    for (uint32_t i = 0; i < 3 && status == CN_OK; i++) {
        struct store_wstate wst = {0};
        uint64_t rel = 0;
        status = store_rel_create(test->txn, &wst, &wait, 1, test->nodes[ends[i][0]], 9, test->nodes[ends[i][1]], &rel);
    }
    test->result = txn_stmt_end(test->txn, status);
    mem_account_close(test->tst->base.runtime, account);
}

static void submit_body(void *arg, uint32_t, int *)
{
    struct job_test *test = arg;
    struct base_error error = {0};
    mem_account account = 0;
    struct run_ctx ctx = ctx_open(test, &account, &error);
    uint32_t stmt = 0;
    cn_status status = txn_stmt_begin(test->txn, true, &stmt);
    if (status == CN_OK) status = store_stmt_open(test->txn, &ctx);
    struct alg_args args = {.labels = {.tag = FMT_TAG_NULL},
                            .types = {.tag = FMT_TAG_NULL},
                            .sources = {.tag = FMT_TAG_NULL},
                            .options = {.tag = FMT_TAG_NULL},
                            .graph = 1,
                            .dir = ALG_DIR_BOTH};
    const struct alg_job_opts opts = {.mode = ALG_MODE_TABLE, .resumable = test->resumable};
    struct store_wstate wst = {0};
    struct sch_wait_desc wait = {0};
    test->job = 0;
    const char *algo = test->algo != nullptr ? test->algo : "wcc";
    struct alg_desc desc = *alg_find((cn_slice){(const uint8_t *)algo, strlen(algo)});
    if (test->different_version) desc.version++;
    struct val_builder types = {0};
    if (status == CN_OK) status = val_builder_init(&types, &ctx, FMT_TAG_LIST);
    for (uint32_t i = 0; status == CN_OK && i < 1024; i++) {
        const uint8_t id[9] = {FMT_TAG_INTEGER, 9};
        status = val_builder_append(&types, (cn_slice){id, sizeof id});
    }
    if (status == CN_OK) status = val_builder_finish(&types, &args.types);
    val_builder_close(&types);
    while (status == CN_OK || status == CN_WAIT) {
        status = job_submit(test->txn, &ctx, &test->env, &desc, &args, &opts, &wst, &wait, &test->job);
        if (status != CN_WAIT) break;
        await(test, &wait);
    }
    if (args.types.tag == FMT_TAG_LOB_REF) lob_drop_temp(&ctx, (const lob_loc *)(const void *)args.types.u.raw);
    test->result = txn_stmt_end(test->txn, status);
    mem_account_close(test->tst->base.runtime, account);
}

static void status_body(void *arg, uint32_t, int *)
{
    struct job_test *test = arg;
    struct base_error error = {0};
    mem_account account = 0;
    struct run_ctx ctx = ctx_open(test, &account, &error);
    test->result = job_status(test->txn, &ctx, &test->env, test->job, &test->status);
    mem_account_close(test->tst->base.runtime, account);
}

/* The job's KS_JOBOUT rows, each of which is a list of a node and its component. */
static void output_body(void *arg, uint32_t, int *)
{
    struct job_test *test = arg;
    struct base_error error = {0};
    mem_account account = 0;
    struct run_ctx ctx = ctx_open(test, &account, &error);
    uint8_t low[10], high[10];
    for (uint32_t i = 0; i < 8; i++) {
        low[2 + i] = (uint8_t)(test->job >> (56 - 8 * i));
        high[2 + i] = (uint8_t)((test->job + 1) >> (56 - 8 * i));
    }
    low[0] = high[0] = (uint8_t)(FMT_KS_JOBOUT >> 8);
    low[1] = high[1] = (uint8_t)FMT_KS_JOBOUT;
    static struct store_iter iter;
    test->n_found = 0;
    cn_status status = store_iter_open(&iter, test->txn, &ctx, FMT_KS_JOBOUT, 0, 0, (cn_slice){low, 10},
                                       (cn_slice){high, 10}, nullptr);
    while (status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&iter, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) {
            base_cursor cur = {rows->row[i].value.ptr, rows->row[i].value.ptr + rows->row[i].value.len};
            val_ref list, node, component;
            uint64_t count = 0, bytes = 0;
            if (!val_decode(&cur, &list) || list.tag != FMT_TAG_LIST || test->n_found == NODES) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            base_cursor items = {list.u.s.ptr, list.u.s.ptr + list.u.s.len};
            if (!base_rd_leb128(&items, &count) || !base_rd_leb128(&items, &bytes) || count != 2 ||
                !val_decode(&items, &node) || !val_decode(&items, &component) || node.tag != FMT_TAG_NODE) {
                status = CN_ERR_CORRUPT_PAGE;
                break;
            }
            memcpy(&test->found[test->n_found][0], node.u.raw + 8, 8);
            test->found[test->n_found++][1] = (uint64_t)component.u.i;
        }
    }
    store_iter_close(&iter);
    test->result = status == CN_EOF ? CN_OK : status;
    mem_account_close(test->tst->base.runtime, account);
}

/* Host: 1 ms of simulated time for the workers to run. SwitchToThread is not a switch point of os_sim. */
static void park_1ms(void)
{
    _Atomic uint32_t never = 0;
    os_park(&never, 0, 1);
}

/* The job's status once its task has left the running states. */
static bool wait_end(struct job_test *test)
{
    for (uint32_t tries = 0; tries < 100000; tries++) {
        if (statement(test, status_body, true) != CN_OK) return false;
        if (test->status.state != ALG_JOB_RUNNING && test->status.state != ALG_JOB_WAIT_ACK) return true;
        park_1ms();
    }
    return false;
}

static void resume_saved(void *arg, uint32_t, int *)
{
    struct job_test *test = arg;
    struct base_error error = {0};
    mem_account account = 0;
    struct run_ctx ctx = ctx_open(test, &account, &error);
    test->result = job_resume(test->txn, &ctx, &test->env, test->job, false);
    mem_account_close(test->tst->base.runtime, account);
}

/* Worker: the open's job_resume_all. */
static void resume_body(void *arg, uint32_t, int *)
{
    struct job_test *test = arg;
    test->result = job_resume_all(&test->env);
}

/* A commit that adds a pin and no KS_JOB row. */
static void orphan_body(void *arg, uint32_t worker, int *failed)
{
    struct job_test *test = arg;
    graph_body(arg, worker, failed);
    test->job = 4000;
    if (test->result == CN_OK) test->result = ckpt_pin_add(test->tst->ckp, test->job, test->txn);
}

static bool pinned(const struct job_test *test)
{
    uint64_t csn = 0;
    return ckpt_pin_view(test->tst->ckp, test->job, &csn) != nullptr;
}

/* The job table on the database just opened. */
static cn_status jobs_open(struct job_test *test)
{
    struct ck_test *tst = test->tst;
    test->env = (struct alg_env){.mgr = ckpt_txn_mgr(tst->ckp),
                                 .ckpt = tst->ckp,
                                 .sch = tst->base.sch,
                                 .runtime = tst->base.runtime,
                                 .temp = tst->temp,
                                 .pool = tst->base.pool};
    return job_table_open(&test->env);
}

static cn_status drop(struct job_test *test)
{
    struct sch_wait_desc wait = {0};
    for (;;) {
        cn_status status = job_drop(&test->env, test->job, &wait);
        if (status == CN_WAIT)
            while (atomic_load_explicit(wait.word, memory_order_acquire) == wait.value)
                os_park(wait.word, wait.value, 100);
        else if (status != CN_ERR_NO_FRAME)
            return status;
    }
}

CN_TEST(u_job_table_run)
{
    struct job_test *test = &job_fixture;
    struct ck_test *tst = &ck_test;
    test->tst = tst;
    CN_CHECK(ck_start_n(tst, 91, "C:\\job.db", 2) && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(jobs_open(test) == CN_OK);
    CN_CHECK(statement(test, graph_body, false) == CN_OK);

    // A resumable TABLE job: its rows, DONE, and its pin gone with the commit that ended it.
    test->resumable = true;
    CN_CHECK(statement(test, submit_body, false) == CN_OK && test->job != 0);
    uint64_t csn = 0;
    CN_CHECK(ckpt_pin_view(tst->ckp, test->job, &csn) != nullptr);
    CN_CHECK(wait_end(test) && test->status.state == ALG_JOB_DONE && test->status.rows_lo == NODES);
    CN_CHECK(ckpt_pin_view(tst->ckp, test->job, &csn) == nullptr);
    CN_CHECK(statement(test, output_body, true) == CN_OK && test->n_found == NODES);
    static const uint32_t root[NODES] = {0, 0, 0, 3, 3, 5};
    for (uint32_t i = 0; i < NODES; i++)
        CN_CHECK(test->found[i][0] == test->nodes[i] && test->found[i][1] == test->nodes[root[i]]);
    // Drop deletes row and output.
    CN_CHECK(drop(test) == CN_OK);
    CN_CHECK(statement(test, status_body, true) == CN_ERR_NOT_FOUND);
    CN_CHECK(statement(test, output_body, true) == CN_OK && test->n_found == 0);

    // A saved job from another version of the algorithm cannot resume its state.
    test->different_version = true;
    test->unknown = true;
    CN_CHECK(statement(test, submit_body, false) == CN_OK);
    test->different_version = false;
    test->unknown = false;
    CN_CHECK(statement(test, resume_saved, true) == CN_ERR_JOB_VERSION);
    CN_CHECK(drop(test) == CN_OK);

    // A job that is not resumable, and was committed under an unknown outcome and so never started, is marked failed by
    // job_resume_all at the next open and loses its pin.
    test->resumable = false;
    test->unknown = true;
    CN_CHECK(statement(test, submit_body, false) == CN_OK);
    test->unknown = false;
    CN_CHECK(buf_test_run(&tst->base, 1, resume_body, test) && test->result == CN_OK);
    CN_CHECK(wait_end(test) && test->status.state == ALG_JOB_FAILED);
    CN_CHECK(ckpt_pin_view(tst->ckp, test->job, &csn) == nullptr);
    CN_CHECK(drop(test) == CN_OK);

    // A run that refuses its arguments before its first checkpoint (sssp without a source) ends its job FAILED.
    test->algo = "sssp";
    CN_CHECK(statement(test, submit_body, false) == CN_OK);
    CN_CHECK(wait_end(test) && test->status.state == ALG_JOB_FAILED);
    CN_CHECK(ckpt_pin_view(tst->ckp, test->job, &csn) == nullptr);
    CN_CHECK(drop(test) == CN_OK);
    test->algo = nullptr;

    job_table_close(&test->env);
    ck_stop(tst);
}

/* A job with one of its calls refused, each in turn: it goes on from its last checkpoint and ends DONE, its rows and
 * their number those of an undisturbed one. */
CN_TEST(u_job_refused)
{
    struct job_test *test = &job_fixture;
    struct ck_test *tst = &ck_test;
    *test = (struct job_test){.tst = tst, .resumable = true};
    CN_CHECK(ck_start_n(tst, 95, "C:\\refused.db", 2) && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(jobs_open(test) == CN_OK);
    CN_CHECK(statement(test, graph_body, false) == CN_OK);
    static const uint32_t root[NODES] = {0, 0, 0, 3, 3, 5};
    uint32_t at = 0;
    do {
        refusal = (struct refusal){.at = at};
        bool same = statement(test, submit_body, false) == CN_OK && wait_end(test) &&
                    test->status.state == ALG_JOB_DONE && test->status.rows_lo == NODES && !pinned(test);
        same = same && statement(test, output_body, true) == CN_OK && test->n_found == NODES;
        for (uint32_t i = 0; same && i < NODES; i++)
            same = test->found[i][0] == test->nodes[i] && test->found[i][1] == test->nodes[root[i]];
        if (!same) printf("  call %u refused: state %u, %u rows\n", at, test->status.state, test->n_found);
        CN_CHECK(same && drop(test) == CN_OK);
        at++;
    } while (refusal.calls >= at && *failed == 0);
    CN_CHECK(at > 10);
    refusal = (struct refusal){0};

    job_table_close(&test->env);
    ck_stop(tst);
}

CN_TEST(u_job_end_recorded)
{
    struct job_test *test = &job_fixture;
    struct ck_test *tst = &ck_test;
    *test = (struct job_test){.tst = tst, .resumable = true};
    CN_CHECK(ck_start_n(tst, 93, "C:\\end.db", 2) && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(jobs_open(test) == CN_OK);
    CN_CHECK(statement(test, graph_body, false) == CN_OK);

    // No transaction of the job can begin, not even the one that records why it stopped: it is tried again.
    test->disk_full = true;
    CN_CHECK(statement(test, submit_body, false) == CN_OK);
    for (uint32_t i = 0; i < 300; i++) park_1ms();
    CN_CHECK(statement(test, status_body, true) == CN_OK && test->status.state == ALG_JOB_RUNNING && pinned(test));
    test->disk_full = false;
    txn_begin_gate_set(test->env.mgr, TXN_GATE_DELTA, false, CN_OK);
    CN_CHECK(wait_end(test) && test->status.state == ALG_JOB_PAUSED_DISK_FULL && pinned(test));
    // A resume while the task that paused still ends does nothing, so it is asked again.
    for (uint32_t tries = 0; tries < 100000 && test->status.state != ALG_JOB_DONE; tries++) {
        (void)statement(test, resume_saved, true);
        CN_CHECK(statement(test, status_body, true) == CN_OK && test->status.state != ALG_JOB_FAILED);
        park_1ms();
    }
    CN_CHECK(test->status.state == ALG_JOB_DONE && test->status.rows_lo == NODES && !pinned(test));

    // A committed submission starts its job even when the scheduler has no task left.
    test->tasks_full = true;
    CN_CHECK(statement(test, submit_body, false) == CN_OK);
    test->tasks_full = false;
    CN_CHECK(wait_end(test) && test->status.state == ALG_JOB_DONE && !pinned(test));

    // The next open drops a pin that no job row names.
    CN_CHECK(statement(test, orphan_body, false) == CN_OK && pinned(test));
    job_table_close(&test->env);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && jobs_open(test) == CN_OK && pinned(test));
    CN_CHECK(buf_test_run(&tst->base, 1, resume_body, test) && test->result == CN_OK);
    for (uint32_t tries = 0; tries < 100000 && pinned(test); tries++) park_1ms();
    CN_CHECK(!pinned(test));

    job_table_close(&test->env);
    ck_stop(tst);
}

/* The algo.* job procedures, called as ProcedureCall calls them: again on CN_WAIT and CN_PENDING. */
struct proc_sink {
    struct exec_proc_sink base;
    val_ref row[10];
    uint32_t n_rows;
    uint32_t n_calls;
    char text[24];    /* the first column when a string */
    uint8_t list[40]; /* the last list column, copied: the procedure's buffer goes with its call */
};

static bool proc_refuse;                    /* every other row is refused once, as a full batch does */
static uint64_t proc_output_rows[NODES][4]; /* algo.output's: major, minor, node, component */

/* A row of algo.output from a job with a node and an integer column. */
static bool proc_output_take(const val_ref *values, uint32_t at)
{
    base_cursor items = {values[2].u.s.ptr, values[2].u.s.ptr + values[2].u.s.len};
    val_ref node, component;
    uint64_t count = 0, bytes = 0;
    if (at >= NODES || !base_rd_leb128(&items, &count) || !base_rd_leb128(&items, &bytes) || count != 2 ||
        !val_decode(&items, &node) || !val_decode(&items, &component) || node.tag != FMT_TAG_NODE)
        return false;
    uint64_t *out = proc_output_rows[at];
    out[0] = (uint64_t)values[0].u.i;
    out[1] = (uint64_t)values[1].u.i;
    memcpy(&out[2], node.u.raw + 8, 8);
    out[3] = (uint64_t)component.u.i;
    return true;
}

static cn_status proc_row(struct exec_proc_sink *sink, const val_ref *values, uint32_t n)
{
    struct proc_sink *self = (struct proc_sink *)(void *)sink;
    if (proc_refuse && self->n_calls++ % 2 == 0) return CN_PENDING;
    if (n == 3 && values[2].tag == FMT_TAG_LIST && !proc_output_take(values, self->n_rows)) return CN_ERR_INTERNAL;
    for (uint32_t i = 0; i < n && i < 10; i++) {
        self->row[i] = values[i];
        if (values[i].tag != FMT_TAG_LIST || values[i].u.s.len > sizeof self->list) continue;
        memcpy(self->list, values[i].u.s.ptr, values[i].u.s.len);
        self->row[i].u.s.ptr = self->list;
    }
    if (n > 0 && values[0].tag == FMT_TAG_STRING && values[0].u.s.len < sizeof self->text) {
        memcpy(self->text, values[0].u.s.ptr, values[0].u.s.len);
        self->text[values[0].u.s.len] = 0;
    }
    self->n_rows++;
    return CN_OK;
}

struct proc_case {
    const char *name;
    val_ref args[3];
    uint32_t n;
    bool autocommit, write;
};

static struct proc_case proc_now;
static struct proc_sink proc_out;
static const struct exec_funcs *proc_funcs;

/* One ProcedureCall: the statement opens in the first turn and the procedure runs once per turn. Its CN_WAIT parks the
 * task and its CN_PENDING asks for another turn. */
struct proc_run {
    struct job_test *test;
    struct base_error error;
    mem_account account;
    const struct func_entry *entry;
    struct exec_ctx ctx;
    bool opened;
    cn_status status;
    uint8_t state[EXEC_PROC_STATE_BYTES];
};

static struct proc_run proc_task;

static enum sch_turn_result proc_turn(void *arg, struct sch_wait_desc *wait, cn_status *result)
{
    struct proc_run *run = arg;
    struct job_test *test = run->test;
    cn_status status = CN_OK;
    if (!run->opened) {
        run->opened = true;
        struct run_ctx ctx = ctx_open(test, &run->account, &run->error);
        uint32_t stmt = 0;
        status = txn_stmt_begin(test->txn, proc_now.write, &stmt);
        if (status == CN_OK && proc_now.write) status = store_stmt_open(test->txn, &ctx);
        const cn_slice name = {(const uint8_t *)proc_now.name, strlen(proc_now.name)};
        if (status == CN_OK) status = exec_func_find(proc_funcs, 1, name, proc_now.n, &run->entry);
        run->ctx = (struct exec_ctx){.run = ctx,
                                     .sch = test->tst->base.sch,
                                     .txn = test->txn,
                                     .funcs = proc_funcs,
                                     .host = &test->env,
                                     .autocommit = proc_now.autocommit};
        proc_out = (struct proc_sink){.base = {.row = proc_row, .state = run->state, .graph = 1}};
    }
    if (status == CN_OK) {
        run->ctx.wait = wait;
        exec_proc_fn *call = (exec_proc_fn *)(uintptr_t)run->entry->impl;
        status = call(&run->ctx, proc_now.args, proc_now.n, &proc_out.base);
        if (status == CN_WAIT) return SCH_WAIT;
        if (status == CN_PENDING) return SCH_AGAIN;
    }
    run->status = txn_stmt_end(test->txn, status);
    mem_account_close(test->tst->base.runtime, run->account);
    *result = CN_OK;
    return SCH_DONE;
}

/* Host: the call as an autocommit statement or, without autocommit, as a statement of an explicit transaction. */
static cn_status proc_statement(struct job_test *test, bool write)
{
    CN_TRY(txn_begin(ckpt_txn_mgr(test->tst->ckp), write ? 0 : TXN_READ_ONLY, nullptr, 0, &test->txn));
    memset(&proc_task, 0, sizeof proc_task);
    proc_task.test = test;
    proc_task.status = CN_ERR_INTERNAL;
    struct sch_request request = {.turn = proc_turn, .state = &proc_task};
    cn_status status = sch_owner_open(test->tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &request.owner);
    if (status == CN_OK) {
        status = sch_request_run(test->tst->base.sch, &request, 0, nullptr, nullptr);
        sch_owner_close(test->tst->base.sch, request.owner);
    }
    if (status == CN_OK) status = proc_task.status;
    if (!write || status != CN_OK) {
        if (write) job_after_commit(&test->env, test->txn, false);
        txn_rollback(test->txn);
        return status;
    }
    return commit(test, test->txn);
}

static cn_status proc_call(struct job_test *test, const char *name, uint32_t n, const val_ref *args, bool write)
{
    proc_now = (struct proc_case){.name = name, .n = n, .autocommit = true, .write = write};
    for (uint32_t i = 0; i < n; i++) proc_now.args[i] = args[i];
    return proc_statement(test, write);
}

struct list_buf {
    struct val_sink base;
    uint8_t bytes[32];
    uint32_t len;
};

static cn_status list_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct list_buf *buf = (struct list_buf *)(void *)sink;
    if (n > sizeof buf->bytes - buf->len) return CN_ERR_INTERNAL;
    memcpy(buf->bytes + buf->len, bytes, n);
    buf->len += n;
    return CN_OK;
}

CN_TEST(u_job_procedures)
{
    struct job_test *test = &job_fixture;
    struct ck_test *tst = &ck_test;
    test->tst = tst;
    CN_CHECK(ck_start_n(tst, 92, "C:\\proc.db", 2) && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    mem_account funcs_account = 0;
    struct exec_funcs *funcs = nullptr;
    CN_CHECK(mem_account_open(tst->base.runtime, 1, 1, &funcs_account) == CN_OK);
    CN_CHECK(exec_funcs_open(&funcs, tst->base.runtime, funcs_account) == CN_OK && alg_register(funcs) == CN_OK);
    proc_funcs = funcs;
    CN_CHECK(jobs_open(test) == CN_OK);
    CN_CHECK(statement(test, graph_body, false) == CN_OK);

    const val_ref wcc = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"wcc", 3}};
    const val_ref nope = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"nope", 4}};
    // Submission refuses explicit transaction and unknown algorithm.
    proc_now = (struct proc_case){.name = "algo.submit", .n = 1, .args = {wcc}, .write = true};
    CN_CHECK(proc_statement(test, true) == CN_ERR_SEMANTIC);
    CN_CHECK(proc_call(test, "algo.submit", 1, &nope, true) == CN_ERR_ARGUMENT);
    CN_CHECK(proc_call(test, "algo.estimate", 1, &wcc, false) == CN_OK && proc_out.n_rows == 1 &&
             (proc_out.row[0].tag == FMT_TAG_TRUE || proc_out.row[0].tag == FMT_TAG_FALSE) &&
             proc_out.row[1].tag == FMT_TAG_INTEGER);

    // The commit of a submission starts the job. status reads the job as of its last checkpoint.
    CN_CHECK(proc_call(test, "algo.submit", 1, &wcc, true) == CN_OK && proc_out.n_rows == 1);
    const val_ref job = proc_out.row[0];
    CN_CHECK(job.tag == FMT_TAG_INTEGER && job.u.i > 0);
    for (uint32_t tries = 0; tries < 100000; tries++) {
        CN_CHECK(proc_call(test, "algo.status", 1, &job, false) == CN_OK && proc_out.n_rows == 1);
        if (strcmp(proc_out.text, "RUNNING") != 0) break;
        park_1ms();
    }
    CN_CHECK(strcmp(proc_out.text, "DONE") == 0 && proc_out.row[3].tag == FMT_TAG_INTEGER &&
             proc_out.row[3].u.i == NODES);

    // The output comes in order of position, each row once although the caller refuses each at first.
    proc_refuse = true;
    CN_CHECK(proc_call(test, "algo.output", 1, &job, false) == CN_OK && proc_out.n_rows == NODES);
    proc_refuse = false;
    static const uint32_t root[NODES] = {0, 0, 0, 3, 3, 5};
    for (uint32_t i = 0; i < NODES; i++) {
        const uint64_t *row = proc_output_rows[i];
        CN_CHECK(row[0] == 0 && row[1] == i && row[2] == test->nodes[i] && row[3] == test->nodes[root[i]]);
    }

    // An ack commits its position, which status returns.
    struct list_buf body = {{list_write}, {0}, 0};
    const val_ref major = {.tag = FMT_TAG_INTEGER, .u.i = 4}, minor = {.tag = FMT_TAG_INTEGER, .u.i = -1};
    CN_CHECK(val_encode(&major, &body.base) == CN_OK && val_encode(&minor, &body.base) == CN_OK);
    uint8_t list_bytes[40] = {2, (uint8_t)body.len};
    memcpy(list_bytes + 2, body.bytes, body.len);
    const val_ref ack[2] = {job, {.tag = FMT_TAG_LIST, .u.s = {list_bytes, 2 + body.len}}};
    CN_CHECK(proc_call(test, "algo.ack", 2, ack, true) == CN_OK);
    CN_CHECK(proc_call(test, "algo.status", 1, &job, false) == CN_OK && proc_out.row[9].tag == FMT_TAG_LIST &&
             proc_out.row[9].u.s.len == 2 + body.len && memcmp(proc_out.row[9].u.s.ptr, list_bytes, 2 + body.len) == 0);

    // A job that ended does not resume. cancel is a no-op on it, and drop removes it.
    CN_CHECK(proc_call(test, "algo.resume", 1, &job, true) == CN_ERR_ARGUMENT);
    CN_CHECK(proc_call(test, "algo.cancel", 1, &job, true) == CN_OK);
    CN_CHECK(proc_call(test, "algo.drop", 1, &job, true) == CN_OK);
    CN_CHECK(proc_call(test, "algo.status", 1, &job, false) == CN_ERR_ARGUMENT);
    CN_CHECK(proc_call(test, "algo.output", 1, &job, false) == CN_ERR_ARGUMENT);

    job_table_close(&test->env);
    exec_funcs_close(funcs);
    mem_account_close(tst->base.runtime, funcs_account);
    ck_stop(tst);
}
