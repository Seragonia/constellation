/* Statements, the redo list, sequence takes, serializable read ranges and commit-time validation. */
#include "txn_internal.h"

static uint64_t add_saturating(uint64_t lhs, uint64_t rhs)
{
    uint64_t sum;
    return ckd_add(&sum, lhs, rhs) ? UINT64_MAX : sum;
}

cn_status txn_stmt_begin(struct txn *txn, bool writes, uint32_t *stmt_seq)
{
    *stmt_seq = 0;
    struct txn_rw *part = txn->rw;
    if (writes && part == nullptr) return CN_ERR_NOT_ALLOWED;
    if (part != nullptr && part->abort_only) return CN_ERR_TXN_ABORTED;
    if (txn->stmt >= TXN_STMT_MAX) {
        if (part != nullptr) part->abort_only = true;
        return CN_ERR_TXN_ABORTED;
    }
    if (writes && part->id == 0) {
        uint64_t id = txn_counter_next(txn->mgr, FMT_SEQ_TXN);
        if (id == 0) return CN_ERR_ID_SPACE;
        base_siphash sip;
        uint8_t bytes[8];
        base_wcursor wcur = {bytes, bytes + 8};
        bool ok = base_wr_u64le(&wcur, id);
        CN_ASSERT(ok);
        base_siphash_init(&sip, txn->mgr->sip_key, 1, 3, false);
        base_siphash_update(&sip, bytes, sizeof bytes);
        sch_latch_shared(&txn->mgr->registration, OS_RANK_KEY_GUARD);
        os_mutex_lock(&txn->mgr->mutex);
        if (!txn->view) {
            part->id = id;
            part->nonce = base_siphash_final(&sip, nullptr);
            txn_index_insert(txn->mgr, txn);
        }
        os_mutex_unlock(&txn->mgr->mutex);
        sch_latch_release_shared(&txn->mgr->registration, OS_RANK_KEY_GUARD);
        if (!part->id) return CN_ERR_CONFLICT;
    }
    if (part != nullptr) part->stmt_wrote = false;
    *stmt_seq = ++txn->stmt;
    return CN_OK;
}

cn_status txn_stmt_end(struct txn *txn, cn_status result)
{
    txn_stmt_state_clear(txn);
    if (txn->rw != nullptr) {
        if (result != CN_OK && txn->rw->stmt_wrote) txn->rw->abort_only = true;
        txn->rw->stmt_wrote = false;
    }
    return result;
}

/* The one rule for a record head, shared by head_put and head_decode. */
static bool head_valid(uint8_t type, uint8_t is_lob, uint16_t seq, uint64_t key_len, uint64_t val_len, uint64_t aux)
{
    if (type == FMT_REC_SEQ)
        return is_lob == 0 && key_len == 0 && val_len == 0 && seq >= FMT_SEQ_TXN && seq <= FMT_SEQ_STAGING_OWNER;
    bool put = type == FMT_REC_PUT;
    return (put || type == FMT_REC_DEL || type == FMT_REC_ADD) && is_lob <= (put ? 1 : 0) && seq == 0 && key_len >= 2 &&
           key_len <= FMT_KEY_MAX && (put ? val_len != 0 : val_len == 0) && (type == FMT_REC_ADD || aux == 0);
}

static bool head_put(uint8_t head[TXN_REDO_HEAD_BYTES], uint8_t type, bool is_lob, uint16_t seq, uint64_t key_len,
                     uint64_t val_len, uint64_t aux)
{
    if (!head_valid(type, is_lob, seq, key_len, val_len, aux)) return false;
    base_wcursor wcur = {head, head + TXN_REDO_HEAD_BYTES};
    bool ok = base_wr_u8(&wcur, type) && base_wr_u8(&wcur, is_lob) && base_wr_u16le(&wcur, seq) &&
              base_wr_u32le(&wcur, (uint32_t)key_len) && base_wr_u64le(&wcur, val_len) && base_wr_u64le(&wcur, aux);
    CN_ASSERT(ok);
    return true;
}

/* Counts the record's log bytes; true while the record still goes to the stream. Past the batch limit the stream
 * is dropped: the checkpoint path reads no redo. */
static bool redo_count(struct txn_rw *part, uint64_t size, uint64_t limit)
{
    part->log_bytes = size == 0 ? add_saturating(limit, 1) : add_saturating(part->log_bytes, size);
    if (part->log_bytes > limit && !part->redo_dropped) {
        if (part->redo_open) tmp_stream_drop(&part->redo);
        part->redo_open = false;
        part->redo_dropped = true;
    }
    return !part->redo_dropped;
}

void txn_checkpoint_only(struct txn *txn)
{
    (void)redo_count(txn->rw, 0, txn->mgr->batch_payload_max);
}

