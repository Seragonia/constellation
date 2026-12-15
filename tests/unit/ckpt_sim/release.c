/* The release pass of the maintenance task between drains, on os_sim: freed pages come back once both root slots are
 * past their free, new writes take them, and a crash at any write recovers every committed row. */
#include "ck_test.h"

enum : uint64_t { RL_A = 120, RL_B = 120, RL_C = 120, RL_IDS = RL_A + RL_B + RL_C, RL_NODE = 5 };
enum : uint32_t { RL_VAL = 400 };
enum : uint8_t { RL_MARK = 0xEE };

static struct store_maint rl_maint;
static struct ckpt_release rl_pass;
static uint8_t rl_bytes[RL_VAL];
static uint64_t rl_marked;
static cn_status rl_mark_status;

struct rl_job {
    struct ck_test *tst;
    struct txn *txn;
    uint64_t first;
    uint64_t n;
    cn_status status;
};

static val_ref rl_value(uint64_t id)
{
    memset(rl_bytes, 'a' + (int)(id % 26), RL_VAL);
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {rl_bytes, RL_VAL}};
}

static struct store_key rl_key(uint64_t id)
{
    struct store_key key;
    store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){1, RL_NODE, id}, 3);
    return key;
}

/* A background task's grant, as the engine admits one. */
static cn_status rl_ctx(struct ck_test *tst, struct run_ctx *ctx, struct base_error *error)
{
    mem_account account = 0;
    CN_TRY(mem_account_open(tst->base.runtime, MEM_BACKGROUND_MIN_SLABS, 16, &account));
    *ctx = (struct run_ctx){
        .runtime = tst->base.runtime, .account = account, .temp = tst->temp, .pool = tst->base.pool, .error = error};
    return CN_OK;
}

/* Worker: one statement that puts properties first.. of node RL_NODE. */
static void put_rows_body(void *arg, uint32_t, int *)
{
    struct rl_job *job = arg;
    struct base_error error = {0};
    struct run_ctx ctx;
    uint32_t stmt = 0;
    job->status = rl_ctx(job->tst, &ctx, &error);
    if (job->status != CN_OK) return;
    job->status = txn_stmt_begin(job->txn, true, &stmt);
    if (job->status == CN_OK) job->status = store_stmt_open(job->txn, &ctx);
    for (uint64_t id = job->first; id < job->first + job->n && job->status == CN_OK; id++) {
        const struct store_key key = rl_key(id);
        const val_ref value = rl_value(id);
        struct store_wstate wst = {0};
        struct sch_wait_desc wait = {0};
        job->status = store_put(job->txn, &wst, &wait, store_key_slice(&key), &value);
    }
    job->status = txn_stmt_end(job->txn, job->status);
    mem_account_close(job->tst->base.runtime, ctx.account);
}

/* Host thread: properties first.. in one transaction, and its commit's status. */
cn_status rl_put(struct ck_test *tst, uint64_t first, uint64_t n, struct txn **out)
{
    struct rl_job job = {.tst = tst, .first = first, .n = n};
    CN_TRY(txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &job.txn));
    if (!buf_test_run(&tst->base, 1, put_rows_body, &job) || job.status != CN_OK) {
        txn_rollback(job.txn);
        return job.status != CN_OK ? job.status : CN_ERR_INTERNAL;
    }
    *out = job.txn;
    return CN_OK;
}

cn_status rl_load(struct ck_test *tst, uint64_t first, uint64_t n)
{
    struct txn *txn = nullptr;
    CN_TRY(rl_put(tst, first, n, &txn));
    return ck_commit(tst, txn, nullptr);
}

