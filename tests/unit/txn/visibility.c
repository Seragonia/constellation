/* Snapshots, status lookups, visibility, installs and group checks over a real delta tree. */
#include "txn_test.h"

static struct txn_test vis_test;

static struct txn *begin(struct txn_test *test, uint32_t flags)
{
    struct txn *txn = nullptr;
    return txn_begin(test->mgr, flags, nullptr, 1, &txn) == CN_OK ? txn : nullptr;
}

static void visibility_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *writer = begin(test, 0), *early = begin(test, TXN_READ_ONLY);
    CN_CHECK(writer != nullptr && early != nullptr);
    CN_CHECK(txn_test_write(test, writer, 1, 11) == CN_OK);
    // Rule 1: the writer sees its own statements, and nobody else sees an active writer.
    CN_CHECK(txn_test_read(test, writer, 1) == 11 && txn_test_read(test, early, 1) == -1);
    struct txn_status outcome;
    CN_CHECK(txn_status_get(early, txn_id(writer), false, &outcome) == CN_OK && outcome.state == TXN_ACTIVE);
    CN_CHECK(txn_visible(writer, txn_id(writer), 1, &outcome) && !txn_visible(writer, txn_id(writer), 2, &outcome));
    uint64_t wid = txn_id(writer);
    CN_CHECK(txn_test_commit(test, writer) == CN_OK);
    // Rule 2: a version committed after the snapshot of the reader stays invisible, and a later snapshot sees it.
    struct txn *late = begin(test, TXN_READ_ONLY);
    CN_CHECK(late != nullptr);
    CN_CHECK(txn_test_read(test, early, 1) == -1 && txn_test_read(test, late, 1) == 11);
    CN_CHECK(txn_status_get(late, wid, false, &outcome) == CN_OK && outcome.state == TXN_COMMITTED && outcome.csn == 1);
    // With the cache evicted, the status row answers, and an id found nowhere is aborted.
    for (uint32_t i = 0; i < test->mgr->cache.n_slabs; i++) memset(test->mgr->cache.slabs[i], 0, MEM_SLAB_BYTES);
    CN_CHECK(txn_test_read(test, late, 1) == 11);
    CN_CHECK(txn_status_get(late, 999, false, &outcome) == CN_OK && outcome.state == TXN_ABORTED);
    // OUTCOME_ONLY reads as aborted.
    CN_CHECK(txn_test_status_row(test, 777, 1, 5, FMT_STATUS_OUTCOME_ONLY) == CN_OK);
    CN_CHECK(txn_status_get(late, 777, false, &outcome) == CN_OK && outcome.state == TXN_ABORTED && outcome.csn == 1 &&
             !txn_visible(late, 777, 1, &outcome));
    // row with csn 0: damage, never status.
    CN_CHECK(txn_test_status_row(test, 778, 0, 5, 0) == CN_OK);
    CN_CHECK(txn_status_get(late, 778, false, &outcome) == CN_ERR_CORRUPT_PAGE);
    // Publication moves the outcome to the status cache, which answers before any row exists.
    struct txn *cached = begin(test, 0);
    CN_CHECK(cached != nullptr && txn_test_write(test, cached, 3, 33) == CN_OK && txn_commit_prepare(cached) == CN_OK);
    uint64_t cached_id = txn_id(cached), cached_csn = ++test->next_csn;
    txn_committing(cached, cached_csn);
    txn_publish(test->mgr, &cached, 1);
    txn_end(cached);
    CN_CHECK(txn_status_get(late, cached_id, false, &outcome) == CN_OK && outcome.state == TXN_COMMITTED &&
             outcome.csn == cached_csn);
    // A frozen view keeps its meta, so a commit after the freeze is not in its status rows.
    sch_gate_freeze(&test->b.s.gate);
    buf_epoch_advance(bt_test_pool(&test->b), test->b.s.file.slot);
    txn_view_publish(test->mgr, buf_epoch(bt_test_pool(&test->b), test->b.s.file.slot));
    sch_gate_release(&test->b.s.gate);
    CN_CHECK(txn_view(late)->frozen && txn_view(late)->delta == &txn_view(late)->delta_copy);
    struct txn *writer2 = begin(test, 0);
    CN_CHECK(writer2 != nullptr && txn_test_write(test, writer2, 2, 22) == CN_OK);
    uint64_t w2id = txn_id(writer2);
    CN_CHECK(txn_test_commit(test, writer2) == CN_OK);
    for (uint32_t i = 0; i < test->mgr->cache.n_slabs; i++) memset(test->mgr->cache.slabs[i], 0, MEM_SLAB_BYTES);
    CN_CHECK(txn_status_get(late, w2id, false, &outcome) == CN_OK && outcome.state == TXN_ABORTED);
    CN_CHECK(txn_test_read(test, late, 2) == -1 && txn_test_read(test, late, 1) == 11);
    struct txn *now = begin(test, 0);
    CN_CHECK(now != nullptr && txn_test_read(test, now, 2) == 22);
    uint64_t epochs[4];
    CN_CHECK(txn_view_epochs(test->mgr, epochs, 4) == 1);
    txn_rollback(now);
    txn_rollback(early);
    txn_rollback(late);
    CN_CHECK(txn_view_epochs(test->mgr, epochs, 4) == 0);
}