static cn_status redo_bytes(struct txn_rw *part, const uint8_t *head, cn_slice key)
{
    if (!part->redo_open) {
        CN_TRY(tmp_stream_create(&part->ctx, TMP_FORWARD, &part->redo));
        part->redo_open = true;
    }
    CN_TRY(tmp_stream_append(&part->redo, (cn_slice){head, TXN_REDO_HEAD_BYTES}));
    return key.len == 0 ? CN_OK : tmp_stream_append(&part->redo, key);
}

static cn_status redo_lob(struct txn *txn, const lob_loc *loc)
{
    const struct txn_env *env = txn->mgr->env;
    uint8_t chunk[1024];
    CN_TRY(tmp_stream_append(&txn->rw->redo, (cn_slice){&loc->lob.inner_tag, 1}));
    for (uint64_t off = 0; off < loc->lob.len;) {
        uint32_t n = 0;
        cn_status status = lob_read(env->pool, env->sm, loc, off, chunk, sizeof chunk, &n);
        if (status == CN_EOF || (status == CN_OK && n == 0)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(status);
        CN_TRY(tmp_stream_append(&txn->rw->redo, (cn_slice){chunk, n}));
        off += n;
    }
    return CN_OK;
}

cn_status txn_redo_append(struct txn *txn, uint8_t type, cn_slice key, cn_slice value, bool is_lob, int64_t delta)
{
    struct txn_rw *part = txn->rw;
    CN_ASSERT(part != nullptr && part->id != 0);
    part->stmt_wrote = true;
    if (part->abort_only) return CN_ERR_TXN_ABORTED;
    bool put = type == FMT_REC_PUT;
    lob_loc loc = {0};
    if (is_lob && value.len == sizeof loc) memcpy(&loc, value.ptr, sizeof loc);
    uint64_t val_len =
        is_lob ? add_saturating(loc.lob.len, 1) : value.len; /* a large value: its tag, then the content */
    uint8_t head[TXN_REDO_HEAD_BYTES];
    if ((is_lob && value.len != sizeof loc) || (!put && value.len != 0) ||
        !head_put(head, type, is_lob, 0, key.len, val_len, (uint64_t)delta)) {
        part->abort_only = true;
        return CN_ERR_ARGUMENT;
    }
    if (!redo_count(part, fmt_log_record_size(type, key.len, put ? val_len : 0), txn->mgr->batch_payload_max))
        return CN_OK;
    cn_status status = redo_bytes(part, head, key);
    if (status == CN_OK && put) status = is_lob ? redo_lob(txn, &loc) : tmp_stream_append(&part->redo, value);
    // A temp stream that failed an append refuses every later call, so the leader could not read the list back.
    if (status != CN_OK) part->abort_only = true;
    return status;
}

cn_status txn_seq_take(struct txn *txn, uint16_t seq, uint64_t graph, uint64_t n, struct sch_wait_desc *wait,
                       uint64_t *first)
{
    struct txn_rw *part = txn->rw;
    CN_ASSERT(part != nullptr);
    const struct txn_env *env = txn->mgr->env;
    uint8_t head[TXN_REDO_HEAD_BYTES];
    if (!head_put(head, FMT_REC_SEQ, false, seq, 0, 0, graph)) return CN_ERR_ARGUMENT;
    CN_TRY(env->seq_take(env->ckpt, seq, graph, n, wait, first));
    for (uint32_t i = 0; i < part->n_recent; i++)
        if (part->recent[i].seq == seq && part->recent[i].graph == graph) return CN_OK;
    if (part->abort_only) return CN_ERR_TXN_ABORTED;
    if (redo_count(part, fmt_log_record_size(FMT_REC_SEQ, 0, 0), txn->mgr->batch_payload_max)) {
        cn_status status = redo_bytes(part, head, (cn_slice){0});
        if (status != CN_OK) {
            part->abort_only = true;
            return status;
        }
    }
    part->recent[part->recent_next] = (struct txn_seq_recent){.graph = graph, .seq = seq};
    part->recent_next = (uint8_t)((part->recent_next + 1) % TXN_SEQ_RECENT);
    if (part->n_recent < TXN_SEQ_RECENT) part->n_recent++;
    return CN_OK;
}

cn_status txn_redo_iter_open(struct txn *txn, struct txn_redo_iter *iter)
{
    *iter = (struct txn_redo_iter){0};
    struct txn_rw *part = txn->rw;
    if (part == nullptr || part->redo_dropped) return CN_ERR_ARGUMENT;
    if (!part->redo_open) return CN_OK;
    CN_TRY(tmp_reader_open(&part->redo, &iter->reader));
    iter->open = true;
    return CN_OK;
}

/* Bytes this layer wrote to its own temp stream; checked like any decoder all the same. */
static bool head_decode(const uint8_t *bytes, struct txn_redo_rec *out)
{
    base_cursor rcur = {bytes, bytes + TXN_REDO_HEAD_BYTES};
    uint8_t is_lob;
    uint32_t key_len;
    uint64_t aux;
    *out = (struct txn_redo_rec){0};
    if (!base_rd_u8(&rcur, &out->op) || !base_rd_u8(&rcur, &is_lob) || !base_rd_u16le(&rcur, &out->seq) ||
        !base_rd_u32le(&rcur, &key_len) || !base_rd_u64le(&rcur, &out->val_len) || !base_rd_u64le(&rcur, &aux))
        return false;
    out->is_lob = is_lob == 1;
    out->key.len = key_len;
    out->graph = out->op == FMT_REC_SEQ ? aux : 0;
    out->delta = out->op == FMT_REC_ADD ? (int64_t)aux : 0;
    return head_valid(out->op, is_lob, out->seq, key_len, out->val_len, aux);
}

/* Reads exactly n bytes, or fails having moved nothing the caller relies on. */
static cn_status read_exact(struct tmp_reader *reader, uint8_t *dst, uint32_t n, bool eof_ok)
{
    uint32_t got = 0;
    cn_status status = tmp_stream_read(reader, dst, n, &got);
    if (status == CN_EOF && eof_ok) return CN_EOF;
    if (status == CN_EOF || (status == CN_OK && got != n)) return CN_ERR_CORRUPT_TEMP;
    return status;
}

cn_status txn_redo_iter_next(struct txn_redo_iter *iter, struct txn_redo_rec *out)
{
    *out = (struct txn_redo_rec){0};
    if (!iter->open) return CN_EOF;
    uint8_t skip[512];
    while (iter->val_left != 0) {
        uint32_t n = 0;
        CN_TRY(txn_redo_iter_value(iter, skip, sizeof skip, &n));
    }
    if (!iter->have_head) {
        if (iter->reader.pos == iter->reader.stream->length) return CN_EOF;
        uint8_t head[TXN_REDO_HEAD_BYTES];
        CN_TRY(read_exact(&iter->reader, head, sizeof head, true));
        if (!head_decode(head, &iter->head)) return CN_ERR_CORRUPT_TEMP;
        iter->have_head = true;
    }
    if (iter->head.key.len != 0) CN_TRY(read_exact(&iter->reader, iter->key, (uint32_t)iter->head.key.len, false));
    iter->have_head = false;
    *out = iter->head;
    out->key.ptr = iter->key;
    iter->val_left = out->val_len;
    return CN_OK;
}

cn_status txn_redo_iter_value(struct txn_redo_iter *iter, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    *n = 0;
    uint32_t want = iter->val_left < cap ? (uint32_t)iter->val_left : cap;
    if (want == 0) return CN_OK;
    CN_TRY(read_exact(&iter->reader, dst, want, false));
    iter->val_left -= want;
    *n = want;
    return CN_OK;
}

void txn_redo_iter_close(struct txn_redo_iter *iter)
{
    if (iter->open) tmp_reader_close(&iter->reader);
    iter->open = false;
}

cn_status txn_read_range(struct txn *txn, uint16_t keyspace, cn_slice lo_key, cn_slice hi_key)
{
    struct txn_rw *part = txn->rw;
    if (part == nullptr || (txn->flags & TXN_SERIALIZABLE) == 0) return CN_OK;
    if (lo_key.len > FMT_KEY_MAX || hi_key.len > FMT_KEY_MAX) return CN_ERR_ARGUMENT;
    if (part->abort_only) return CN_ERR_TXN_ABORTED;
    uint8_t head[6];
    base_wcursor wcur = {head, head + sizeof head};
    bool ok = base_wr_u16le(&wcur, keyspace) && base_wr_u16le(&wcur, (uint16_t)lo_key.len) &&
              base_wr_u16le(&wcur, (uint16_t)hi_key.len);
    CN_ASSERT(ok);
    cn_status status = CN_OK;
    if (!part->ranges_open) {
        status = tmp_stream_create(&part->ctx, TMP_REWINDABLE, &part->ranges);
        part->ranges_open = status == CN_OK;
    }
    if (status == CN_OK) status = tmp_stream_append(&part->ranges, (cn_slice){head, sizeof head});
    if (status == CN_OK && lo_key.len != 0) status = tmp_stream_append(&part->ranges, lo_key);
    if (status == CN_OK && hi_key.len != 0) status = tmp_stream_append(&part->ranges, hi_key);
    if (status == CN_OK) return CN_OK;
    // A range is never dropped, so a range that cannot be kept fails the transaction.
    part->abort_only = true;
    return CN_ERR_SERIALIZATION;
}

/* True when the logical part of a delta key is above hi. */
static bool above(cn_slice key, const uint8_t *hi_key, uint32_t hi_len)
{
    uint64_t logical = key.len - FMT_VERSION_SUFFIX_BYTES;
    uint64_t n = logical < hi_len ? logical : hi_len;
    int order = memcmp(key.ptr, hi_key, n);
    return order > 0 || (order == 0 && logical > hi_len);
}

static cn_status range_scan(struct txn *txn, const uint8_t *lo_key, uint32_t lo_len, const uint8_t *hi_key,
                            uint32_t hi_len, uint64_t low, uint64_t high)
{
    const struct txn_env *env = txn->mgr->env;
    bt_cursor cur;
    cn_status status = bt_seek(&cur, env->pool, env->sm, &txn->mgr->delta, (cn_slice){lo_key, lo_len}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice entry_key, entry_val;
        bool lob = false;
        status = bt_entry(&cur, &entry_key, &entry_val, &lob);
        if (status != CN_OK) break;
        if (entry_key.len < 2 + FMT_VERSION_SUFFIX_BYTES) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        if (above(entry_key, hi_key, hi_len)) break;
        uint64_t writer;
        uint32_t stmt;
        txn_suffix_read(entry_key.ptr + entry_key.len - FMT_VERSION_SUFFIX_BYTES, &writer, &stmt);
        if (writer == txn->rw->id) continue;
        struct txn_status outcome;
        status = txn_status_get(txn, writer, false, &outcome);
        if (status != CN_OK) break;
        if ((outcome.state == TXN_COMMITTED || outcome.state == TXN_COMMITTING) && outcome.csn > low &&
            outcome.csn < high) {
            status = CN_ERR_SERIALIZATION;
            break;
        }
    }
    bt_cursor_close(&cur);
    return status == CN_EOF ? CN_OK : status;
}

cn_status txn_ranges_scan(struct txn *txn, uint64_t low, uint64_t high)
{
    struct txn_rw *part = txn->rw;
    if (!part->ranges_open) return CN_OK;
    struct tmp_reader reader;
    CN_TRY(tmp_reader_open(&part->ranges, &reader));
    uint8_t head[6], lo_key[FMT_KEY_MAX], hi_key[FMT_KEY_MAX];
    cn_status status;
    for (;;) {
        status = read_exact(&reader, head, sizeof head, true);
        if (status != CN_OK) break;
        uint32_t lo_len = (uint32_t)(head[2] | head[3] << 8), hi_len = (uint32_t)(head[4] | head[5] << 8);
        if (lo_len > FMT_KEY_MAX || hi_len > FMT_KEY_MAX) {
            status = CN_ERR_CORRUPT_TEMP;
            break;
        }
        if (lo_len != 0) status = read_exact(&reader, lo_key, lo_len, false);
        if (status == CN_OK && hi_len != 0) status = read_exact(&reader, hi_key, hi_len, false);
        if (status == CN_OK) status = range_scan(txn, lo_key, lo_len, hi_key, hi_len, low, high);
        if (status != CN_OK) break;
    }
    tmp_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

cn_status txn_commit_prepare(struct txn *txn)
{
    struct txn_rw *part = txn->rw;
    CN_ASSERT(part != nullptr);
    if (part->abort_only) return CN_ERR_TXN_ABORTED;
    // A single extent is still in the transaction's slab. The reader can consume
    // that tail directly before the WAL sync, without a temporary write and read.
    cn_status status = part->redo_open && part->redo.completed ? tmp_stream_seal(&part->redo) : CN_OK;
    if (status == CN_OK && part->ranges_open) status = tmp_stream_seal(&part->ranges);
    if (status == CN_OK && (txn->flags & TXN_SERIALIZABLE) != 0) {
        part->v = atomic_load_explicit(&txn->mgr->published_csn, memory_order_acquire);
        status = txn_ranges_scan(txn, txn->snapshot, add_saturating(part->v, 1));
    }
    if (status != CN_OK) part->abort_only = true;
    return status;
}

cn_status txn_validate_final(struct txn *txn, uint64_t csn)
{
    CN_ASSERT(txn->rw != nullptr);
    if ((txn->flags & TXN_SERIALIZABLE) == 0) return CN_OK;
    return txn_ranges_scan(txn, txn->rw->v, csn);
}

void txn_rw_release(struct txn_mgr *mgr, struct txn_rw *part)
{
    if (part->redo_open) tmp_stream_drop(&part->redo);
    if (part->ranges_open) tmp_stream_drop(&part->ranges);
    part->redo_open = part->ranges_open = false;
    txn_publish_drop(part);
    if (part->own_account) mem_account_close(mgr->runtime, part->account);
    part->own_account = false;
}