/* Worker: drain steps until a pass folds nothing, or with first 1 release steps until the pass ends. */
static void steps_body(void *arg, uint32_t, int *)
{
    struct rl_job *job = arg;
    struct ckpt *ckp = job->tst->ckp;
    struct base_error error = {0};
    struct run_ctx ctx;
    struct sch_wait_desc wait = {0};
    job->status = rl_ctx(job->tst, &ctx, &error);
    if (job->status != CN_OK) return;
    memset(&rl_maint, 0, sizeof rl_maint);
    memset(&rl_pass, 0, sizeof rl_pass);
    cn_status status = CN_OK;
    while (status == CN_OK)
        status = job->first == 1 ? ckpt_release_step(ckp, &ctx, &rl_pass, &wait)
                                 : store_drain_step(ckpt_store(ckp), &ctx, &rl_maint, &wait);
    store_maint_drop(&rl_maint);
    // One worker and no other task: nothing can hold a step back.
    job->status = status == CN_EOF ? CN_OK : status == CN_WAIT ? CN_ERR_INTERNAL : status;
    mem_account_close(job->tst->base.runtime, ctx.account);
}

static cn_status rl_steps(struct ck_test *tst, bool release)
{
    struct rl_job job = {.tst = tst, .first = release ? 1 : 0};
    if (!buf_test_run(&tst->base, 1, steps_body, &job)) return CN_ERR_INTERNAL;
    return job.status;
}

/* Rows A loaded, drained and checkpointed: the drain's frees are below the durable epoch. */
static bool rl_setup(struct ck_test *tst, uint64_t seed)
{
    bool verified = false;
    // The file's name survives a crash, as the engine's open makes it.
    return ck_start(tst, seed, "C:\\ck.db") && ck_create(tst) &&
           os_file_create_durable(tst->file, tst->path, &verified) == CN_OK && ck_recover(tst, 0) == CN_OK &&
           rl_load(tst, 0, RL_A) == CN_OK && rl_steps(tst, false) == CN_OK &&
           ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK;
}

/* Worker: every page the space map holds free inside the file is allocated and overwritten on disk, so a tree that
 * still reached one would read garbage. Ends at the first failure: CN_ERR_DISK_FULL once none is left. */
static void mark_body(void *arg, uint32_t, int *failed)
{
    struct ck_test *tst = arg;
    struct ckpt *ckp = tst->ckp;
    static struct sm_edit edit;
    uint8_t *page = tst->base.scratch;
    memset(page, RL_MARK, FMT_PAGE_SIZE);
    cn_status status = CN_OK;
    while (status == CN_OK) {
        memset(&edit, 0, sizeof edit);
        struct sch_wait_desc wait = {0};
        CN_CHECK(sch_edit_begin(ckp->deps.sch, &ckp->gate, &wait) == CN_OK);
        // No growth: only pages already in the file are taken. Writes into holes of the file still take space.
        os_sim_disk_limit(1);
        status = sm_reserve_pages(ckp->sm, &edit, 1 + 4 * bt_op_pages(&ckp->meta.tree, ckp->sm), SM_RELEASE);
        os_sim_disk_limit(UINT64_MAX);
        uint64_t got = status == CN_OK ? sm_alloc(ckp->sm, &edit, 0) : 0;
        if (status == CN_OK) status = bt_meta_flush_frees(&ckp->meta, ckp->sm, &edit);
        sm_unreserve_pages(ckp->sm, &edit);
        sch_edit_end(ckp->deps.sch, &ckp->gate);
        if (status == CN_OK) status = buf_test_io(&tst->base, tst->file, OS_IO_WRITE, got, page);
        rl_marked += status == CN_OK;
    }
    rl_mark_status = status;
}

/* The commits of rows B and C, CN_ERR_CANCELLED for one never tried. overwrite: every free page is overwritten right
 * after each release, and no checkpoint follows rows C. */
struct rl_run {
    cn_status b;
    cn_status c;
    bool overwrite;
};

static bool rl_overwrite(struct ck_test *tst, const struct rl_run *run)
{
    return !run->overwrite || (buf_test_run(&tst->base, 1, mark_body, tst) && rl_mark_status == CN_ERR_DISK_FULL);
}

/* Release, rows B, drain, release (B's frees are past the durable epoch and stay), rows C, checkpoint; stops at the
 * first failure, as a crash leaves every later call failing. */
