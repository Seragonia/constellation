/* Tree rules that need the checkpoint path, on os_sim: a release and a reclaim raced against a writer of the freed page
 * and a checkpoint-path commit, and the reopen halves of the tree fault tests. */
#include "ck_test.h"
#include <stdlib.h>

enum : uint32_t {
    TR_TAG = 0x80F0,
    TR_KEY = 308,
    TR_VAL = 400,
    TR_TREE = 77,
    TR_MARK_AT = 256,
    TR_MARK_BYTES = 64,
    TR_LOB_BYTES = 6000,
    RACE_POINTS_MAX = 4000,
    RACE_IDLE = 12,
};
enum : uint8_t { TR_MARK = 0xA5, TR_STALE = 0x11 };

static struct sm_edit tr_edit;
static bt_cursor tr_cur;
static cn_status tr_halt_at_end;

/* Meta rows under a tag that no keyspace uses, so the root reaches them and nothing else reads them. */
static cn_slice tr_key(uint8_t *buf, uint64_t id)
{
    buf[0] = (uint8_t)(TR_TAG >> 8);
    buf[1] = (uint8_t)TR_TAG;
    memset(buf + 2, 'P', TR_KEY - 10);
    for (uint32_t i = 0; i < 8; i++) buf[TR_KEY - 8 + i] = (uint8_t)(id >> (56 - 8 * i));
    return (cn_slice){buf, TR_KEY};
}

static cn_slice tr_val(uint8_t *buf, uint64_t id, uint64_t version)
{
    for (uint32_t i = 0; i < TR_VAL; i++) buf[i] = (uint8_t)(id * 7 + version * 13 + i);
    return (cn_slice){buf, TR_VAL};
}

static uint32_t tr_seed(void)
{
    return (uint32_t)ck_db_id[0] | (uint32_t)ck_db_id[1] << 8 | (uint32_t)ck_db_id[2] << 16 |
           (uint32_t)ck_db_id[3] << 24;
}

static uint32_t rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

static uint64_t rd_be(const uint8_t *ptr)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < 8; i++) val = val << 8 | ptr[i];
    return val;
}

/* Worker: an edit of ops meta operations on the database's gate. */
static cn_status tr_begin(struct ckpt *ckp, struct sm_edit *edit, uint32_t ops)
{
    memset(edit, 0, sizeof *edit);
    struct sch_wait_desc wait = {0};
    CN_TRY(sch_edit_begin(ckp->deps.sch, &ckp->gate, &wait));
    cn_status status =
        sm_reserve_pages(ckp->sm, edit, (2 * ops + 2) * bt_op_pages(&ckp->meta.tree, ckp->sm), SM_ORDINARY);
    if (status != CN_OK) sch_edit_end(ckp->deps.sch, &ckp->gate);
    return status;
}

static cn_status tr_end(struct ckpt *ckp, struct sm_edit *edit, cn_status status)
{
    if (status == CN_OK || status == CN_EOF) {
        cn_status flushed = bt_meta_flush_frees(&ckp->meta, ckp->sm, edit);
        if (flushed != CN_OK) status = flushed;
    }
    sm_unreserve_pages(ckp->sm, edit);
    struct buf_file_stats stats;
    buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &stats);
    tr_halt_at_end = stats.halted;
    sch_edit_end(ckp->deps.sch, &ckp->gate);
    return status;
}

static cn_status tr_put(struct ckpt *ckp, cn_slice key, cn_slice val, uint32_t flags)
{
    CN_TRY(tr_begin(ckp, &tr_edit, 1));
    return tr_end(ckp, &tr_edit, bt_put(ckp->deps.buf, ckp->sm, &tr_edit, &ckp->meta.tree, key, val, flags, nullptr));
}

static cn_status tr_del(struct ckpt *ckp, cn_slice key)
{
    CN_TRY(tr_begin(ckp, &tr_edit, 1));
    return tr_end(ckp, &tr_edit, bt_del(ckp->deps.buf, ckp->sm, &tr_edit, &ckp->meta.tree, key, nullptr));
}

static bool tr_holds(struct ckpt *ckp, uint64_t id, uint64_t version)
{
    static uint8_t kbuf[TR_KEY], vbuf[TR_VAL];
    cn_slice key = tr_key(kbuf, id), want = tr_val(vbuf, id, version), got_key, val;
    bool lob = false;
    bool ok = bt_seek(&tr_cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, key, BT_GE) == CN_OK &&
              bt_entry(&tr_cur, &got_key, &val, &lob) == CN_OK && got_key.len == key.len &&
              memcmp(got_key.ptr, key.ptr, key.len) == 0 && val.len == want.len &&
              memcmp(val.ptr, want.ptr, want.len) == 0;
    bt_cursor_close(&tr_cur);
    return ok;
}

/* Meta rows under tag whose next eight bytes (the epoch of KS_FREED, the owner of KS_STAGED) lie in [low, high], and
 * the large values among them. */
