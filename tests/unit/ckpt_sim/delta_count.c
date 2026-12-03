/* The live delta's page count against a walk of the tree, through writes, deletes, rollbacks, drains, trims,
 * checkpoints, a reopen after a checkpoint and a recovery that replays the log. */
#include "ck_test.h"

enum : uint64_t { DC_ROWS = 600, DC_VALUE = 300 };

struct dc_census {
    struct ck_test *tst;
    uint64_t pages;
    bool valid;
};

static uint32_t dc_rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

/* Inner pages and the leaves their level-1 cells name; leaves are counted, not read. */
// NOLINTNEXTLINE(misc-no-recursion): one call per tree level
static bool dc_walk(struct dc_census *census, fmt_pref pref, uint32_t level)
{
    struct ck_test *tst = census->tst;
    static uint8_t copies[40][FMT_PAGE_SIZE];
    buf_frame *frame = nullptr;
    census->pages++;
    if (level == 0) return true;
    if (buf_fix(tst->base.pool, tst->slot, pref, FMT_PAGE_INNER, BT_TREE_ID_DELTA, BUF_SHARED, &frame) != CN_OK)
        return false;
    uint8_t *page = copies[level];
    memcpy(page, buf_data(frame), FMT_PAGE_SIZE);
    buf_unfix(tst->base.pool, frame, BUF_SHARED);
    const uint32_t n = dc_rd16(page + 28);
    for (uint32_t i = 0; i < n; i++) {
        struct fmt_inner_cell cell;
        base_cursor cur = {page + dc_rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
        if (!fmt_inner_cell_decode(&cur, &cell) || !dc_walk(census, cell.child, level - 1)) return false;
    }
    return true;
}

static void dc_census_body(void *arg, uint32_t, int *)
{
    struct dc_census *census = arg;
    const struct fmt_tree_ref ref = txn_delta_ref(ckpt_txn_mgr(census->tst->ckp));
    census->pages = 0;
    census->valid = ref.root.page_id == 0 || dc_walk(census, ref.root, ref.height - 1u);
}

/* The count store_delta_size reports equals the pages the walk finds. */
static bool dc_same(struct ck_test *tst, const char *when)
{
    struct dc_census census = {.tst = tst};
    uint64_t bytes = 0, cap = 0;
    if (!buf_test_run(&tst->base, 1, dc_census_body, &census) || !census.valid) return false;
    store_delta_size(ckpt_store(tst->ckp), &bytes, &cap);
    if (bytes == census.pages * FMT_PAGE_SIZE) return true;
    printf("  %s: delta size %llu pages, the tree holds %llu\n", when, (unsigned long long)(bytes / FMT_PAGE_SIZE),
           (unsigned long long)census.pages);
    return false;
}

struct dc_job {
    struct ck_test *tst;
    struct txn *txn;
    uint64_t first, n;
    cn_status status;
};

/* Worker: one statement that deletes the properties first.. that ck_txn_store wrote. */
static void dc_delete_body(void *arg, uint32_t, int *)
{
    struct dc_job *job = arg;
    struct base_error error = {0};
    mem_account account = 0;
    uint32_t stmt = 0;
    job->status = mem_account_open(job->tst->base.runtime, 2, 4, &account);
    if (job->status != CN_OK) return;
    const struct run_ctx ctx = {.runtime = job->tst->base.runtime,
                                .account = account,
                                .temp = job->tst->temp,
                                .pool = job->tst->base.pool,
                                .error = &error};
    job->status = txn_stmt_begin(job->txn, true, &stmt);
    if (job->status == CN_OK) job->status = store_stmt_open(job->txn, &ctx);
    for (uint64_t i = 0; i < job->n && job->status == CN_OK; i++) {
        struct store_key key = {0};
        store_key_ids(&key, FMT_KS_NPROP, (const uint64_t[]){1, 5, job->first + i}, 3);
        struct store_wstate wst = {0};
        struct sch_wait_desc wait = {0};
        job->status = store_del(job->txn, &wst, &wait, store_key_slice(&key));
    }
    job->status = txn_stmt_end(job->txn, job->status);
    mem_account_close(job->tst->base.runtime, account);
}

static bool dc_delete(struct ck_test *tst, uint64_t first, uint64_t n)
{
    struct dc_job job = {.tst = tst, .first = first, .n = n};
    if (txn_begin(ckpt_txn_mgr(tst->ckp), 0, nullptr, 0, &job.txn) != CN_OK) return false;
    if (!buf_test_run(&tst->base, 1, dc_delete_body, &job) || job.status != CN_OK) {
        txn_rollback(job.txn);
        return false;
    }
    return ck_commit(tst, job.txn, nullptr) == CN_OK;
}

static bool dc_store(struct ck_test *tst, uint64_t first, uint64_t n)
{
    struct txn *txn = ck_txn_store(tst, first, n, DC_VALUE);
    return txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK;
}

static bool dc_rollback(struct ck_test *tst, uint64_t first, uint64_t n)
{
    struct txn *txn = ck_txn_store(tst, first, n, DC_VALUE);
    if (txn == nullptr) return false;
    txn_rollback(txn);
    return true;
}

/* Worker: drain and trim steps until a pass folds nothing. */
static void dc_drain_body(void *arg, uint32_t, int *)
{
    struct dc_job *job = arg;
    static struct store_maint maint;
    struct base_error error = {0};
    mem_account account = 0;
    struct sch_wait_desc wait = {0};
    job->status = mem_account_open(job->tst->base.runtime, MEM_BACKGROUND_MIN_SLABS, 16, &account);
    if (job->status != CN_OK) return;
    const struct run_ctx ctx = {.runtime = job->tst->base.runtime,
                                .account = account,
                                .temp = job->tst->temp,
                                .pool = job->tst->base.pool,
                                .error = &error};
    memset(&maint, 0, sizeof maint);
    cn_status status = CN_OK;
    while (status == CN_OK) status = store_drain_step(ckpt_store(job->tst->ckp), &ctx, &maint, &wait);
    store_maint_drop(&maint);
    job->status = status == CN_EOF ? CN_OK : status == CN_WAIT ? CN_ERR_INTERNAL : status;
    mem_account_close(job->tst->base.runtime, account);
}

static bool dc_drain(struct ck_test *tst)
{
    struct dc_job job = {.tst = tst};
    return buf_test_run(&tst->base, 1, dc_drain_body, &job) && job.status == CN_OK;
}

/* Writes, deletes and rollbacks, a drain with its trims, again after a checkpoint and a reopen, and again after a
 * recovery that replays them: after each step the count is the tree's. */
CN_TEST(u_ckpt_delta_pages_census)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 21, "C:\\dc.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(dc_same(tst, "empty"));
    CN_CHECK(dc_store(tst, 0, DC_ROWS) && dc_same(tst, "stored"));
    CN_CHECK(dc_rollback(tst, DC_ROWS, DC_ROWS / 2) && dc_same(tst, "rolled back"));
    CN_CHECK(dc_delete(tst, 0, DC_ROWS / 3) && dc_same(tst, "deleted"));
    CN_CHECK(dc_drain(tst) && dc_same(tst, "drained"));
    CN_CHECK(dc_store(tst, DC_ROWS, DC_ROWS) && dc_same(tst, "stored again"));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && dc_same(tst, "checkpointed"));
    CN_CHECK(ck_recover(tst, 0) == CN_OK && dc_same(tst, "reopened"));
    CN_CHECK(dc_delete(tst, DC_ROWS, DC_ROWS / 2) && dc_rollback(tst, 0, DC_ROWS / 2) && dc_same(tst, "deleted again"));
    CN_CHECK(dc_drain(tst) && dc_same(tst, "drained after the reopen"));
    // No checkpoint: the recovery replays these commits into the delta it reopened.
    CN_CHECK(dc_store(tst, 3 * DC_ROWS, DC_ROWS) && dc_delete(tst, 3 * DC_ROWS, DC_ROWS / 4));
    CN_CHECK(ck_recover(tst, 0) == CN_OK && dc_same(tst, "replayed"));
    // The root the replay wrote holds the count.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && dc_same(tst, "reopened after the replay"));
    CN_CHECK(dc_drain(tst) && dc_same(tst, "drained after the replay"));
    ck_stop(tst);
}