static void rl_scenario(struct ck_test *tst, struct rl_run *run)
{
    run->b = run->c = CN_ERR_CANCELLED;
    if (rl_steps(tst, true) != CN_OK || !rl_overwrite(tst, run)) return;
    run->b = rl_load(tst, RL_A, RL_B);
    if (run->b != CN_OK || rl_steps(tst, false) != CN_OK || rl_steps(tst, true) != CN_OK || !rl_overwrite(tst, run))
        return;
    run->c = rl_load(tst, RL_A + RL_B, RL_C);
    if (run->c == CN_OK && !run->overwrite) (void)ck_checkpoint(tst, CKPT_REASON_LOG);
}

struct rl_check {
    struct ck_test *tst;
    bool present[RL_IDS];
    cn_status status;
};

/* Worker: which properties the merged stream holds, each with its own value. */
static void check_body(void *arg, uint32_t, int *failed)
{
    struct rl_check *check = arg;
    struct ck_test *tst = check->tst;
    static struct store_iter iter;
    struct base_error error = {0};
    struct run_ctx ctx;
    struct txn *txn = nullptr;
    uint32_t stmt = 0;
    memset(check->present, 0, sizeof check->present);
    CN_CHECK(rl_ctx(tst, &ctx, &error) == CN_OK);
    CN_CHECK(txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &txn) == CN_OK);
    check->status = txn_stmt_begin(txn, true, &stmt);
    if (check->status == CN_OK) check->status = store_stmt_open(txn, &ctx);
    const struct store_key low = rl_key(0);
    const uint8_t none = 0;
    if (check->status == CN_OK)
        check->status =
            store_iter_open(&iter, txn, &ctx, FMT_KS_NPROP, 1, 0, store_key_slice(&low), (cn_slice){&none, 0}, nullptr);
    uint64_t id = 0;
    while (check->status == CN_OK) {
        const struct store_rows *rows = nullptr;
        check->status = store_iter_next_rows(&iter, &rows);
        for (uint32_t i = 0; check->status == CN_OK && i < rows->n; i++) {
            struct store_key want = rl_key(id);
            while (id < RL_IDS && store_key_cmp(rows->row[i].key, store_key_slice(&want)) > 0) want = rl_key(++id);
            CN_CHECK(id < RL_IDS && store_key_cmp(rows->row[i].key, store_key_slice(&want)) == 0);
            val_ref got;
            const val_ref value = rl_value(id);
            base_cursor cur = {rows->row[i].value.ptr, rows->row[i].value.ptr + rows->row[i].value.len};
            CN_CHECK(!rows->row[i].value_is_lob && val_decode(&cur, &got) && got.tag == FMT_TAG_STRING &&
                     got.u.s.len == RL_VAL && memcmp(got.u.s.ptr, value.u.s.ptr, RL_VAL) == 0);
            if (id < RL_IDS) check->present[id++] = true;
        }
    }
    store_iter_close(&iter);
    if (check->status == CN_EOF) check->status = CN_OK;
    check->status = txn_stmt_end(txn, check->status);
    txn_rollback(txn);
    mem_account_close(tst->base.runtime, ctx.account);
}

/* Rows first.. all present, or all absent when maybe, which a commit of unknown outcome allows. */
static bool rl_block(const struct rl_check *check, uint64_t first, uint64_t n, bool want, bool maybe)
{
    uint64_t found = 0;
    for (uint64_t id = first; id < first + n; id++) found += check->present[id];
    return found == (want ? n : 0) || (maybe && (found == 0 || found == n));
}

bool rl_check_rows(struct ck_test *tst, uint64_t n)
{
    struct rl_check check = {.tst = tst};
    return buf_test_run(&tst->base, 1, check_body, &check) && check.status == CN_OK &&
           rl_block(&check, 0, n, true, false);
}

/* After a crash or a close: the recovered root's free pages are overwritten, the file opened again, and every row of
 * a commit that returned CN_OK reads back whole. */
static void rl_verify(struct ck_test *tst, const struct rl_run *run, int *failed)
{
    rl_marked = 0;
    CN_CHECK(buf_test_run(&tst->base, 1, mark_body, tst) && rl_mark_status == CN_ERR_DISK_FULL);
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    static struct rl_check check;
    check.tst = tst;
    CN_CHECK(buf_test_run(&tst->base, 1, check_body, &check) && check.status == CN_OK);
    CN_CHECK(rl_block(&check, 0, RL_A, true, false));
    CN_CHECK(rl_block(&check, RL_A, RL_B, run->b == CN_OK, run->b == CN_COMMIT_UNKNOWN));
    CN_CHECK(rl_block(&check, RL_A + RL_B, RL_C, run->c == CN_OK, run->c == CN_COMMIT_UNKNOWN));
}