static cn_status tr_rows(struct ckpt *ckp, bt_cursor *cur, uint16_t tag, uint64_t low, uint64_t high, uint64_t *n,
                         uint64_t *lobs)
{
    uint8_t from[10] = {(uint8_t)(tag >> 8), (uint8_t)tag};
    for (uint32_t i = 0; i < 8; i++) from[2 + i] = (uint8_t)(low >> (56 - 8 * i));
    *n = 0;
    if (lobs != nullptr) *lobs = 0;
    cn_status status = bt_seek(cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, (cn_slice){from, 10}, BT_GE);
    for (; status == CN_OK; status = bt_next(cur)) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(cur, &key, &val, &lob);
        if (status != CN_OK || key.len < 10 || memcmp(key.ptr, from, 2) != 0 || rd_be(key.ptr + 2) > high) break;
        (*n)++;
        if (lobs != nullptr && val.len > 0 && val.ptr[0] == FMT_FREED_LOB) (*lobs)++;
    }
    bt_cursor_close(cur);
    return status == CN_EOF || status == CN_OK ? CN_OK : status;
}

/* The freed rows that both root slots allow. The steps' own edits add rows of later epochs. */
static cn_status tr_freed(struct ckpt *ckp, uint64_t *n, uint64_t *lobs)
{
    return tr_rows(ckp, &tr_cur, FMT_KS_FREED, 0, ckp->root.epoch, n, lobs);
}

/* Step after step while one releases something. */
static cn_status tr_release_all(struct ckpt *ckp)
{
    struct sch_wait_desc wait = {0};
    for (uint64_t rows = UINT64_MAX, now = 0;; rows = now) {
        CN_TRY(bt_meta_release_from(&ckp->meta, ckp->sm, &tr_edit, ckp->root.epoch, nullptr, 0, 64,
                                    &(struct bt_release_pos){0}, &wait));
        uint64_t lobs = 0;
        CN_TRY(tr_freed(ckp, &now, &lobs));
        if (now == rows) return CN_OK;
    }
}

static cn_status tr_release_once(struct ckpt *ckp)
{
    struct sch_wait_desc wait = {0};
    return bt_meta_release_from(&ckp->meta, ckp->sm, &tr_edit, ckp->root.epoch, nullptr, 0, 64,
                                &(struct bt_release_pos){0}, &wait);
}

static fmt_pref tr_leaf_of(struct ckpt *ckp, cn_slice key)
{
    const bt_tree *tree = &ckp->meta.tree;
    fmt_pref pref = tree->ref.root;
    for (uint32_t level = tree->ref.height - 1u; level > 0; level--) {
        buf_frame *frame = nullptr;
        if (buf_fix(ckp->deps.buf, ckp->deps.db_slot, pref, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) != CN_OK)
            return (fmt_pref){0};
        const uint8_t *page = buf_data(frame);
        for (uint32_t i = 0; i < rd16(page + 28); i++) {
            struct fmt_inner_cell cell;
            base_cursor cur = {page + rd16(page + 32 + (size_t)2 * i), page + FMT_PAGE_SIZE};
            if (!fmt_inner_cell_decode(&cur, &cell)) break;
            size_t len = cell.key.len < key.len ? cell.key.len : key.len;
            int cmp = len == 0 ? 0 : memcmp(cell.key.ptr, key.ptr, len);
            if (i == 0 || cmp < 0 || (cmp == 0 && cell.key.len <= key.len)) pref = cell.child;
        }
        buf_unfix(ckp->deps.buf, frame, BUF_SHARED);
    }
    return pref;
}

static bool tr_evicts(struct ckpt *ckp, uint64_t page)
{
    return buf_test_evicts(ckp->deps.buf, ckp->deps.db_slot, page);
}

static void tr_read_fails(enum os_sim_fault fault, bool twice)
{
    uint64_t next = os_sim_calls(OS_SIM_CALL_READ) + 1;
    os_sim_fail_nth(OS_SIM_CALL_READ, next, fault, fault == OS_SIM_FAIL ? CN_ERR_IO : CN_OK, false);
    if (twice) os_sim_fail_nth(OS_SIM_CALL_READ, next + 1, fault, CN_ERR_IO, false);
}

struct tr_job {
    struct ck_test *tst;
    uint64_t first;
    uint64_t n;
    uint64_t version;
    uint64_t lob_id;
    struct fmt_lob lob;
};

static void fill_body(void *arg, uint32_t, int *failed)
{
    struct tr_job *job = arg;
    static uint8_t kbuf[TR_KEY], vbuf[TR_VAL];
    for (uint64_t id = job->first; id < job->first + job->n; id++)
        CN_CHECK(tr_put(job->tst->ckp, tr_key(kbuf, id), tr_val(vbuf, id, job->version), BT_PUT_UPSERT) == CN_OK);
}