CN_TEST(u_txn_visibility)
{
    struct txn_test *test = &vis_test;
    uint8_t key[TXN_STATUS_KEY_BYTES], suffix[FMT_VERSION_SUFFIX_BYTES];
    const uint8_t want_key[] = {FMT_KS_STATUS >> 8, FMT_KS_STATUS & 0xFF, 1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t want_suffix[] = {0xFE, 0xFD, 0xFC, 0xFB, 0xFA, 0xF9, 0xF8, 0xF7, 0xFF, 0xFF, 0xFF, 0xFC};
    txn_status_key(key, 0x0102030405060708);
    txn_suffix(suffix, 0x0102030405060708, 3);
    CN_CHECK(memcmp(key, want_key, sizeof key) == 0 && memcmp(suffix, want_suffix, sizeof suffix) == 0);
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, visibility_body, test));
    txn_test_stop(test);
}

/* Aborted versions fill the first leaf of the key and hide a committed newer version on the next leaf. */
static void spans_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    uint8_t key[TXN_TEST_KEY], big[900];
    cn_slice key_slice = txn_test_key(key, 5);
    struct txn *old = begin(test, 0), *third = begin(test, 0);
    CN_CHECK(old != nullptr && third != nullptr && txn_test_write(test, third, 5, 1) == CN_OK);
    uint64_t cid = txn_id(third);
    CN_CHECK(txn_test_commit(test, third) == CN_OK);
    memset(big, 0x5A, sizeof big);
    big[0] = FMT_DELTA_VALUE;
    for (uint32_t i = 0; i < 12; i++) {
        struct txn *first = begin(test, 0);
        uint32_t stmt_no;
        CN_CHECK(first != nullptr && txn_stmt_begin(first, true, &stmt_no) == CN_OK);
        CN_CHECK(txn_test_install(test, first, key_slice, (cn_slice){big, sizeof big}, 0) == CN_OK);
        txn_rollback(first);
    }
    CN_CHECK(test->mgr->delta.ref.height >= 2);
    // The old snapshot writes: the walk skips every aborted version and meets the committed one.
    CN_CHECK(txn_test_write(test, old, 5, 9) == CN_ERR_CONFLICT);
    uint16_t keyspace;
    uint64_t other;
    txn_conflict(old, &keyspace, &other);
    CN_CHECK(keyspace == FMT_KS_NODE && other == cid);
    // same through group check on prefix.
    struct txn *old2 = begin(test, 0);
    txn_rollback(old);
    CN_CHECK(old2 != nullptr);
    struct txn_group_pos pos = {0};
    txn_key_guard(test->mgr, key_slice);
    cn_status status = txn_group_check(old2, &test->cur[0], key_slice, TXN_CHECK_OTHERS, &pos);
    txn_key_unguard(test->mgr, key_slice);
    CN_CHECK(status == CN_OK);
    // TXN_CHECK_EMPTY: the committed version is live for a snapshot that sees it.
    pos = (struct txn_group_pos){0};
    txn_key_guard(test->mgr, key_slice);
    status = txn_group_check(old2, &test->cur[0], key_slice, TXN_CHECK_EMPTY, &pos);
    txn_key_unguard(test->mgr, key_slice);
    CN_CHECK(status == CN_ERR_CONSTRAINT);
    // A resumed check starts after pos, so a version of an active writer before it is not met again.
    struct txn *active = begin(test, 0);
    CN_CHECK(active != nullptr && txn_test_write(test, active, 4, 1) == CN_OK);
    uint8_t graph_prefix[10];
    memcpy(graph_prefix, key, sizeof graph_prefix);
    cn_slice prefix = {graph_prefix, sizeof graph_prefix};
    pos = (struct txn_group_pos){.started = true, .decided = true, .last_len = TXN_TEST_KEY + FMT_VERSION_SUFFIX_BYTES};
    txn_test_key(pos.last, 4);
    txn_suffix(pos.last + TXN_TEST_KEY, txn_id(active), 1);
    txn_key_guard(test->mgr, prefix);
    status = txn_group_check(old2, &test->cur[0], prefix, TXN_CHECK_OTHERS, &pos);
    txn_key_unguard(test->mgr, prefix);
    CN_CHECK(status == CN_OK);
    pos = (struct txn_group_pos){0};
    txn_key_guard(test->mgr, prefix);
    status = txn_group_check(old2, &test->cur[0], prefix, TXN_CHECK_OTHERS, &pos);
    txn_key_unguard(test->mgr, prefix);
    CN_CHECK(status == CN_ERR_CONFLICT);
    txn_rollback(active);
    txn_rollback(old2);
}

