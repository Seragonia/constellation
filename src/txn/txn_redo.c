/* Statements, the redo list, sequence takes, serializable read ranges and commit-time validation. */
#include <stdlib.h>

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
        base_siphash sip;
        uint8_t bytes[8];
        base_siphash_init(&sip, txn->mgr->sip_key, 1, 3, false);
        sch_latch_shared(&txn->mgr->registration, OS_RANK_KEY_GUARD);
        os_mutex_lock(&txn->mgr->mutex);
        const bool blocked = txn->view != nullptr;
        // Taken and registered in one hold: an id below the next one that is not active never writes again.
        const uint64_t id = blocked ? 0 : txn_counter_next(txn->mgr, FMT_SEQ_TXN);
        if (id != 0) {
            base_put_le64(bytes, id);
            base_siphash_update(&sip, bytes, sizeof bytes);
            part->id = id;
            part->nonce = base_siphash_final(&sip, nullptr);
            txn_index_insert(txn->mgr, txn);
        }
        os_mutex_unlock(&txn->mgr->mutex);
        sch_latch_release_shared(&txn->mgr->registration, OS_RANK_KEY_GUARD);
        if (id == 0) return blocked ? CN_ERR_CONFLICT : CN_ERR_ID_SPACE;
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

/* The single rule for a record head, shared by head_put and head_decode. */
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

/* Counts the record's log bytes. Returns true while the record still goes to the stream. Past the batch limit the
 * stream is dropped, because the checkpoint path reads no redo. */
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
    // A temp stream that failed an append refuses all later calls, so the leader could not read the list back.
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

/* These are bytes that this layer wrote to its own temp stream, but they are checked as in any decoder. */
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

static int key_order(const uint8_t *lhs, uint64_t lhs_len, const uint8_t *rhs, uint64_t rhs_len)
{
    const int order = memcmp(lhs, rhs, lhs_len < rhs_len ? lhs_len : rhs_len);
    return order != 0 ? order : (lhs_len > rhs_len) - (lhs_len < rhs_len);
}

/* The end of a range below key, or above every key that key begins. */
static uint8_t range_end(uint8_t end[TXN_RANGE_KEY], cn_slice key, bool above)
{
    uint8_t len = (uint8_t)(key.len < TXN_RANGE_KEY ? key.len : TXN_RANGE_KEY);
    memcpy(end, key.ptr, len);
    if (!above) return len;
    // No keyspace tag is 0xFFFF, so a byte is left to raise.
    while (end[len - 1] == UINT8_MAX) len--;
    end[len - 1]++;
    return len;
}

/* Widens range to cover other as well. */
static void range_cover(struct txn_range *range, const struct txn_range *other)
{
    if (key_order(other->low, other->low_len, range->low, range->low_len) < 0) {
        memcpy(range->low, other->low, sizeof range->low);
        range->low_len = other->low_len;
    }
    if (key_order(other->high, other->high_len, range->high, range->high_len) > 0) {
        memcpy(range->high, other->high, sizeof range->high);
        range->high_len = other->high_len;
    }
}

/* False if a key lies between the two. */
static bool range_join(struct txn_range *range, const struct txn_range *other)
{
    if (key_order(other->low, other->low_len, range->high, range->high_len) > 0 ||
        key_order(range->low, range->low_len, other->high, other->high_len) > 0)
        return false;
    range_cover(range, other);
    return true;
}

static int range_order(const void *lhs, const void *rhs)
{
    const struct txn_range *left = lhs, *right = rhs;
    return key_order(left->low, left->low_len, right->low, right->low_len);
}

/* The bytes the low ends have in common. */
static uint32_t range_shared(const struct txn_range *lhs, const struct txn_range *rhs)
{
    const uint32_t len = lhs->low_len < rhs->low_len ? lhs->low_len : rhs->low_len;
    uint32_t n = 0;
    while (n < len && lhs->low[n] == rhs->low[n]) n++;
    return n;
}

/* Sorts and joins the ranges; while more than keep are left, those whose low ends share the most bytes become one. */
static void ranges_fold(struct txn_ranges *ranges, uint32_t keep)
{
    struct txn_range *range = ranges->range;
    if (ranges->n < 2) return;
    qsort(range, ranges->n, sizeof *range, range_order);
    uint32_t last = 0;
    for (uint32_t i = 1; i < ranges->n; i++)
        if (!range_join(&range[last], &range[i])) range[++last] = range[i];
    uint32_t left = last + 1, share = TXN_RANGE_KEY + 1, counts[TXN_RANGE_KEY + 1] = {0};
    for (uint32_t i = 1; i <= last; i++) counts[range_shared(&range[i - 1], &range[i])]++;
    while (left > keep) left -= counts[--share];
    const uint32_t n = last + 1;
    last = 0;
    for (uint32_t i = 1; i < n; i++) {
        if (range_shared(&range[last], &range[i]) >= share)
            range_cover(&range[last], &range[i]);
        else
            range[++last] = range[i];
    }
    ranges->n = last + 1;
}

bool txn_records(const struct txn *txn)
{
    return txn->rw != nullptr && txn->rw->ranges != nullptr;
}

