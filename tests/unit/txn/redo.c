/* redo list, failed statements cleanup, serializable ranges, a build that settles, and system transaction. */
#include "txn_test.h"

static struct txn_test redo_test;
static uint8_t big[60000];

static struct txn *begin(struct txn_test *test, uint32_t flags)
{
    struct txn *txn = nullptr;
    return txn_begin(test->mgr, flags, nullptr, 1, &txn) == CN_OK ? txn : nullptr;
}

static uint64_t extents_used(struct txn_test *test)
{
    struct tmp_stats stats;
    tmp_space_stats(test->b.temp, &stats);
    return stats.extents_used;
}

static void list_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static struct lob_writer lob;
    uint8_t key1[TXN_TEST_KEY], key2[TXN_TEST_KEY], key3[TXN_TEST_KEY], key4[TXN_TEST_KEY],
        val[3] = {FMT_TAG_BYTES, 'a', 'b'};
    for (uint32_t i = 0; i < 5000; i++) big[i] = (uint8_t)(i * 7);
    const struct lob_target target = {.ctx = &test->b.ctx};
    lob_loc loc;
    CN_CHECK(lob_write_begin(&lob, &target, FMT_TAG_BYTES) == CN_OK && lob_write(&lob, (cn_slice){big, 5000}) == CN_OK);
    CN_CHECK(lob_write_end(&lob, &loc) == CN_OK);
    struct txn *txn = begin(test, 0);
    uint32_t stmt_no;
    uint64_t first;
    CN_CHECK(txn != nullptr && txn_stmt_begin(txn, true, &stmt_no) == CN_OK);
    CN_CHECK(txn_redo_append(txn, FMT_REC_PUT, txn_test_key(key1, 1), (cn_slice){val, 3}, false, 0) == CN_OK);
    CN_CHECK(txn_redo_append(txn, FMT_REC_DEL, txn_test_key(key2, 2), (cn_slice){0}, false, 0) == CN_OK);
    CN_CHECK(txn_redo_append(txn, FMT_REC_ADD, txn_test_key(key3, 3), (cn_slice){0}, false, -5) == CN_OK);
    // The second take of (NODE, 7) logs nothing, but another graph does.
    CN_CHECK(txn_seq_take(txn, FMT_SEQ_NODE, 7, 3, nullptr, &first) == CN_OK && first == 1);
    CN_CHECK(txn_seq_take(txn, FMT_SEQ_NODE, 7, 2, nullptr, &first) == CN_OK && first == 4);
    CN_CHECK(txn_seq_take(txn, FMT_SEQ_NODE, 8, 1, nullptr, &first) == CN_OK && first == 6);
    CN_CHECK(txn_redo_append(txn, FMT_REC_PUT, txn_test_key(key4, 4), (cn_slice){(const uint8_t *)&loc, sizeof loc},
                             true, 0) == CN_OK);
    CN_CHECK(txn_stmt_end(txn, CN_OK) == CN_OK && txn_commit_prepare(txn) == CN_OK);
    struct txn_redo_iter iter;
    struct txn_redo_rec rec;
    uint8_t got[1024];
    uint32_t n = 0;
    CN_CHECK(!txn->rw->redo.completed && txn->rw->redo.tail.ptr != nullptr);
    CN_CHECK(txn_redo_iter_open(txn, &iter) == CN_OK);
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_OK && rec.op == FMT_REC_PUT && rec.val_len == 3 &&
             rec.key.len == TXN_TEST_KEY && memcmp(rec.key.ptr, key1, TXN_TEST_KEY) == 0);
    CN_CHECK(txn_redo_iter_value(&iter, got, 2, &n) == CN_OK && n == 2 && memcmp(got, val, 2) == 0);
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_OK && rec.op == FMT_REC_DEL && rec.val_len == 0 &&
             memcmp(rec.key.ptr, key2, TXN_TEST_KEY) == 0);
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_OK && rec.op == FMT_REC_ADD && rec.delta == -5);
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_OK && rec.op == FMT_REC_SEQ && rec.seq == FMT_SEQ_NODE &&
             rec.graph == 7 && rec.key.len == 0);
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_OK && rec.op == FMT_REC_SEQ && rec.graph == 8);
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_OK && rec.op == FMT_REC_PUT && rec.is_lob && rec.val_len == 5001);
    CN_CHECK(txn_redo_iter_value(&iter, got, 1, &n) == CN_OK && n == 1 && got[0] == FMT_TAG_BYTES);
    for (uint32_t off = 0; off < 5000; off += n) {
        CN_CHECK(txn_redo_iter_value(&iter, got, sizeof got, &n) == CN_OK && n != 0);
        CN_CHECK(memcmp(got, big + off, n) == 0);
    }
    CN_CHECK(txn_redo_iter_next(&iter, &rec) == CN_EOF);
    txn_redo_iter_close(&iter);
    CN_CHECK(txn_log_bytes(txn) ==
             FMT_TXN_BEGIN_BYTES + FMT_TXN_COMMIT_BYTES + fmt_log_record_size(FMT_REC_PUT, TXN_TEST_KEY, 3) +
                 fmt_log_record_size(FMT_REC_DEL, TXN_TEST_KEY, 0) + fmt_log_record_size(FMT_REC_ADD, TXN_TEST_KEY, 0) +
                 2 * fmt_log_record_size(FMT_REC_SEQ, 0, 0) + fmt_log_record_size(FMT_REC_PUT, TXN_TEST_KEY, 5001));
    lob_drop_temp(&test->b.ctx, &loc);
    // A sequence that no record can name is refused before any value is taken. A malformed append fails the
    // transaction.
    struct txn *other = begin(test, 0);
    CN_CHECK(other != nullptr && txn_stmt_begin(other, true, &stmt_no) == CN_OK);
    CN_CHECK(txn_seq_take(other, FMT_SEQ_STAGING_OWNER + 1, 7, 1, nullptr, &first) == CN_ERR_ARGUMENT);
    CN_CHECK(txn_seq_take(other, FMT_SEQ_NODE, 9, 1, nullptr, &first) == CN_OK && first == 7);
    CN_CHECK(txn_redo_append(other, FMT_REC_PUT, txn_test_key(key1, 1), (cn_slice){val, 3}, true, 0) ==
             CN_ERR_ARGUMENT);
    CN_CHECK(txn_stmt_end(other, CN_OK) == CN_OK && txn_stmt_begin(other, true, &stmt_no) == CN_ERR_TXN_ABORTED);
    txn_rollback(other);
    other = begin(test, 0);
    CN_CHECK(other != nullptr && txn_stmt_begin(other, true, &stmt_no) == CN_OK);
    CN_CHECK(txn_redo_append(other, FMT_REC_DEL, txn_test_key(key1, 1), (cn_slice){val, 3}, false, 0) ==
             CN_ERR_ARGUMENT);
    CN_CHECK(txn_stmt_end(other, CN_ERR_ARGUMENT) == CN_ERR_ARGUMENT &&
             txn_stmt_begin(other, false, &stmt_no) == CN_ERR_TXN_ABORTED);
    txn_rollback(other);
    const cn_slice bad_keys[2] = {txn_test_key(key1, 1), {key1, 1}}, bad_values[2] = {{val, 0}, {val, 3}};
    for (uint32_t i = 0; i < 2; i++) {
        other = begin(test, 0);
        CN_CHECK(other != nullptr && txn_stmt_begin(other, true, &stmt_no) == CN_OK);
        CN_CHECK(txn_redo_append(other, FMT_REC_PUT, bad_keys[i], bad_values[i], false, 0) == CN_ERR_ARGUMENT);
        txn_rollback(other);
    }
    // A record that ends one byte past the batch limit drops the list, and one that ends on it keeps it.
    uint64_t limit = test->mgr->batch_payload_max,
             size = FMT_TXN_BEGIN_BYTES + FMT_TXN_COMMIT_BYTES + fmt_log_record_size(FMT_REC_PUT, TXN_TEST_KEY, 3);
    for (uint64_t over = 0; over < 2; over++) {
        test->mgr->batch_payload_max = size - over;
        other = begin(test, 0);
        CN_CHECK(other != nullptr && txn_stmt_begin(other, true, &stmt_no) == CN_OK);
        CN_CHECK(txn_redo_append(other, FMT_REC_PUT, txn_test_key(key1, 1), (cn_slice){val, 3}, false, 0) == CN_OK);
        CN_CHECK(txn_stmt_end(other, CN_OK) == CN_OK);
        CN_CHECK(txn_redo_iter_open(other, &iter) == (over != 0 ? CN_ERR_ARGUMENT : CN_OK));
        if (over == 0) txn_redo_iter_close(&iter);
        txn_rollback(other);
    }
    test->mgr->batch_payload_max = limit;
    other = begin(test, 0);
    CN_CHECK(other && txn_stmt_begin(other, true, &stmt_no) == CN_OK);
    CN_CHECK(txn_redo_append(other, FMT_REC_DEL, txn_test_key(key1, 1), (cn_slice){0}, false, 0) == CN_OK);
    txn_checkpoint_only(other);
    CN_CHECK(txn_seq_take(other, FMT_SEQ_NODE, 9, 1, nullptr, &first) == CN_OK);
    CN_CHECK(txn_log_bytes(other) > limit && !other->rw->redo_open && other->rw->redo_dropped);
    txn_rollback(other);
    txn_rollback(txn);
}