CN_TEST(u_txn_group_spans_leaves)
{
    struct txn_test *test = &vis_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, spans_body, test));
    txn_test_stop(test);
}

/* A replayed image version under its original id and its twin under a fresh id. */
static void outcome_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    uint8_t key[TXN_TEST_KEY], full[TXN_TEST_KEY + FMT_VERSION_SUFFIX_BYTES];
    cn_slice key_slice = txn_test_key(key, 7);
    memcpy(full, key, TXN_TEST_KEY);
    const uint8_t image[2] = {FMT_DELTA_VALUE, 1}, twin[2] = {FMT_DELTA_VALUE, 2};
    // The image id is above that of the twin, so its entry sorts first, as after a replay that reused ids.
    txn_suffix(full + TXN_TEST_KEY, 50, 1);
    CN_CHECK(bt_test_put(&test->b, &test->mgr->delta, (cn_slice){full, sizeof full}, (cn_slice){image, 2}, 0) == CN_OK);
    txn_suffix(full + TXN_TEST_KEY, 40, 0);
    CN_CHECK(bt_test_put(&test->b, &test->mgr->delta, (cn_slice){full, sizeof full}, (cn_slice){twin, 2}, 0) == CN_OK);
    CN_CHECK(txn_test_status_row(test, 50, 1, 9, FMT_STATUS_OUTCOME_ONLY) == CN_OK);
    CN_CHECK(txn_test_status_row(test, 40, 1, 0, 0) == CN_OK);
    test->next_csn = 1;
    atomic_store(&test->mgr->published_csn, 1);
    atomic_store(&test->mgr->next_txn_id, 100);
    struct txn *reader = begin(test, TXN_READ_ONLY), *writer = begin(test, 0);
    CN_CHECK(reader != nullptr && writer != nullptr);
    CN_CHECK(txn_test_read(test, reader, 7) == 2);
    // A later writer has no conflict with the image, by install or by group check.
    struct txn_group_pos pos = {0};
    uint32_t stmt_no;
    CN_CHECK(txn_stmt_begin(writer, true, &stmt_no) == CN_OK);
    txn_key_guard(test->mgr, key_slice);
    cn_status status = txn_group_check(writer, &test->cur[0], key_slice, TXN_CHECK_OTHERS, &pos);
    txn_key_unguard(test->mgr, key_slice);
    CN_CHECK(status == CN_OK);
    CN_CHECK(txn_stmt_end(writer, txn_test_install(test, writer, key_slice, (cn_slice){twin, 2}, 0)) == CN_OK);
    txn_rollback(writer);
    txn_rollback(reader);
}

CN_TEST(u_txn_outcome_only_aborted)
{
    struct txn_test *test = &vis_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, outcome_body, test));
    txn_test_stop(test);
}