void txn_read_range(struct txn *txn, cn_slice low, cn_slice high, bool through)
{
    if (!txn_records(txn)) return;
    struct txn_ranges *ranges = txn->rw->ranges;
    struct txn_range next;
    next.low_len = range_end(next.low, low, false);
    next.high_len = range_end(next.high, high, through || high.len > TXN_RANGE_KEY);
    if (key_order(next.low, next.low_len, next.high, next.high_len) >= 0) return;
    os_mutex_lock(&ranges->mutex);
    if (!ranges->all && (ranges->n == 0 || !range_join(&ranges->range[ranges->n - 1], &next))) {
        if (ranges->n == TXN_RANGES_MAX) ranges_fold(ranges, TXN_RANGES_MAX / 2);
        ranges->range[ranges->n++] = next;
    }
    os_mutex_unlock(&ranges->mutex);
}

void txn_read_all(struct txn *txn)
{
    if (!txn_records(txn)) return;
    os_mutex_lock(&txn->rw->ranges->mutex);
    txn->rw->ranges->all = true;
    os_mutex_unlock(&txn->rw->ranges->mutex);
}

/* CN_ERR_SERIALIZATION if another transaction with a csn in (low, high) wrote a version of a key of the range. */
static cn_status range_scan(struct txn *txn, const struct txn_range *range, uint64_t low, uint64_t high)
{
    const struct txn_env *env = txn->mgr->env;
    bt_cursor cur;
    cn_status status =
        bt_seek(&cur, env->pool, env->sm, &txn->mgr->delta, (cn_slice){range->low, range->low_len}, BT_GE);
    for (; status == CN_OK; status = bt_next(&cur)) {
        cn_slice entry_key, entry_val;
        bool lob = false;
        status = bt_entry(&cur, &entry_key, &entry_val, &lob);
        if (status != CN_OK) break;
        if (entry_key.len < 2 + FMT_VERSION_SUFFIX_BYTES) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        const uint64_t logical = entry_key.len - FMT_VERSION_SUFFIX_BYTES;
        if (key_order(entry_key.ptr, logical, range->high, range->high_len) >= 0) break;
        // The seek saw the version suffix too: a key that the low end extends comes first.
        if (key_order(entry_key.ptr, logical, range->low, range->low_len) < 0) continue;
        uint64_t writer;
        uint32_t stmt;
        txn_suffix_read(entry_key.ptr + logical, &writer, &stmt);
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

static cn_status ranges_check(struct txn *txn, uint64_t low, uint64_t high)
{
    const struct txn_ranges *ranges = txn->rw->ranges;
    if (atomic_load_explicit(&txn->mgr->write_csn, memory_order_acquire) <= low) return CN_OK;
    if (ranges->all) return CN_ERR_SERIALIZATION;
    // Statements find graphs, indexes and constraints in the catalog cache, which records nothing.
    static const struct txn_range catalog = {.low = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF},
                                             .high = {FMT_KS_CATALOG >> 8, (FMT_KS_CATALOG & 0xFF) + 1},
                                             .low_len = 2,
                                             .high_len = 2};
    CN_TRY(range_scan(txn, &catalog, low, high));
    for (uint32_t i = 0; i < ranges->n; i++) CN_TRY(range_scan(txn, &ranges->range[i], low, high));
    return CN_OK;
}

cn_status txn_commit_prepare(struct txn *txn)
{
    struct txn_rw *part = txn->rw;
    CN_ASSERT(part != nullptr);
    if (part->abort_only) return CN_ERR_TXN_ABORTED;
    // A single extent is still in the transaction's slab. The reader can consume that tail directly before the WAL
    // sync, without a temporary write and read.
    cn_status status = part->redo_open && part->redo.completed ? tmp_stream_seal(&part->redo) : CN_OK;
    if (status == CN_OK && part->ranges != nullptr) {
        ranges_fold(part->ranges, TXN_RANGES_MAX);
        part->v = atomic_load_explicit(&txn->mgr->published_csn, memory_order_acquire);
        status = ranges_check(txn, txn->snapshot, add_saturating(part->v, 1));
    }
    if (status != CN_OK) part->abort_only = true;
    return status;
}

cn_status txn_validate_final(struct txn *txn, uint64_t csn)
{
    CN_ASSERT(txn->rw != nullptr);
    return txn->rw->ranges == nullptr ? CN_OK : ranges_check(txn, txn->rw->v, csn);
}

/* What fails here stays with its owner for the next open's reclaim. */
static void staged_reclaim(struct txn_mgr *mgr, const struct txn_rw *part)
{
    static_assert(sizeof(struct sm_edit) <= MEM_SLAB_BYTES);
    mem_slab slab;
    if (mem_slab_get(mgr->runtime, part->account, &slab) != CN_OK) return;
    bt_meta_reclaim_all(mgr->env->meta, mgr->env->sm, slab.ptr, part->publish_owner);
    mem_slab_put(mgr->runtime, part->account, slab);
}

void txn_rw_release(struct txn_mgr *mgr, struct txn_rw *part)
{
    if (part->redo_open) tmp_stream_drop(&part->redo);
    part->redo_open = false;
    if (part->ranges != nullptr) {
        os_mutex_deinit(&part->ranges->mutex);
        mem_slab_put(mgr->runtime, part->account, (mem_slab){part->ranges});
        part->ranges = nullptr;
    }
    txn_publish_drop(part);
    // The streams gave back the account's slabs.
    if (part->publish_owner != 0) staged_reclaim(mgr, part);
    part->publish_owner = 0;
    if (part->own_account) mem_account_close(mgr->runtime, part->account);
    part->own_account = false;
}