CN_TEST(u_txn_redo_list)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    uint64_t start = extents_used(test);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, list_body, test));
    CN_CHECK(extents_used(test) == start);
    txn_test_stop(test);
}

static cn_status put_big(struct txn *txn, uint64_t node)
{
    uint8_t key[TXN_TEST_KEY];
    big[0] = FMT_TAG_BYTES;
    return txn_redo_append(txn, FMT_REC_PUT, txn_test_key(key, node), (cn_slice){big, sizeof big}, false, 0);
}

static void cleanup_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    uint64_t start = extents_used(test);
    uint32_t stmt_no;
    // An install succeeds, then the temp file fills and the next append fails.
    struct txn *txn = begin(test, 0), *reader = nullptr;
    CN_CHECK(txn != nullptr && txn_test_write(test, txn, 1, 1) == CN_OK);
    struct tmp_stream filler;
    CN_CHECK(tmp_stream_create(&test->b.ctx, TMP_FORWARD, &filler) == CN_OK);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < 1000 && status == CN_OK; i++)
        status = tmp_stream_append(&filler, (cn_slice){big, sizeof big});
    CN_CHECK(status == CN_ERR_TEMP_FULL);
    CN_CHECK(txn_stmt_begin(txn, true, &stmt_no) == CN_OK);
    status = CN_OK;
    for (uint32_t i = 0; i < 100 && status == CN_OK; i++) status = put_big(txn, 2);
    CN_CHECK(txn_stmt_end(txn, status) == CN_ERR_TEMP_FULL);
    CN_CHECK(txn_stmt_begin(txn, false, &stmt_no) == CN_ERR_TXN_ABORTED &&
             txn_commit_prepare(txn) == CN_ERR_TXN_ABORTED);
    tmp_stream_drop(&filler);
    reader = begin(test, TXN_READ_ONLY);
    CN_CHECK(reader != nullptr && txn_test_read(test, reader, 1) == -1);
    txn_rollback(txn);
    CN_CHECK(txn_test_read(test, reader, 1) == -1);
    txn_rollback(reader);
    CN_CHECK(extents_used(test) == start);
    // An install fails after its append.
    struct txn *holder = begin(test, 0), *loser = begin(test, 0);
    CN_CHECK(holder != nullptr && loser != nullptr && txn_test_write(test, holder, 9, 1) == CN_OK);
    CN_CHECK(txn_test_write(test, loser, 9, 2) == CN_ERR_CONFLICT &&
             txn_stmt_begin(loser, true, &stmt_no) == CN_ERR_TXN_ABORTED);
    txn_rollback(loser);
    txn_rollback(holder);
    // Past the batch limit, the list is dropped and its extents return, and the transaction still runs.
    test->mgr->batch_payload_max = 200000;
    struct txn *dropped = begin(test, 0);
    CN_CHECK(dropped != nullptr && txn_stmt_begin(dropped, true, &stmt_no) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(put_big(dropped, 3 + i) == CN_OK);
    CN_CHECK(extents_used(test) > start && txn_log_bytes(dropped) < 200000);
    CN_CHECK(put_big(dropped, 6) == CN_OK && txn_log_bytes(dropped) > 200000 && extents_used(test) == start);
    CN_CHECK(put_big(dropped, 7) == CN_OK && extents_used(test) == start && txn_stmt_end(dropped, CN_OK) == CN_OK);
    struct txn_redo_iter iter;
    CN_CHECK(txn_redo_iter_open(dropped, &iter) == CN_ERR_ARGUMENT);
    CN_CHECK(txn_stmt_begin(dropped, true, &stmt_no) == CN_OK && put_big(dropped, 8) == CN_OK);
    CN_CHECK(txn_stmt_end(dropped, CN_ERR_TYPE) == CN_ERR_TYPE && txn_commit_prepare(dropped) == CN_ERR_TXN_ABORTED);
    txn_rollback(dropped);
    test->mgr->batch_payload_max = FMT_BATCH_PAYLOAD_MAX;
    CN_CHECK(extents_used(test) == start);
}