/* Same-key rules: an active writer, the own entry replaced in place, and a MERGE_SUM key that never conflicts. */
static uint32_t cleared;

static void count_clear(void *, void *)
{
    cleared++;
}

static void install_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *first = begin(test, 0), *second = begin(test, 0);
    CN_CHECK(first != nullptr && second != nullptr);
    CN_CHECK(txn_test_write(test, first, 3, 1) == CN_OK);
    CN_CHECK(txn_test_write(test, second, 3, 2) == CN_ERR_CONFLICT);
    // The second wrote, so its failed statement made it abort-only.
    uint32_t stmt_no;
    CN_CHECK(txn_stmt_begin(second, false, &stmt_no) == CN_ERR_TXN_ABORTED);
    // store's statement state is cleared at the end of the statement and at a rollback.
    cleared = 0;
    test->env.stmt_clear = count_clear;
    *txn_stmt_state(second) = &cleared;
    txn_rollback(second);
    CN_CHECK(cleared == 1);
    CN_CHECK(txn_stmt_begin(first, false, &stmt_no) == CN_OK && *txn_stmt_state(first) == nullptr);
    *txn_stmt_state(first) = &cleared;
    CN_CHECK(txn_stmt_end(first, CN_OK) == CN_OK && cleared == 2 && *txn_stmt_state(first) == nullptr);
    test->env.stmt_clear = nullptr;
    // Two installs of one statement: one entry, with the last value.
    uint8_t key[TXN_TEST_KEY], val1[2] = {0, 5}, val2[2] = {0, 6};
    cn_slice key_slice = txn_test_key(key, 4);
    CN_CHECK(txn_stmt_begin(first, true, &stmt_no) == CN_OK);
    CN_CHECK(txn_test_install(test, first, key_slice, (cn_slice){val1, 2}, 0) == CN_OK);
    CN_CHECK(txn_test_install(test, first, key_slice, (cn_slice){val2, 2}, 0) == CN_OK);
    CN_CHECK(txn_stmt_end(first, CN_OK) == CN_OK);
    CN_CHECK(txn_test_read(test, first, 4) == 6);
    // A failed read-only statement leaves the transaction usable.
    CN_CHECK(txn_stmt_begin(first, false, &stmt_no) == CN_OK && txn_stmt_end(first, CN_ERR_TYPE) == CN_ERR_TYPE);
    CN_CHECK(txn_stmt_begin(first, false, &stmt_no) == CN_OK && txn_stmt_end(first, CN_OK) == CN_OK);
    // A deleting statement: its tombstone hides the key from the writer.
    uint8_t tomb[1] = {FMT_DELTA_TOMBSTONE};
    CN_CHECK(txn_stmt_begin(first, true, &stmt_no) == CN_OK);
    CN_CHECK(txn_stmt_end(first, txn_test_install(test, first, key_slice, (cn_slice){tomb, 1}, 0)) == CN_OK);
    CN_CHECK(txn_test_read(test, first, 4) == -1);
    // MERGE_SUM: two transactions add to one counter without a guard or a conflict.
    struct txn *third = begin(test, 0);
    CN_CHECK(third != nullptr);
    uint8_t add[9] = {FMT_DELTA_INCREMENT, 3};
    key_slice = txn_test_key_in(key, FMT_KS_STATDELTA, 9);
    CN_CHECK(txn_stmt_begin(first, true, &stmt_no) == CN_OK &&
             txn_test_install(test, first, key_slice, (cn_slice){add, 9}, BT_PUT_ADD) == CN_OK);
    CN_CHECK(txn_stmt_begin(third, true, &stmt_no) == CN_OK &&
             txn_test_install(test, third, key_slice, (cn_slice){add, 9}, BT_PUT_ADD) == CN_OK);
    CN_CHECK(txn_test_commit(test, first) == CN_OK && txn_test_commit(test, third) == CN_OK);
}

