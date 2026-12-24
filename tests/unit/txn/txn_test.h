/* Helpers for the txn tests, on the real OS and on os_sim: a manager over the bt fixture, a commit that stands in for
 * the leader of the checkpoint layer (status row, COMMITTING, publish), and installs run under their key guard. */
#ifndef CN_TXN_TEST_H
#define CN_TXN_TEST_H

#include "bt_test.h"
#include "txn_internal.h"

enum : uint32_t { TXN_TEST_KEY = 18, TXN_TEST_WORKERS = 4 };

/* The edit and cursor of the calling worker, for threaded tests. */
static _Thread_local uint32_t txn_test_worker;

struct txn_test {
    struct bt_test b;
    struct txn_env env;
    struct txn_mgr *mgr;
    _Atomic uint64_t fold_gen;
    uint64_t next_csn;
    struct sm_edit edit[TXN_TEST_WORKERS];
    bt_cursor cur[TXN_TEST_WORKERS];
    uint64_t seq_next[16];
};

static cn_status txn_test_seq_take(struct ckpt *ckpt, uint16_t seq, uint64_t, uint64_t n, struct sch_wait_desc *,
                                   uint64_t *first)
{
    struct txn_test *test = (struct txn_test *)(void *)ckpt;
    *first = test->seq_next[seq];
    test->seq_next[seq] += n;
    return CN_OK;
}

static inline struct txn_config txn_test_config(struct txn_test *test)
{
    return (struct txn_config){.env = &test->env,
                               .runtime = test->b.s.base.runtime,
                               .temp = test->b.temp,
                               .delta = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED},
                               .next_txn_id = 1,
                               .next_staging_owner = 1,
                               .batch_payload_max = FMT_BATCH_PAYLOAD_MAX};
}

/* A new database with an empty delta. A temp_max_bytes of 0 means the largest temp file. */
static inline cn_status txn_test_start_n(struct txn_test *test, uint32_t n_workers, uint64_t temp_max_bytes)
{
    struct bt_test *fix = &test->b;
    CN_TRY(sm_test_start(&fix->s, n_workers, 0));
    fix->temp = nullptr;
    fix->temp_file = (struct buf_test_file){0};
    fix->next_owner = 1;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_meta_init(&fix->meta, fix->s.sm, &empty, 0);
    CN_TRY(mem_account_open(fix->s.base.runtime, BT_TEST_SLABS, BT_TEST_SLABS, &fix->account));
    char path[CN_TEST_PATH];
#ifdef BUF_TEST_SIM
    snprintf(path, CN_TEST_PATH, "C:\\txn.tmp");
#else
    cn_test_cwd(path, sizeof path);
    size_t len = strlen(path);
    snprintf(path + len, CN_TEST_PATH - len, "/txn_%lu.tmp", cn_test_pid());
#endif
    CN_TRY(os_file_open(path, OS_READ | OS_WRITE | OS_TEMP | OS_DIRECT, &fix->temp_file.file, nullptr));
    CN_TRY(tmp_space_open(fix->s.base.runtime, fix->account, fix->s.base.sch, fix->s.base.pool, fix->temp_file.file,
                          temp_max_bytes, &fix->temp));
    fix->ctx = (struct run_ctx){.runtime = fix->s.base.runtime,
                                .account = fix->account,
                                .temp = fix->temp,
                                .pool = fix->s.base.pool,
                                .error = &fix->error};
    test->env = (struct txn_env){.pool = fix->s.base.pool,
                                 .sm = fix->s.sm,
                                 .sch = fix->s.base.sch,
                                 .gate = &fix->s.gate,
                                 .meta = &fix->meta,
                                 .fold_gen = &test->fold_gen,
                                 .ckpt = (struct ckpt *)(void *)test,
                                 .seq_take = txn_test_seq_take};
    for (uint32_t i = 0; i < 16; i++) test->seq_next[i] = 1;
    test->next_csn = 0;
    const struct txn_config config = txn_test_config(test);
    return txn_mgr_open(&config, &test->mgr);
}

static inline cn_status txn_test_start(struct txn_test *test, uint64_t temp_max_bytes)
{
    return txn_test_start_n(test, 1, temp_max_bytes);
}

static inline void txn_test_stop(struct txn_test *test)
{
    txn_mgr_close(test->mgr);
    test->mgr = nullptr;
    bt_test_stop(&test->b);
}

static inline cn_slice txn_test_key_in(uint8_t buf[TXN_TEST_KEY], uint16_t keyspace, uint64_t node)
{
    buf[0] = (uint8_t)(keyspace >> 8);
    buf[1] = (uint8_t)(keyspace & 0xFF);
    for (uint32_t i = 0; i < 8; i++) buf[2 + i] = 0;
    for (uint32_t i = 0; i < 8; i++) buf[10 + i] = (uint8_t)(node >> (56 - 8 * i));
    return (cn_slice){buf, TXN_TEST_KEY};
}

static inline cn_slice txn_test_key(uint8_t buf[TXN_TEST_KEY], uint64_t node)
{
    return txn_test_key_in(buf, FMT_KS_NODE, node);
}

/* Worker: a KS_STATUS row, as the commit leader writes it. */
static inline cn_status txn_test_status_row(struct txn_test *test, uint64_t id, uint64_t csn, uint64_t nonce,
                                            uint8_t flags)
{
    uint8_t key[TXN_STATUS_KEY_BYTES], val[FMT_STATUS_ROW_BYTES];
    txn_status_row(key, val, id, &(const struct fmt_status_row){.csn = csn, .nonce = nonce, .flags = flags});
    return bt_test_put(&test->b, &test->b.meta.tree, (cn_slice){key, sizeof key}, (cn_slice){val, sizeof val},
                       BT_PUT_UPSERT);
}