CN_TEST(u_txn_cleanup_owns_installs)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 1u << 20) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, cleanup_body, test));
    txn_test_stop(test);
}

static cn_status many_row(void *, uint64_t nth, uint16_t *tag, uint64_t *graph, uint64_t *index,
                          struct fmt_tree_ref *ref)
{
    *tag = (uint16_t)nth;
    *graph = nth * 3;
    *index = nth + 7;
    *ref = (struct fmt_tree_ref){.n_pages = nth};
    return CN_OK;
}

static void publish_many_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    // Past the inline rows and past one slab of them. A second call reuses the slabs, and a rollback returns them.
    const uint64_t counts[3] = {3000, 2, 3000};
    uint64_t start = extents_used(test);
    struct txn *txn = begin(test, 0);
    CN_CHECK(txn != nullptr);
    for (uint32_t round = 0; round < 3; round++) {
        CN_CHECK(txn_publish_set(txn, 9, counts[round], many_row, nullptr) == CN_OK);
        uint64_t owner = 0, n_trees = 0;
        txn_tree_fn *tree = nullptr;
        void *ctx = nullptr;
        txn_publish_get(txn, &owner, &n_trees, &tree, &ctx);
        CN_CHECK(owner == 9 && n_trees == counts[round]);
        for (uint64_t nth = 0; nth < n_trees; nth++) {
            uint16_t tag = 0;
            uint64_t graph = 0, index = 0;
            struct fmt_tree_ref ref;
            CN_CHECK(tree(ctx, nth, &tag, &graph, &index, &ref) == CN_OK);
            CN_CHECK(tag == (uint16_t)nth && graph == nth * 3 && index == nth + 7 && ref.n_pages == nth);
        }
        CN_CHECK((extents_used(test) > start) == (counts[round] > TXN_PUBLISH_INLINE));
    }
    txn_rollback(txn);
    CN_CHECK(extents_used(test) == start);
}