CN_TEST(f_ckpt_log_write_through)
{
    struct ck_test *tst = &ck_test;
    for (uint32_t cut = 0; cut < 3; cut++) {
        bool verified = false;
        CN_CHECK(ck_start(tst, 97, "V:\\ck.db"));
        CN_CHECK(os_sim_volume_add('V', &(struct os_sim_volume){.volatile_cache = true}) == CN_OK && ck_create(tst));
        CN_CHECK(os_file_create_durable(tst->file, tst->path, &verified) == CN_OK && ck_recover(tst, 0) == CN_OK);
        struct log *log = &tst->ckp->log;
        CN_CHECK(log->file != tst->file);
        uint64_t epoch = log->epoch;
        if (cut == 2) {
            // Outstanding reservations fill the fixed run. This commit must checkpoint and reserve again.
            uint32_t tag = 0;
            for (uint32_t left = log->log_blocks; left > 0; left -= log->batch_blocks_max)
                CN_CHECK(log_reserve(log, log->batch_blocks_max, &tag) == CN_OK);
        }
        if (cut == 0)
            os_sim_crash_at(OS_SIM_CALL_WRITE, os_sim_calls(OS_SIM_CALL_WRITE) + 1, OS_SIM_CRASH_LOSE, 0);
        cn_status status = rl_load(tst, 0, 1);
        if (cut == 0) {
            CN_CHECK(status == CN_COMMIT_UNKNOWN);
        } else {
            CN_CHECK(status == CN_OK && log->epoch == epoch + (cut == 2) && log->next_block == 1);
            os_sim_crash(OS_SIM_CRASH_LOSE, 0);
        }
        CN_CHECK(ck_temp_reopen(tst) && ck_recover(tst, 0) == CN_OK);
        struct rl_check check = {.tst = tst};
        CN_CHECK(buf_test_run(&tst->base, 1, check_body, &check) && check.status == CN_OK);
        CN_CHECK(check.present[0] == (cut != 0));
        ck_stop(tst);
    }
}

CN_TEST(u_ckpt_release_reuse)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(rl_setup(tst, 94));
    uint64_t file_pages = sm_file_pages(tst->ckp->sm), free_pages = sm_free_pages(tst->ckp->sm);
    CN_CHECK(rl_steps(tst, true) == CN_OK && sm_free_pages(tst->ckp->sm) > free_pages);
    struct rl_run run = {0};
    // The release above runs again first: a pass at an unchanged durable epoch releases nothing more.
    rl_scenario(tst, &run);
    CN_CHECK(run.b == CN_OK && run.c == CN_OK);
    // Rows B and C, their drain and the checkpoint all fit in the released pages.
    CN_CHECK(sm_file_pages(tst->ckp->sm) == file_pages);
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    rl_verify(tst, &run, failed);
    CN_CHECK(rl_marked > 0);
    ck_stop(tst);
}

/* What a release gave back is overwritten at once, and the process dies before a checkpoint covers the second
 * release: the root the slots hold reaches none of those pages. */
CN_TEST(u_ckpt_release_durable)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(rl_setup(tst, 93));
    struct rl_run run = {.overwrite = true};
    rl_scenario(tst, &run);
    CN_CHECK(run.b == CN_OK && run.c == CN_OK);
    os_sim_crash(OS_SIM_CRASH_KEEP, 0);
    CN_CHECK(ck_temp_reopen(tst));
    CN_CHECK(ck_recover(tst, 0) == CN_OK);
    rl_verify(tst, &run, failed);
    ck_stop(tst);
}