/* The next key after two absent groups is still checked, even if it is the last key of the batch. */
static void install_gap_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *first = begin(test, 0), *second = begin(test, 0);
    CN_CHECK(first && second && txn_test_write(test, first, 4, 1) == CN_OK);
    uint64_t dead;
    CN_CHECK(txn_guard_solo(first, &dead));
    txn_unguard_solo(test->mgr);
    uint32_t stmt, done = 0, guards[4];
    CN_CHECK(txn_stmt_begin(second, true, &stmt) == CN_OK);
    uint8_t keys[4][TXN_TEST_KEY + FMT_VERSION_SUFFIX_BYTES], value[2] = {FMT_DELTA_VALUE, 2};
    struct bt_update items[4];
    for (uint32_t i = 0; i < 4; i++) {
        cn_slice key = txn_test_key(keys[i], i + 1);
        CN_CHECK(txn_redo_append(second, FMT_REC_PUT, key, (cn_slice){value + 1, 1}, false, 0) == CN_OK);
        txn_suffix(keys[i] + key.len, txn_id(second), stmt);
        items[i] = (struct bt_update){{keys[i], sizeof keys[i]}, {value, 2}};
        uint32_t guard = txn_guard_index(test->mgr, key), j = i;
        while (j && guards[j - 1] > guard) {
            guards[j] = guards[j - 1];
            j--;
        }
        guards[j] = guard;
    }
    struct sm_edit *edit = &test->edit[txn_test_worker];
    CN_CHECK(bt_test_begin(&test->b, edit, &test->mgr->delta, 1) == CN_OK);
    txn_key_guard_n(test->mgr, guards, 4);
    cn_status status = txn_install_leaf(second, edit, &test->cur[txn_test_worker], items, 4, &done);
    txn_key_unguard_n(test->mgr, guards, 4);
    CN_CHECK(bt_test_end(&test->b, edit, status) == CN_ERR_CONFLICT && done == 0);
    CN_CHECK(txn_stmt_end(second, status) == CN_ERR_CONFLICT);
    CN_CHECK(!txn_guard_solo(first, &dead));
    uint64_t aborted = txn_id(second);
    txn_rollback(second);
    CN_CHECK(atomic_load(&test->mgr->last_abort) == aborted);
    CN_CHECK(txn_guard_solo(first, &dead));
    CN_CHECK(dead == aborted);
    txn_unguard_solo(test->mgr);
    txn_rollback(first);
}

CN_TEST(u_txn_install_rules)
{
    struct txn_test *test = &vis_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, install_body, test));
    CN_CHECK(buf_test_run(&test->b.s.base, 1, install_gap_body, test));
    txn_test_stop(test);
}

/* The id index through inserts and removals in random orders: every id still in it is found, and no removed one is. */
CN_TEST(u_txn_id_index)
{
    struct txn_test *test = &vis_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    struct txn_mgr *mgr = test->mgr;
    static struct txn heads[64];
    static struct txn_rw parts[64];
    uint32_t count = mgr->index_slots / 2 < 64 ? mgr->index_slots / 2 : 64;
    uint64_t rng = 7;
    bool right = true;
    os_mutex_lock(&mgr->mutex);
    for (uint32_t round = 0; round < 200 && right; round++) {
        bool inside[64];
        for (uint32_t i = 0; i < count; i++) {
            rng = rng * 6364136223846793005ull + 1442695040888963407ull;
            // Small ids crowd a few home slots, so removals shift long runs.
            parts[i] = (struct txn_rw){.id = 1 + (rng >> 33) % 4096};
            for (uint32_t j = 0; j < i; j++)
                if (parts[j].id == parts[i].id) parts[i].id += 4096ull * (i + 1);
            heads[i] = (struct txn){.rw = &parts[i]};
            txn_index_insert(mgr, &heads[i]);
            inside[i] = true;
        }
        for (uint32_t left = count; left > 0 && right; left--) {
            rng = rng * 6364136223846793005ull + 1442695040888963407ull;
            uint32_t pick = (uint32_t)((rng >> 33) % left);
            for (uint32_t i = 0; i < count; i++)
                if (inside[i] && pick-- == 0) {
                    txn_index_remove(mgr, parts[i].id);
                    inside[i] = false;
                    break;
                }
            for (uint32_t i = 0; i < count; i++)
                right = right && txn_index_find(mgr, parts[i].id) == (inside[i] ? &heads[i] : nullptr);
        }
    }
    os_mutex_unlock(&mgr->mutex);
    CN_CHECK(right);
    txn_test_stop(test);
}