CN_TEST(u_txn_publish_many)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, publish_many_body, test));
    txn_test_stop(test);
}

/* A serializable reader of nodes 1 to 5 against a writer that commits after its snapshot, before its prepare and
 * between prepare and its csn: in the range the reader fails, next to it the reader passes, as a snapshot reader does.
 */
static void serializable_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    uint8_t lo_key[TXN_TEST_KEY], hi_key[TXN_TEST_KEY];
    txn_test_key(lo_key, 1);
    txn_test_key(hi_key, 5);
    for (uint32_t round = 0; round < 4; round++) {
        bool serializable = round != 3, late = round == 1;
        uint64_t node = round == 2 ? 6 : 3;
        struct txn *ser = begin(test, serializable ? TXN_SERIALIZABLE : 0), *writer = begin(test, 0);
        CN_CHECK(ser != nullptr && writer != nullptr);
        uint32_t stmt_no;
        CN_CHECK(txn_stmt_begin(ser, false, &stmt_no) == CN_OK);
        txn_read_range(ser, (cn_slice){lo_key, TXN_TEST_KEY}, (cn_slice){hi_key, TXN_TEST_KEY}, true);
        CN_CHECK(txn_stmt_end(ser, CN_OK) == CN_OK && txn_test_write(test, ser, 100 + round, 1) == CN_OK);
        CN_CHECK(txn_test_write(test, writer, node, 1) == CN_OK);
        if (late) CN_CHECK(txn_commit_prepare(ser) == CN_OK);
        CN_CHECK(txn_test_commit(test, writer) == CN_OK);
        bool fails = serializable && node == 3;
        cn_status status = late ? CN_OK : txn_commit_prepare(ser);
        if (status == CN_OK) status = txn_validate_final(ser, test->next_csn + 1);
        CN_CHECK(status == (fails ? CN_ERR_SERIALIZATION : CN_OK));
        if (status == CN_OK) {
            uint64_t csn = ++test->next_csn;
            CN_CHECK(txn_test_status_row(test, txn_id(ser), csn, txn_nonce(ser), 0) == CN_OK);
            txn_committing(ser, csn);
            txn_publish(test->mgr, &ser, 1);
            txn_end(ser);
        } else {
            txn_rollback(ser);
        }
    }
    // A writer that holds its csn but is not yet published still fails the reader.
    struct txn *ser = begin(test, TXN_SERIALIZABLE), *writer = begin(test, 0);
    uint32_t stmt_no;
    CN_CHECK(ser != nullptr && writer != nullptr && txn_stmt_begin(ser, false, &stmt_no) == CN_OK);
    txn_read_range(ser, (cn_slice){lo_key, TXN_TEST_KEY}, (cn_slice){hi_key, TXN_TEST_KEY}, true);
    CN_CHECK(txn_stmt_end(ser, CN_OK) == CN_OK && txn_test_write(test, ser, 110, 1) == CN_OK);
    CN_CHECK(txn_commit_prepare(ser) == CN_OK && txn_test_write(test, writer, 3, 2) == CN_OK);
    CN_CHECK(txn_commit_prepare(writer) == CN_OK && txn_validate_final(writer, test->next_csn + 1) == CN_OK);
    uint64_t csn = ++test->next_csn;
    CN_CHECK(txn_test_status_row(test, txn_id(writer), csn, txn_nonce(writer), 0) == CN_OK);
    txn_committing(writer, csn);
    CN_CHECK(txn_validate_final(ser, csn + 1) == CN_ERR_SERIALIZATION);
    txn_rollback(ser);
    txn_publish(test->mgr, &writer, 1);
    txn_end(writer);
    // A read no range tells: a system transaction's commit passes it, an earlier csn of its group fails it.
    ser = begin(test, TXN_SERIALIZABLE);
    CN_CHECK(ser != nullptr);
    txn_read_all(ser);
    writer = begin(test, 0);
    struct txn *sys = nullptr;
    CN_CHECK(ser != nullptr && writer != nullptr && txn_system_begin(test->mgr, &sys) == CN_OK);
    CN_CHECK(txn_test_write(test, sys, 120, 1) == CN_OK && txn_test_publish(test, sys) == CN_OK);
    txn_system_end(sys);
    CN_CHECK(txn_test_write(test, ser, 121, 1) == CN_OK && txn_commit_prepare(ser) == CN_OK);
    CN_CHECK(txn_validate_final(ser, test->next_csn + 1) == CN_OK);
    CN_CHECK(txn_test_write(test, writer, 122, 1) == CN_OK && txn_commit_prepare(writer) == CN_OK);
    CN_CHECK(txn_validate_final(writer, test->next_csn + 1) == CN_OK);
    csn = ++test->next_csn;
    CN_CHECK(txn_test_status_row(test, txn_id(writer), csn, txn_nonce(writer), 0) == CN_OK);
    txn_committing(writer, csn);
    CN_CHECK(txn_validate_final(ser, csn + 1) == CN_ERR_SERIALIZATION);
    txn_rollback(ser);
    txn_publish(test->mgr, &writer, 1);
    txn_end(writer);
    // A commit that failed after its csn is abandoned: it leaves the table, and its status row still answers.
    writer = begin(test, 0);
    CN_CHECK(writer != nullptr && txn_test_write(test, writer, 4, 1) == CN_OK && txn_commit_prepare(writer) == CN_OK);
    uint64_t lost = txn_id(writer), lost_nonce = txn_nonce(writer), heads = test->mgr->n_heads;
    csn = ++test->next_csn;
    CN_CHECK(txn_test_status_row(test, lost, csn, lost_nonce, 0) == CN_OK);
    txn_committing(writer, csn);
    txn_abandon(writer);
    CN_CHECK(test->mgr->n_heads == heads - 1 && !txn_id_live(test->mgr, lost, lost_nonce));
    struct txn *reader = begin(test, 0);
    struct txn_status outcome;
    CN_CHECK(reader != nullptr && txn_status_get(reader, lost, false, &outcome) == CN_OK);
    CN_CHECK(outcome.state == TXN_COMMITTED && outcome.csn == csn);
    txn_rollback(reader);
}