/* Worker: P1 to P6 of one transaction, without the log. The caller ends it. */
static inline cn_status txn_test_publish(struct txn_test *test, struct txn *txn)
{
    CN_TRY(txn_commit_prepare(txn));
    uint64_t csn = test->next_csn + 1;
    CN_TRY(txn_validate_final(txn, csn));
    if (txn_id(txn) != 0) CN_TRY(txn_test_status_row(test, txn_id(txn), csn, txn_nonce(txn), 0));
    test->next_csn = csn;
    txn_committing(txn, csn);
    txn_publish(test->mgr, &txn, 1);
    return CN_OK;
}

static inline cn_status txn_test_commit(struct txn_test *test, struct txn *txn)
{
    CN_TRY(txn_test_publish(test, txn));
    txn_end(txn);
    return CN_OK;
}

/* Writes every dirty page, then drops the frame of page, so that its next fix misses. */
static inline bool txn_test_evict(struct txn_test *test, fmt_pref page)
{
    buf_pool *pool = bt_test_pool(&test->b);
    bt_test_publish(&test->b);
    if (buf_flush_gen(pool, test->b.s.file.slot, buf_epoch(pool, test->b.s.file.slot) - 1) != CN_OK) return false;
    return buf_test_evicts(pool, test->b.s.file.slot, page.page_id);
}

/* Worker: one install under its guard, with the redo record first. Retries after a miss. */
static inline cn_status txn_test_install(struct txn_test *test, struct txn *txn, cn_slice key, cn_slice value,
                                         uint32_t flags)
{
    uint8_t type = (flags & BT_PUT_ADD) != 0             ? FMT_REC_ADD
                   : value.ptr[0] == FMT_DELTA_TOMBSTONE ? FMT_REC_DEL
                                                         : FMT_REC_PUT;
    int64_t delta = 0;
    if (type == FMT_REC_ADD) memcpy(&delta, value.ptr + 1, sizeof delta);
    cn_slice redo_value = type == FMT_REC_PUT ? (cn_slice){value.ptr + 1, value.len - 1} : (cn_slice){0};
    if (type == FMT_REC_PUT && redo_value.len == 0) redo_value = (cn_slice){value.ptr, 1};
    CN_TRY(txn_redo_append(txn, type, key, redo_value, false, delta));
    for (;;) {
        // The edit and its reservation come first: both may read, and nothing may wait under a guard.
        bool guarded = (flags & BT_PUT_ADD) == 0;
        struct sm_edit *edit = &test->edit[txn_test_worker];
        CN_TRY(bt_test_begin(&test->b, edit, &test->mgr->delta, 1));
        if (guarded) txn_key_guard(test->mgr, key);
        cn_status status = txn_install(txn, edit, &test->cur[txn_test_worker], key, value, flags);
        if (guarded) txn_key_unguard(test->mgr, key);
        status = bt_test_end(&test->b, edit, status);
        if (status != CN_MISS) return status;
        CN_TRY(txn_miss_wait(txn, &test->cur[txn_test_worker]));
    }
}

/* A writing statement with one install. */
static inline cn_status txn_test_write(struct txn_test *test, struct txn *txn, uint64_t node, uint8_t fill)
{
    uint32_t stmt_no;
    uint8_t key[TXN_TEST_KEY], val[2] = {FMT_DELTA_VALUE, fill};
    CN_TRY(txn_stmt_begin(txn, true, &stmt_no));
    return txn_stmt_end(txn, txn_test_install(test, txn, txn_test_key(key, node), (cn_slice){val, 2}, 0));
}

/* The newest version of node visible to txn, given as its fill byte, or -1 when none is. */
static inline int txn_test_read(struct txn_test *test, struct txn *txn, uint64_t node)
{
    uint8_t key[TXN_TEST_KEY];
    cn_slice prefix = txn_test_key(key, node);
    struct view *view = txn_view(txn);
    int found = -1;
    bt_cursor *cur = &test->cur[txn_test_worker];
    cn_status status = bt_group_first(cur, bt_test_pool(&test->b), test->b.s.sm, view->delta, prefix);
    for (; status == CN_OK || status == CN_MISS; status = bt_group_next(cur, prefix)) {
        if (status == CN_MISS) {
            if (bt_miss_wait(cur) != CN_OK) return -2;
            status = bt_group_first(cur, bt_test_pool(&test->b), test->b.s.sm, view->delta, prefix);
            if (status != CN_OK) break;
        }
        cn_slice entry_key, val;
        bool lob = false;
        if (bt_entry(cur, &entry_key, &val, &lob) != CN_OK) return -2;
        uint64_t writer;
        uint32_t stmt;
        txn_suffix_read(entry_key.ptr + entry_key.len - FMT_VERSION_SUFFIX_BYTES, &writer, &stmt);
        bool visible = false;
        uint64_t csn = 0;
        if (txn_version_visible(txn, writer, stmt, false, &visible, &csn) != CN_OK) return -2;
        if (visible) {
            found = val.ptr[0] == FMT_DELTA_VALUE && val.len > 1 ? val.ptr[1] : -1;
            break;
        }
    }
    bt_cursor_close(cur);
    return status == CN_OK || status == CN_EOF ? found : -2;
}

#endif