static void drop_body(void *arg, uint32_t, int *failed)
{
    struct tr_job *job = arg;
    static uint8_t kbuf[TR_KEY];
    for (uint64_t id = job->first; id < job->first + job->n; id++)
        CN_CHECK(tr_del(job->tst->ckp, tr_key(kbuf, id)) == CN_OK);
}

/* Worker: a large value under a fresh staging owner is installed as row lob_id of the tree, which publishes its owner.
 * Its staged rows are then retired. */
static void lob_body(void *arg, uint32_t, int *failed)
{
    struct tr_job *job = arg;
    struct ck_test *tst = job->tst;
    struct ckpt *ckp = tst->ckp;
    static struct lob_writer writer;
    static uint8_t bytes[TR_LOB_BYTES], kbuf[TR_KEY];
    memset(bytes, (int)job->lob_id, sizeof bytes);
    mem_account account = 0;
    CN_CHECK(mem_account_open(tst->base.runtime, 2, 4, &account) == CN_OK);
    struct base_error error = {0};
    const struct run_ctx ctx = {
        .runtime = tst->base.runtime, .account = account, .temp = tst->temp, .pool = tst->base.pool, .error = &error};
    uint64_t owner = txn_counter_next(ckpt_txn_mgr(ckp), FMT_SEQ_STAGING_OWNER);
    const struct lob_target target = {&ctx, &ckp->meta, ckp->sm, owner, tst->slot};
    lob_loc loc;
    cn_status status = lob_write_begin(&writer, &target, FMT_TAG_STRING);
    if (status == CN_OK) status = lob_write(&writer, (cn_slice){bytes, sizeof bytes});
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    if (status != CN_OK) lob_write_abort(&writer);
    mem_account_close(tst->base.runtime, account);
    CN_CHECK(status == CN_OK && loc.lob.depth == 1);
    uint8_t val[32];
    base_wcursor out = {val, val + sizeof val};
    CN_CHECK(fmt_lob_encode(&loc.lob, &out));
    CN_CHECK(ckpt_edit_put_lob(ckp, &tr_edit, MEM_ACC_RES_COMMIT, &ckp->meta.tree, tr_key(kbuf, job->lob_id),
                               (cn_slice){val, (uint64_t)(out.p - val)}, owner) == CN_OK);
    struct sch_wait_desc wait = {0};
    for (bool done = false; !done;)
        CN_CHECK(bt_meta_retire_step(&ckp->meta, ckp->sm, &tr_edit, owner, 16, &wait, &done) == CN_OK);
    job->lob = loc.lob;
}

/* One edit puts key first, then key second, whose leaf is not resident and whose read fails once or twice. */
static cn_status two_puts(struct ckpt *ckp, uint64_t first, uint64_t second, bool twice)
{
    static uint8_t key_a[TR_KEY], key_b[TR_KEY], vbuf[TR_VAL];
    cn_slice key = tr_key(key_b, second);
    if (!tr_evicts(ckp, tr_leaf_of(ckp, key).page_id)) return CN_ERR_ARGUMENT;
    CN_TRY(tr_begin(ckp, &tr_edit, 2));
    cn_status status = bt_put(ckp->deps.buf, ckp->sm, &tr_edit, &ckp->meta.tree, tr_key(key_a, first),
                              tr_val(vbuf, first, 1), BT_PUT_UPSERT, nullptr);
    tr_read_fails(OS_SIM_FAIL, twice);
    if (status == CN_OK)
        status = bt_put(ckp->deps.buf, ckp->sm, &tr_edit, &ckp->meta.tree, key, tr_val(vbuf, second, 1), BT_PUT_UPSERT,
                        nullptr);
    return tr_end(ckp, &tr_edit, status);
}

static void retry_once_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    CN_CHECK(two_puts(ckp, 10, 300, false) == CN_OK && tr_halt_at_end == CN_OK);
}

static void retry_twice_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    CN_CHECK(two_puts(ckp, 20, 200, true) == CN_ERR_IO && tr_halt_at_end == CN_ERR_IO);
}

/* Worker: every row holds version 0 except keys 10 and 300, which the retried edit set to 1. */
static void retry_check_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    for (uint64_t id = 0; id < 400; id++) CN_CHECK(tr_holds(ckp, id, id == 10 || id == 300 ? 1 : 0));
}

static void retry_after_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    static uint8_t kbuf[TR_KEY], vbuf[TR_VAL];
    CN_CHECK(tr_put(ckp, tr_key(kbuf, 200), tr_val(vbuf, 200, 2), BT_PUT_UPSERT) == CN_OK);
}

static void retry_after_check_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    CN_CHECK(tr_holds(ckp, 200, 2) && tr_holds(ckp, 20, 0) && tr_holds(ckp, 10, 1));
}