CN_TEST(u_txn_serializable_ranges)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, serializable_body, test));
    txn_test_stop(test);
}

static void read_node(struct txn *txn, uint64_t node)
{
    uint8_t key[TXN_TEST_KEY];
    const cn_slice at = txn_test_key(key, node);
    txn_read_range(txn, at, at, true);
}

enum : uint32_t { FOLD_READS = 3000, FOLD_FAR = 1u << 30 };

/* More separate point reads than the slab holds, read twice: every node read still fails the reader, a catalog change
 * does without any read of it, and a node far from all of them does not. */
static void ranges_full_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    static const uint64_t written[] = {2, 2 * (FOLD_READS / 2), 2 * FOLD_READS, 0, FOLD_FAR};
    for (uint32_t round = 0; round < sizeof written / sizeof *written; round++) {
        struct txn *ser = begin(test, TXN_SERIALIZABLE), *writer = begin(test, 0);
        CN_CHECK(ser != nullptr && writer != nullptr);
        for (uint32_t i = 2 * FOLD_READS; i > 0; i--) read_node(ser, 2 * (uint64_t)(i % FOLD_READS + 1));
        CN_CHECK(ser->rw->ranges->n > 1 && ser->rw->ranges->n <= TXN_RANGES_MAX && !ser->rw->ranges->all);
        CN_CHECK(txn_test_write(test, ser, 2 * (uint64_t)FOLD_FAR + round, 1) == CN_OK);
        if (written[round] != 0) {
            CN_CHECK(txn_test_write(test, writer, written[round], 1) == CN_OK);
        } else {
            uint32_t stmt_no;
            uint8_t key[TXN_TEST_KEY];
            CN_CHECK(txn_stmt_begin(writer, true, &stmt_no) == CN_OK);
            CN_CHECK(txn_test_install(test, writer, txn_test_key_in(key, FMT_KS_CATALOG, 1),
                                      (cn_slice){(const uint8_t[]){FMT_DELTA_VALUE, 1}, 2}, 0) == CN_OK);
            CN_CHECK(txn_stmt_end(writer, CN_OK) == CN_OK);
        }
        CN_CHECK(txn_test_commit(test, writer) == CN_OK);
        CN_CHECK(txn_commit_prepare(ser) == (written[round] == FOLD_FAR ? CN_OK : CN_ERR_SERIALIZATION));
        txn_rollback(ser);
    }
}