CN_TEST(f_ckpt_release_crash)
{
    struct ck_test *tst = &ck_test;
    static const uint32_t classes[3] = {OS_SIM_CALL_WRITE, OS_SIM_CALL_SYNC, OS_SIM_CALL_RESIZE};
    uint32_t crashes = 0;
    for (uint32_t cls = 0; cls < 3 && *failed == 0; cls++) {
        for (uint64_t nth = 1; *failed == 0; nth++) {
            CN_CHECK(rl_setup(tst, 95 + nth));
            uint64_t call = os_sim_calls(classes[cls]) + nth;
            os_sim_crash_at(classes[cls], call, nth % 2 == 0 ? OS_SIM_CRASH_RANDOM : OS_SIM_CRASH_KEEP, nth);
            struct rl_run run = {0};
            rl_scenario(tst, &run);
            if (os_sim_calls(classes[cls]) < call) {
                CN_CHECK(run.b == CN_OK && run.c == CN_OK);
                ck_stop(tst);
                break;
            }
            crashes++;
            CN_CHECK(ck_temp_reopen(tst));
            CN_CHECK(ck_recover(tst, 0) == CN_OK);
            rl_verify(tst, &run, failed);
            if (*failed) printf("  f_ckpt_release_crash: class %u, call %llu\n", cls, (unsigned long long)nth);
            ck_stop(tst);
        }
    }
    printf("  f_ckpt_release_crash: %u crashes\n", crashes);
    CN_CHECK(crashes > 0);
}

/* Whether a checkpoint was asked for or begun since started was before. */
static bool rl_asked(struct ckpt *ckp, uint32_t before)
{
    os_mutex_lock(&ckp->queue_mutex);
    const bool asked = (ckp->requested & CKPT_REASON_SPACE) != 0 || ckp->started != before;
    os_mutex_unlock(&ckp->queue_mutex);
    return asked;
}

/* Host thread: waits for the checkpoint after before, and whether it succeeded. */
static bool rl_served(struct ckpt *ckp, uint32_t before)
{
    for (uint32_t seen = atomic_load(&ckp->ended); !ckpt_reached(seen, before + 1); seen = atomic_load(&ckp->ended))
        os_park(&ckp->ended, seen, 100);
    return ckp->ended_status == CN_OK;
}

static uint32_t rl_started(struct ckpt *ckp)
{
    os_mutex_lock(&ckp->queue_mutex);
    const uint32_t started = ckp->started;
    os_mutex_unlock(&ckp->queue_mutex);
    return started;
}

/* Pages freed up to half the free pages ask for nothing; one more asks for a checkpoint, after which a release pass
 * gives the drain's frees back; a check with nothing freed since asks for nothing. */
CN_TEST(u_ckpt_space_trigger)
{
    struct ck_test *tst = &ck_test;
    // Rows B loaded and drained after the setup's checkpoint: their frees are in an epoch no root slot has reached.
    CN_CHECK(rl_setup(tst, 92) && rl_load(tst, RL_A, RL_B) == CN_OK && rl_steps(tst, false) == CN_OK);
    struct ckpt *ckp = tst->ckp;
    atomic_store(&ckp->space_mark, bt_meta_freed_pages(&ckp->meta));
    const uint64_t free_pages = sm_free_pages(ckp->sm);
    const uint64_t room = free_pages > CKPT_SPACE_PAGES ? free_pages : CKPT_SPACE_PAGES;
    uint32_t before = rl_started(ckp);
    uint32_t ticket = 0;
    atomic_fetch_add(&ckp->meta.freed_pages, room / 2);
    ckpt_space_check(ckp, false, &ticket);
    CN_CHECK(!rl_asked(ckp, before) && ticket == 0);
    atomic_fetch_add(&ckp->meta.freed_pages, 1);
    ckpt_space_check(ckp, false, &ticket);
    CN_CHECK(rl_asked(ckp, before) && ticket != 0 && rl_served(ckp, before));
    // That checkpoint puts both root slots past the frees: the release pass gives them back.
    const uint64_t free_before = sm_free_pages(ckp->sm);
    before = rl_started(ckp);
    CN_CHECK(rl_steps(tst, true) == CN_OK && sm_free_pages(ckp->sm) > free_before);
    ticket = 0;
    ckpt_space_check(ckp, false, &ticket);
    CN_CHECK(!rl_asked(ckp, before) && ticket == 0);
    ck_stop(tst);
}