CN_TEST(f_edit_read_retry_reopen)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 90, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct tr_job fill = {.tst = tst, .n = 400};
    CN_CHECK(buf_test_run(&tst->base, 1, fill_body, &fill) && tst->ckp->meta.tree.ref.height >= 3);
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, retry_once_body, tst->ckp));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    uint64_t generation = tst->ckp->root.generation;
    CN_CHECK(buf_test_run(&tst->base, 1, retry_twice_body, tst->ckp));
    // The first put of the halted edit is dirty in this epoch, so the checkpoint that would publish it fails.
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_ERR_IO && tst->ckp->root.generation == generation);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->ckp->root.generation == generation);
    CN_CHECK(ckpt_halted(tst->ckp) == CN_OK && tst->info.corruption_page == 0 && tst->info.txns == 0);
    CN_CHECK(buf_test_run(&tst->base, 1, retry_check_body, tst->ckp));
    CN_CHECK(buf_test_run(&tst->base, 1, retry_after_body, tst->ckp));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, retry_after_check_body, tst->ckp));
    ck_stop(tst);
}

static uint64_t lf_marks;

static void lf_fail_body(void *arg, uint32_t, int *failed)
{
    struct tr_job *job = arg;
    struct ckpt *ckp = job->tst->ckp;
    uint64_t rows = 0, lobs = 0, left = 0;
    lf_marks = sm_corruption_mark(ckp->sm);
    CN_CHECK(tr_freed(ckp, &rows, &lobs) == CN_OK && lobs == 1 && rows > 1);
    // The read fails once, then the page reads flipped: each step skips the value without halting, and the plain runs
    // go.
    CN_CHECK(tr_evicts(ckp, job->lob.root.page_id));
    tr_read_fails(OS_SIM_FAIL, false);
    CN_CHECK(tr_release_once(ckp) == CN_OK);
    CN_CHECK(tr_freed(ckp, &left, &lobs) == CN_OK && lobs == 1 && left < rows);
    CN_CHECK(sm_corruption_mark(ckp->sm) == lf_marks);
    (void)tr_evicts(ckp, job->lob.root.page_id);
    tr_read_fails(OS_SIM_FLIP, false);
    CN_CHECK(tr_release_once(ckp) == CN_OK);
    CN_CHECK(tr_freed(ckp, &rows, &lobs) == CN_OK && lobs == 1);
    CN_CHECK(sm_corruption_mark(ckp->sm) == lf_marks + 1 && sm_corruption_page(ckp->sm) == job->lob.root.page_id);
    struct buf_file_stats stats;
    buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &stats);
    CN_CHECK(stats.halted == CN_OK);
}

static void lf_survives_body(void *arg, uint32_t, int *failed)
{
    struct ckpt *ckp = arg;
    uint64_t rows = 0, lobs = 0;
    CN_CHECK(tr_freed(ckp, &rows, &lobs) == CN_OK && lobs == 1);
    CN_CHECK(tr_release_all(ckp) == CN_OK);
    CN_CHECK(tr_freed(ckp, &rows, &lobs) == CN_OK && lobs == 0);
}

static void release_all_body(void *arg, uint32_t, int *failed)
{
    CN_CHECK(tr_release_all(arg) == CN_OK);
}

static void lf_gone_body(void *arg, uint32_t, int *failed)
{
    uint64_t rows = 0, lobs = 0;
    CN_CHECK(tr_freed(arg, &rows, &lobs) == CN_OK && lobs == 0);
}

CN_TEST(f_sm_release_lob_read_fail_reopen)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 91, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct tr_job job = {.tst = tst, .first = 2, .n = 38, .lob_id = 1};
    CN_CHECK(buf_test_run(&tst->base, 1, lob_body, &job) && buf_test_run(&tst->base, 1, fill_body, &job));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    // The setup's rows go first, so the value's row is among the first of the next step.
    CN_CHECK(buf_test_run(&tst->base, 1, release_all_body, tst->ckp));
    // The value and the rows beside it are freed in one epoch, which the next root holds in both slots.
    struct tr_job drop = {.tst = tst, .first = 1, .n = 39};
    CN_CHECK(buf_test_run(&tst->base, 1, drop_body, &drop));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, lf_fail_body, &job));
    // A logged commit, then a crash: the replay's root keeps the skipped row.
    struct txn *txn = ck_txn_put(tst, 5, 20);
    CN_CHECK(txn != nullptr && ck_commit(tst, txn, nullptr) == CN_OK);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.txns == 1);
    CN_CHECK(ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, lf_survives_body, tst->ckp));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && ck_recover(tst, 0) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, lf_gone_body, tst->ckp));
    ck_stop(tst);
}

struct cs_case {
    struct tr_job *job;
    uint64_t marks;
    uint64_t page;
};

/* Worker: a release step reads the index page of the freed value B flipped. It is skipped and recorded once, and
 * nothing halts. */