CN_TEST(u_txn_serializable_ranges_full)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, ranges_full_body, test));
    txn_test_stop(test);
}

/* The ends a range keeps of long keys: the low end cut, the high end cut and raised past every key it began. Ranges
 * that touch are one. */
static void range_ends_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *ser = begin(test, TXN_SERIALIZABLE);
    CN_CHECK(ser != nullptr);
    const struct txn_ranges *ranges = ser->rw->ranges;
    uint8_t low[80], high[80];
    memset(low, 7, sizeof low);
    memset(high, 7, sizeof high);
    memset(high + 40, 0xFF, 40);
    txn_read_range(ser, (cn_slice){low, sizeof low}, (cn_slice){high, sizeof high}, false);
    CN_CHECK(ranges->n == 1 && ranges->range[0].low_len == TXN_RANGE_KEY && ranges->range[0].high_len == 40);
    CN_CHECK(memcmp(ranges->range[0].low, low, TXN_RANGE_KEY) == 0 && ranges->range[0].high[39] == 8 &&
             memcmp(ranges->range[0].high, high, 39) == 0);
    // A short high end is kept as it is, and an empty range is no read.
    txn_read_range(ser, (cn_slice){low, 10}, (cn_slice){low, 10}, false);
    CN_CHECK(ranges->n == 1);
    read_node(ser, 5);
    read_node(ser, 6);
    read_node(ser, 8);
    CN_CHECK(ranges->n == 3 && ranges->range[1].low[TXN_TEST_KEY - 1] == 5 &&
             ranges->range[1].high[TXN_TEST_KEY - 1] == 7);
    txn_rollback(ser);
}

