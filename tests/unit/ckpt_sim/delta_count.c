/* The page count of the live delta against a walk of the tree, through writes, deletes, rollbacks, drains, trims,
 * checkpoints, a reopen after a checkpoint and a recovery that replays the log. */
#include "ck_test.h"

enum : uint64_t { DC_ROWS = 600, DC_VALUE = 300, DC_LARGE = 40, DC_LARGE_VALUE = 9000 };

struct dc_census {
    struct ck_test *tst;
    uint64_t pages;
    uint64_t large;
    bool valid;
};

static uint32_t dc_rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

/* The pages of the large values of a leaf: one index page above the data pages each. */
static bool dc_leaf(struct dc_census *census, fmt_pref pref)
{
    struct ck_test *tst = census->tst;
    buf_frame *frame = nullptr;
    if (buf_fix(tst->base.pool, tst->slot, pref, FMT_PAGE_LEAF_SLOTTED, BT_TREE_ID_DELTA, BUF_SHARED, &frame) != CN_OK)
        return false;
    const uint8_t *page = buf_data(frame);
    const uint32_t n = dc_rd16(page + 28);
    bool ok = true;
    for (uint32_t i = 0; ok && i < n; i++) {
        struct fmt_leaf_cell cell;
        base_cursor cur = {page + dc_rd16(page + 34 + (size_t)2 * i), page + FMT_PAGE_SIZE};
        ok = fmt_leaf_cell_decode(&cur, &cell);
        if (!ok || !cell.value_is_lob) continue;
        struct fmt_lob lob;
        base_cursor ref = {cell.value.ptr + 1, cell.value.ptr + cell.value.len};
        ok = fmt_lob_decode(&ref, &lob) && lob.depth == 1;
        const uint64_t room = FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES;
        census->pages += 1 + (lob.len + room - 1) / room;
        census->large++;
    }
    buf_unfix(tst->base.pool, frame, BUF_SHARED);
    return ok;
}

/* Inner pages, leaves and the large values of the leaves. */
static bool dc_walk(struct dc_census *census, fmt_pref pref, uint32_t level)
{
    struct ck_test *tst = census->tst;
    static uint8_t copies[40][FMT_PAGE_SIZE];
    buf_frame *frame = nullptr;
    census->pages++;
    if (level == 0) return dc_leaf(census, pref);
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
    census->pages = census->large = 0;
    census->valid = ref.root.page_id == 0 || dc_walk(census, ref.root, ref.height - 1u);
}

/* count store_delta_size: reports equals to the number of pages found in the walk, and the walk met n_large large
 * values. */
static bool dc_same_large(struct ck_test *tst, uint64_t n_large, const char *when)
{
    struct dc_census census = {.tst = tst};
    uint64_t bytes = 0, cap = 0;
    if (!buf_test_run(&tst->base, 1, dc_census_body, &census) || !census.valid) return false;
    store_delta_size(ckpt_store(tst->ckp), &bytes, &cap);
    if (bytes == census.pages * FMT_PAGE_SIZE && census.large == n_large) return true;
    printf("  %s: delta size %llu pages, the tree holds %llu and %llu large values\n", when,
           (unsigned long long)(bytes / FMT_PAGE_SIZE), (unsigned long long)census.pages,
           (unsigned long long)census.large);
    return false;
}

static bool dc_same(struct ck_test *tst, const char *when)
{
    return dc_same_large(tst, 0, when);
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

static bool dc_store_large(struct ck_test *tst, uint64_t first, uint64_t n)
{
    struct txn *txn = ck_txn_store(tst, first, n, DC_LARGE_VALUE);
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

/* Writes, deletes and rollbacks, a drain with its trims, the same after a checkpoint and a reopen, and again after a
 * recovery that replays them. After each step the count is the tree's. */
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
    // No checkpoint: the recovery replays these commits into the delta that it reopened.
    CN_CHECK(dc_store(tst, 3 * DC_ROWS, DC_ROWS) && dc_delete(tst, 3 * DC_ROWS, DC_ROWS / 4));
    CN_CHECK(ck_recover(tst, 0) == CN_OK && dc_same(tst, "replayed"));
    // The root that the replay wrote holds the count.
    CN_CHECK(ck_recover(tst, 0) == CN_OK && dc_same(tst, "reopened after the replay"));
    CN_CHECK(dc_drain(tst) && dc_same(tst, "drained after the replay"));
    ck_stop(tst);
}

/* The same count with large values: over a value at the first key, overwrites, a rollback, deletes, a checkpoint, a
 * replay and a drain. */
CN_TEST(u_ckpt_delta_large_census)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 22, "C:\\dc.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(dc_store_large(tst, 0, 1) && dc_same_large(tst, 1, "first"));
    CN_CHECK(dc_store_large(tst, 0, DC_LARGE) && dc_same_large(tst, DC_LARGE + 1, "overwritten"));
    struct txn *txn = ck_txn_store(tst, 0, DC_LARGE, DC_LARGE_VALUE);
    CN_CHECK(txn != nullptr && dc_same_large(tst, 2 * DC_LARGE + 1, "not committed"));
    // A rollback leaves its versions in the delta till the trim.
    txn_rollback(txn);
    CN_CHECK(dc_same_large(tst, 2 * DC_LARGE + 1, "rolled back"));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(dc_same_large(tst, 2 * DC_LARGE + 1, "reopened"));
    CN_CHECK(dc_store_large(tst, 0, 4) && dc_delete(tst, 0, 2) && dc_same_large(tst, 2 * DC_LARGE + 5, "deleted"));
    CN_CHECK(ck_recover(tst, 0) == CN_OK && dc_same_large(tst, 2 * DC_LARGE + 5, "replayed"));
    CN_CHECK(dc_drain(tst) && dc_same(tst, "drained"));
    ck_stop(tst);
}