static void cs_freed_body(void *arg, uint32_t, int *failed)
{
    struct cs_case *one = arg;
    struct ckpt *ckp = one->job->tst->ckp;
    uint64_t rows = 0, lobs = 0;
    CN_CHECK(tr_freed(ckp, &rows, &lobs) == CN_OK && lobs == 1);
    one->marks = sm_corruption_mark(ckp->sm);
    one->page = one->job->lob.root.page_id;
    CN_CHECK(tr_evicts(ckp, one->page));
    tr_read_fails(OS_SIM_FLIP, false);
    CN_CHECK(tr_release_once(ckp) == CN_OK);
    CN_CHECK(tr_freed(ckp, &rows, &lobs) == CN_OK && lobs == 1);
    struct buf_file_stats stats;
    buf_file_stats(ckp->deps.buf, ckp->deps.db_slot, &stats);
    CN_CHECK(stats.halted == CN_OK);
}

/* Worker: a leaf flipped on a descent from the current root. */
static void cs_leaf_body(void *arg, uint32_t, int *failed)
{
    struct cs_case *one = arg;
    struct ckpt *ckp = one->job->tst->ckp;
    static uint8_t kbuf[TR_KEY];
    CN_CHECK(tr_holds(ckp, 30, 0));
    one->marks = sm_corruption_mark(ckp->sm);
    one->page = tr_leaf_of(ckp, tr_key(kbuf, 30)).page_id;
    CN_CHECK(one->page != 0 && tr_evicts(ckp, one->page));
    tr_read_fails(OS_SIM_FLIP, false);
    CN_CHECK(bt_seek(&tr_cur, ckp->deps.buf, ckp->sm, &ckp->meta.tree, tr_key(kbuf, 30), BT_GE) == CN_ERR_CORRUPT_PAGE);
    bt_cursor_close(&tr_cur);
}

/* Worker: the index page of the live value A flipped under a read. */
static void cs_lob_body(void *arg, uint32_t, int *failed)
{
    struct cs_case *one = arg;
    struct ckpt *ckp = one->job->tst->ckp;
    static uint8_t bytes[TR_LOB_BYTES];
    const lob_loc loc = lob_loc_of(ckp->deps.buf, ckp->sm, &one->job->lob);
    uint32_t n = 0;
    CN_CHECK(lob_read(ckp->deps.buf, ckp->sm, &loc, 0, bytes, sizeof bytes, &n) == CN_OK && n == sizeof bytes);
    one->marks = sm_corruption_mark(ckp->sm);
    one->page = loc.lob.root.page_id;
    CN_CHECK(tr_evicts(ckp, one->page));
    tr_read_fails(OS_SIM_FLIP, false);
    CN_CHECK(lob_read(ckp->deps.buf, ckp->sm, &loc, 0, bytes, sizeof bytes, &n) == CN_ERR_CORRUPT_PAGE);
}

static void cs_clear_body(void *arg, uint32_t, int *)
{
    struct ckpt *ckp = arg;
    sm_corruption_clear(ckp->sm, sm_corruption_mark(ckp->sm));
}

/* One case: recorded once and absent from the durable root until the next checkpoint, which carries it past a crash.
 * Then it is cleared, as a clean full check would do. */
static void cs_run(struct ck_test *tst, buf_test_body *body, struct cs_case *one, int *failed)
{
    CN_CHECK(tst->ckp->root.corruption_page == 0 && sm_corruption_page(tst->ckp->sm) == 0);
    CN_CHECK(buf_test_run(&tst->base, 1, body, one));
    CN_CHECK(sm_corruption_mark(tst->ckp->sm) == one->marks + 1 && sm_corruption_page(tst->ckp->sm) == one->page);
    CN_CHECK(tst->ckp->root.corruption_page == 0);
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && tst->ckp->root.corruption_page == one->page);
    CN_CHECK(ck_recover(tst, 0) == CN_OK && tst->info.corruption_page == one->page);
    CN_CHECK(ckpt_corruption_page(tst->ckp) == one->page && ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, cs_clear_body, tst->ckp));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK && tst->ckp->root.corruption_page == 0);
}