CN_TEST(u_txn_serializable_range_ends)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, range_ends_body, test));
    txn_test_stop(test);
}

/* A build waits for the writers that registered before its mark, not for later ones, then reads what they committed. */
static void settle_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn *committed = begin(test, 0), *aborted = begin(test, 0), *build = begin(test, 0);
    CN_CHECK(committed != nullptr && aborted != nullptr && build != nullptr);
    const uint64_t before = txn_snapshot(build);
    uint64_t mark = 0;
    struct sch_wait_desc wait = {0};
    CN_CHECK(txn_build_settle(build, &mark, &wait) == CN_WAIT && mark != 0 && wait.word != nullptr);
    const uint64_t first_mark = mark;
    struct txn *late = begin(test, 0);
    CN_CHECK(late != nullptr);
    CN_CHECK(txn_test_write(test, committed, 2, 1) == CN_OK && txn_test_commit(test, committed) == CN_OK);
    CN_CHECK(atomic_load(wait.word) != wait.value);
    CN_CHECK(txn_build_settle(build, &mark, &wait) == CN_WAIT && txn_snapshot(build) == before);
    txn_rollback(aborted);
    CN_CHECK(txn_build_settle(build, &mark, &wait) == CN_OK && mark == first_mark);
    CN_CHECK(txn_snapshot(build) == test->next_csn && txn_snapshot(build) > before);
    txn_rollback(late);
    txn_rollback(build);
}

CN_TEST(u_txn_build_settle)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, settle_body, test));
    txn_test_stop(test);
}

/* One system transaction at a time; the publication of a catalog write moves the catalog version. */
static void system_body(void *arg, uint32_t, int *failed)
{
    struct txn_test *test = arg;
    struct txn_mgr *mgr = test->mgr;
    struct txn *sys = nullptr, *sys2 = nullptr;
    CN_CHECK(txn_system_begin(mgr, &sys) == CN_OK && txn_system_begin(mgr, &sys2) == CN_ERR_BUSY);
    CN_CHECK(txn_test_write(test, sys, 2, 1) == CN_OK);
    // A catalog write raises the version to the csn at publication, and a transaction begun before keeps its own.
    struct txn *before_cat = begin(test, TXN_READ_ONLY);
    CN_CHECK(before_cat != nullptr);
    uint64_t cat_before = txn_catalog_version(before_cat);
    txn_catalog_set(sys);
    uint64_t sys_id = txn_id(sys), sys_nonce = txn_nonce(sys);
    CN_CHECK(txn_id_live(mgr, sys_id, sys_nonce) && !txn_id_live(mgr, sys_id, sys_nonce + 1));
    CN_CHECK(txn_test_publish(test, sys) == CN_OK && !txn_id_live(mgr, sys_id, sys_nonce));
    const struct fmt_tree_ref delta = txn_delta_ref(mgr);
    CN_CHECK(txn_catalog_current(mgr) == sys->rw->csn && sys->rw->csn > cat_before);
    CN_CHECK(txn_catalog_version(before_cat) == cat_before);
    txn_rollback(before_cat);
    struct txn *after_cat = begin(test, TXN_READ_ONLY);
    CN_CHECK(after_cat != nullptr && txn_catalog_version(after_cat) == sys->rw->csn);
    txn_rollback(after_cat);
    const struct fmt_tree_ref later = txn_delta_ref(mgr);
    CN_CHECK(memcmp(&delta, &later, sizeof delta) == 0);
    txn_system_end(sys);
    CN_CHECK(txn_system_begin(mgr, &sys) == CN_OK);
    txn_system_end(sys);
    CN_CHECK(mgr->n_heads == 0);
}

CN_TEST(u_txn_system)
{
    struct txn_test *test = &redo_test;
    CN_CHECK(txn_test_start(test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test->b.s.base, 1, system_body, test));
    txn_test_stop(test);
}