CN_TEST(u_tree_corruption_seen_root)
{
    struct ck_test *tst = &ck_test;
    CN_CHECK(ck_start(tst, 92, "C:\\ck.db") && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct tr_job rows = {.tst = tst, .n = 60}, live = {.tst = tst, .lob_id = 1000},
                  freed = {.tst = tst, .lob_id = 1001};
    CN_CHECK(buf_test_run(&tst->base, 1, fill_body, &rows) && tst->ckp->meta.tree.ref.height >= 2);
    CN_CHECK(buf_test_run(&tst->base, 1, lob_body, &live) && buf_test_run(&tst->base, 1, lob_body, &freed));
    CN_CHECK(ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, release_all_body, tst->ckp));
    struct tr_job drop = {.tst = tst, .first = 1001, .n = 1};
    CN_CHECK(buf_test_run(&tst->base, 1, drop_body, &drop) && ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
    // The release case goes first, while every space-map page that its other rows need is resident.
    struct cs_case cases[3] = {{.job = &freed}, {.job = &rows}, {.job = &live}};
    cs_run(tst, cs_freed_body, &cases[0], failed);
    if (*failed) return;
    cs_run(tst, cs_leaf_body, &cases[1], failed);
    if (*failed) return;
    cs_run(tst, cs_lob_body, &cases[2], failed);
    ck_stop(tst);
}

/* The race: R releases (or reclaims) the run of page p and then others, one run per step. W waits for p to come free,
 * allocates it, fills a new frame and unpins it. C, once W is done, commits on the checkpoint path. */
struct race {
    struct ck_test *tst;
    bool reclaim;
    uint64_t owner;
    uint64_t durable;
    uint64_t p;
    uint64_t w_gen;
    uint64_t left;
    _Atomic uint32_t r_word;
    _Atomic uint32_t w_word;
    _Atomic uint32_t c_word;
    _Atomic bool r_done;
    bool w_got;
    int broke;
    struct txn *txn;
    cn_status c_status;
    struct cn_commit_info info;
    struct sm_edit r_edit;
    struct sm_edit w_edit;
    bt_cursor r_cur;
};

static struct race race;

static cn_status race_left(struct race *rc, uint64_t *left)
{
    struct ckpt *ckp = rc->tst->ckp;
    if (rc->reclaim) return tr_rows(ckp, &rc->r_cur, FMT_KS_STAGED, rc->owner, rc->owner, left, nullptr);
    return tr_rows(ckp, &rc->r_cur, FMT_KS_FREED, 0, rc->durable, left, nullptr);
}

static void race_bump(struct race *rc, _Atomic uint32_t *word)
{
    atomic_fetch_add_explicit(word, 1, memory_order_release);
    ckpt_word_wake(rc->tst->ckp, word);
}

static enum sch_turn_result release_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct race *rc = state;
    struct ckpt *ckp = rc->tst->ckp;
    *status = CN_OK;
    while (rc->left > 0 && rc->broke == 0) {
        bool done = false;
        cn_status got = rc->reclaim ? bt_meta_reclaim_step(&ckp->meta, ckp->sm, &rc->r_edit, rc->owner, 1, wait, &done)
                                    : bt_meta_release_from(&ckp->meta, ckp->sm, &rc->r_edit, rc->durable, nullptr, 0, 1,
                                                           &(struct bt_release_pos){0}, wait);
        if (got == CN_WAIT) return SCH_WAIT;
        uint64_t left = 0;
        if (got == CN_OK) got = race_left(rc, &left);
        if (got != CN_OK) {
            rc->broke = 1;
        } else if (left < rc->left) {
            rc->left = left;
            race_bump(rc, &rc->r_word);
        } else if (atomic_load_explicit(&rc->w_word, memory_order_acquire) != 0 &&
                   atomic_load_explicit(&rc->c_word, memory_order_acquire) == 0) {
            // A frame of the run is in the checkpoint's flush, which ends before the commit does.
            sch_wait_arm(wait, &rc->c_word, 0);
            return SCH_WAIT;
        } else {
            rc->broke = 2;
        }
    }
    atomic_store_explicit(&rc->r_done, true, memory_order_release);
    race_bump(rc, &rc->r_word);
    return SCH_DONE;
}

static enum sch_turn_result writer_turn(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct race *rc = state;
    struct ckpt *ckp = rc->tst->ckp;
    *status = CN_OK;
    uint32_t seen = atomic_load_explicit(&rc->r_word, memory_order_acquire);
    bool r_done = atomic_load_explicit(&rc->r_done, memory_order_acquire);
    memset(&rc->w_edit, 0, sizeof rc->w_edit);
    cn_status got = sch_edit_begin(ckp->deps.sch, &ckp->gate, wait);
    if (got == CN_WAIT) return SCH_WAIT;
    if (got == CN_OK) {
        got = sm_reserve_pages(ckp->sm, &rc->w_edit, 1 + bt_op_pages(&ckp->meta.tree, ckp->sm), SM_ORDINARY);
        if (got == CN_OK) {
            uint64_t page = sm_alloc(ckp->sm, &rc->w_edit, rc->p);
            rc->w_got = page == rc->p;
            if (!rc->w_got) sm_unalloc(ckp->sm, &rc->w_edit, page);
        }
        buf_frame *frame = nullptr;
        if (got == CN_OK && rc->w_got)
            got = buf_new(ckp->deps.buf, ckp->deps.db_slot, rc->p, FMT_PAGE_LEAF_SLOTTED, TR_TREE, &frame);
        if (frame != nullptr) {
            memset(buf_data(frame) + TR_MARK_AT, TR_MARK, TR_MARK_BYTES);
            rc->w_gen = buf_epoch(ckp->deps.buf, ckp->deps.db_slot);
            buf_unfix(ckp->deps.buf, frame, BUF_EXCLUSIVE);
        }
        sm_unreserve_pages(ckp->sm, &rc->w_edit);
        sch_edit_end(ckp->deps.sch, &ckp->gate);
    }
    if (got == CN_OK && !rc->w_got && !r_done) {
        sch_wait_arm(wait, &rc->r_word, seen);
        return SCH_WAIT;
    }
    if (got != CN_OK || !rc->w_got) rc->broke = 3;
    race_bump(rc, &rc->w_word);
    return SCH_DONE;
}

static enum sch_turn_result commit_turn2(void *state, struct sch_wait_desc *wait, cn_status *status)
{
    struct race *rc = state;
    *status = CN_OK;
    if (atomic_load_explicit(&rc->w_word, memory_order_acquire) == 0) {
        sch_wait_arm(wait, &rc->w_word, 0);
        return SCH_WAIT;
    }
    rc->c_status = CN_ERR_ARGUMENT;
    if (rc->w_got) rc->c_status = ckpt_commit(rc->tst->ckp, rc->txn, wait, &rc->info);
    if (rc->c_status == CN_WAIT) return SCH_WAIT;
    race_bump(rc, &rc->c_word);
    return SCH_DONE;
}

/* Worker: pages p and q are freed into their own rows, both of an epoch that the root holds. Or they are staged as
 * one-page runs of an unpublished owner, with dirty frames. */
static void race_free_body(void *arg, uint32_t, int *failed)
{
    struct race *rc = arg;
    struct ckpt *ckp = rc->tst->ckp;
    uint64_t pages[2];
    CN_CHECK(tr_begin(ckp, &tr_edit, 1) == CN_OK);
    for (uint32_t i = 0; i < 2; i++) pages[i] = sm_alloc(ckp->sm, &tr_edit, 0);
    CN_CHECK(tr_end(ckp, &tr_edit, CN_OK) == CN_OK);
    uint64_t gen = buf_epoch(ckp->deps.buf, ckp->deps.db_slot);
    for (uint32_t i = 0; i < 2; i++) {
        buf_frame *frame = nullptr;
        CN_CHECK(buf_new(ckp->deps.buf, ckp->deps.db_slot, pages[i], FMT_PAGE_LEAF_SLOTTED, TR_TREE, &frame) == CN_OK);
        memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, TR_STALE, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
        buf_unfix(ckp->deps.buf, frame, BUF_EXCLUSIVE);
    }
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(tr_begin(ckp, &tr_edit, 1) == CN_OK);
        sm_free(&tr_edit, pages[i], 1, gen);
        CN_CHECK(tr_end(ckp, &tr_edit, CN_OK) == CN_OK);
    }
    rc->p = pages[0];
}

static void race_stage_body(void *arg, uint32_t, int *failed)
{
    struct race *rc = arg;
    struct ckpt *ckp = rc->tst->ckp;
    struct sch_wait_desc wait = {0};
    uint64_t pages[2];
    rc->owner = txn_counter_next(ckpt_txn_mgr(ckp), FMT_SEQ_STAGING_OWNER);
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(bt_meta_stage_run(&ckp->meta, ckp->sm, &tr_edit, rc->owner, 0, 1, SM_ORDINARY, &wait, &pages[i]) ==
                 CN_OK);
        buf_frame *frame = nullptr;
        CN_CHECK(buf_new(ckp->deps.buf, ckp->deps.db_slot, pages[i], FMT_PAGE_LEAF_SLOTTED, TR_TREE, &frame) == CN_OK);
        memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, TR_STALE, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
        buf_unfix(ckp->deps.buf, frame, BUF_EXCLUSIVE);
    }
    // Reclaim takes the runs in page order.
    rc->p = pages[0] < pages[1] ? pages[0] : pages[1];
}

static void race_left_body(void *arg, uint32_t, int *failed)
{
    struct race *rc = arg;
    CN_CHECK(race_left(rc, &rc->left) == CN_OK && rc->left >= 2);
}

static bool race_marked(const uint8_t *page)
{
    for (uint32_t i = 0; i < TR_MARK_BYTES; i++)
        if (page[TR_MARK_AT + i] != TR_MARK) return false;
    return true;
}

/* Worker: page p as the file holds it under the published root. */
static void race_disk_body(void *arg, uint32_t, int *failed)
{
    struct race *rc = arg;
    struct ck_test *tst = rc->tst;
    uint8_t *page = tst->base.scratch;
    struct fmt_page_hdr hdr;
    CN_CHECK(buf_test_io(&tst->base, tst->file, OS_IO_READ, rc->p, page) == CN_OK);
    CN_CHECK(fmt_page_check(page, FMT_PAGE_SIZE, tr_seed(), &hdr, nullptr) == CN_OK);
    CN_CHECK(hdr.page_id == rc->p && hdr.write_gen == rc->w_gen && hdr.tree_id == TR_TREE && race_marked(page));
}

/* One order: k quiet switch points, then a switch to the v-th other runnable thread (none for v 0), then each thread
 * runs until it blocks. The trace hash when the parties are done tells whether the switch fell inside the race. */
static void race_run(struct ck_test *tst, bool reclaim, uint32_t k, uint8_t v, uint64_t *hash, int *failed)
{
    static uint8_t points[RACE_POINTS_MAX + 1];
    CN_CHECK(ck_start_n(tst, 93, "C:\\ck.db", 3) && ck_create(tst) && ck_recover(tst, 0) == CN_OK);
    struct race *rc = &race;
    memset(rc, 0, sizeof *rc);
    rc->tst = tst;
    rc->reclaim = reclaim;
    if (reclaim) {
        CN_CHECK(buf_test_run(&tst->base, 1, race_stage_body, rc));
    } else {
        CN_CHECK(buf_test_run(&tst->base, 1, race_free_body, rc) && ck_checkpoint(tst, CKPT_REASON_LOG) == CN_OK);
        rc->durable = tst->ckp->root.epoch;
    }
    CN_CHECK(buf_test_run(&tst->base, 1, race_left_body, rc));
    rc->txn = ck_txn_put(tst, 1, 20);
    CN_CHECK(rc->txn != nullptr && ckpt_pin_add(tst->ckp, 9, rc->txn) == CN_OK);
    memset(points, 0, k);
    points[k] = v;
    os_sim_schedule(points, k + 1);
    struct sch_owner *owner = nullptr;
    CN_CHECK(sch_owner_open(tst->base.sch, SCH_TICKETS_DEFAULT, nullptr, &owner) == CN_OK);
    sch_turn_fn *const turns[3] = {release_turn, writer_turn, commit_turn2};
    for (uint32_t i = 0; i < 3; i++) {
        struct sch_task *task = nullptr;
        CN_CHECK(sch_task_spawn(tst->base.sch, owner, SCH_CLASS_STATEMENT, turns[i], rc, &task) == CN_OK);
    }
    sch_owner_close(tst->base.sch, owner);
    *hash = os_sim_trace_hash();
    if (rc->c_status == CN_OK) {
        txn_end(rc->txn);
    } else if (rc->c_status == CN_COMMIT_UNKNOWN) {
        txn_abandon(rc->txn);
    } else {
        txn_rollback(rc->txn);
    }
    CN_CHECK(rc->broke == 0 && rc->c_status == CN_OK && rc->left == 0);
    // The writer's frame survived the release, and the root that the commit published holds its bytes at p.
    buf_frame *frame = buf_test_lookup(tst->base.pool, tst->slot, rc->p);
    CN_CHECK(frame != nullptr && atomic_load(&frame->write_gen) == rc->w_gen && race_marked(frame->data));
    CN_CHECK(tst->ckp->root.epoch >= rc->w_gen && ckpt_halted(tst->ckp) == CN_OK);
    CN_CHECK(buf_test_run(&tst->base, 1, race_disk_body, rc));
    ck_stop(tst);
}

/* The orders with one switch: at every stride-th point of the race, to either other thread, until switches stop
 * changing the run. Returns the number of orders run. */
static uint32_t race_all(struct ck_test *tst, bool reclaim, uint32_t stride, int *failed)
{
    uint64_t base = 0;
    uint32_t orders = 1;
    race_run(tst, reclaim, 0, 0, &base, failed);
    for (uint32_t k = 0, idle = 0; *failed == 0 && k < RACE_POINTS_MAX && idle < RACE_IDLE; k += stride) {
        bool moved = false;
        for (uint8_t v = 1; v <= 2 && *failed == 0; v++, orders++) {
            uint64_t hash = 0;
            race_run(tst, reclaim, k, v, &hash, failed);
            if (*failed) printf("  race %s: switch to thread %u at point %u\n", reclaim ? "reclaim" : "release", v, k);
            moved = moved || hash != base;
        }
        idle = moved ? 0 : idle + 1;
    }
    return orders;
}

CN_TEST(u_sm_release_drop_race)
{
    struct ck_test *tst = &ck_test;
    // Every point takes about a minute, too long for a repeat gate. The default is every 16th, and CN_RACE_FULL=1 runs
    // all.
    const char *full = getenv("CN_RACE_FULL");
    uint32_t stride = full != nullptr && full[0] == '1' ? 1 : 16;
    uint32_t released = race_all(tst, false, stride, failed);
    CN_CHECK(*failed == 0);
    uint32_t reclaimed = race_all(tst, true, stride, failed);
    CN_CHECK(*failed == 0);
    printf("  u_sm_release_drop_race: %u release orders, %u reclaim orders\n", released, reclaimed);
}
