/* Transaction status, visibility, installs and group checks. */
#include "txn_internal.h"

static struct txn **index_slot(struct txn_mgr *mgr, uint32_t slot)
{
    return (struct txn **)txn_array_at(&mgr->index, slot & (mgr->index_slots - 1));
}

static uint32_t id_hash(uint64_t id)
{
    return (uint32_t)((id * 0x9E3779B97F4A7C15ull) >> 32);
}

struct txn *txn_index_find(struct txn_mgr *mgr, uint64_t id)
{
    for (uint32_t i = id_hash(id);; i++) {
        struct txn *txn = *index_slot(mgr, i);
        if (txn == nullptr || txn->rw->id == id) return txn;
    }
}

void txn_index_insert(struct txn_mgr *mgr, struct txn *txn)
{
    uint32_t i = id_hash(txn->rw->id);
    while (*index_slot(mgr, i) != nullptr) i++;
    *index_slot(mgr, i) = txn;
}

/* linear probing, backwards shift (so no tombstone ever gets to fill the table); */
void txn_index_remove(struct txn_mgr *mgr, uint64_t id)
{
    uint32_t mask = mgr->index_slots - 1, hole = id_hash(id) & mask;
    while ((*index_slot(mgr, hole))->rw->id != id) hole = (hole + 1) & mask;
    for (uint32_t i = (hole + 1) & mask;; i = (i + 1) & mask) {
        struct txn *txn = *index_slot(mgr, i);
        if (txn == nullptr) break;
        uint32_t home = id_hash(txn->rw->id) & mask;
        // Moves t into the hole unless its home lies cyclically in (hole, i].
        if (((i - home) & mask) >= ((i - hole) & mask)) {
            *index_slot(mgr, hole) = txn;
            hole = i;
        }
    }
    *index_slot(mgr, hole) = nullptr;
}

static struct txn_cache_entry *cache_entry(struct txn_mgr *mgr, uint64_t id)
{
    return txn_array_at(&mgr->cache, (uint32_t)(id % mgr->cache.count));
}

void txn_cache_put(struct txn_mgr *mgr, uint64_t id, uint64_t csn)
{
    struct txn_cache_entry *entry = cache_entry(mgr, id);
    uint32_t seq = atomic_load_explicit(&entry->seq, memory_order_relaxed);
    // A fill that meets another writer is dropped, since the cache is only a shortcut.
    if ((seq & 1) != 0 || !atomic_compare_exchange_strong_explicit(&entry->seq, &seq, seq + 1, memory_order_acquire,
                                                                   memory_order_relaxed))
        return;
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&entry->txn_id, id, memory_order_relaxed);
    atomic_store_explicit(&entry->csn, csn, memory_order_relaxed);
    atomic_store_explicit(&entry->seq, seq + 2, memory_order_release);
}

static bool cache_get(struct txn_mgr *mgr, uint64_t id, uint64_t *csn)
{
    struct txn_cache_entry *entry = cache_entry(mgr, id);
    uint32_t before = atomic_load_explicit(&entry->seq, memory_order_acquire);
    if ((before & 1) != 0) return false;
    uint64_t got = atomic_load_explicit(&entry->txn_id, memory_order_relaxed);
    *csn = atomic_load_explicit(&entry->csn, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&entry->seq, memory_order_relaxed) == before && got == id;
}

void txn_suffix(uint8_t out[FMT_VERSION_SUFFIX_BYTES], uint64_t id, uint32_t stmt)
{
    base_put_be64(out, ~id);
    base_put_be32(out + 8, ~stmt);
}

void txn_suffix_read(const uint8_t *suffix, uint64_t *id, uint32_t *stmt)
{
    *id = ~base_be64(suffix);
    *stmt = ~base_be32(suffix + 8);
}

void txn_status_key(uint8_t key[TXN_STATUS_KEY_BYTES], uint64_t id)
{
    key[0] = FMT_KS_STATUS >> 8;
    key[1] = FMT_KS_STATUS & 0xFF;
    base_put_be64(key + 2, id);
}

void txn_status_row(uint8_t key[TXN_STATUS_KEY_BYTES], uint8_t val[FMT_STATUS_ROW_BYTES], uint64_t id,
                    const struct fmt_status_row *row)
{
    txn_status_key(key, id);
    base_wcursor wcur = {val, val + FMT_STATUS_ROW_BYTES};
    bool ok = fmt_status_row_encode(row, &wcur);
    CN_ASSERT(ok);
}

cn_status txn_delta_walk_step(struct txn_mgr *mgr, struct txn_delta_walk *walk, bool *done)
{
    enum : uint32_t { STEP_ENTRIES = 4096 };
    const struct txn_env *env = mgr->env;
    // A later writer has a greater id than those active now, so what it installs behind the walk changes nothing.
    uint64_t bound = 0;
    if (walk->oldest == 0) txn_ckpt_capture(mgr, &bound, &walk->oldest);
    bt_cursor cur;
    cn_status status = bt_seek(&cur, env->pool, env->sm, &mgr->delta, (cn_slice){walk->key, walk->len},
                               walk->len == 0 ? BT_GE : BT_GT);
    for (uint32_t i = 0; status == CN_OK && i < STEP_ENTRIES; i++) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&cur, &key, &val, &lob);
        if (status == CN_OK && (key.len < 2 + FMT_VERSION_SUFFIX_BYTES || key.len > sizeof walk->key))
            status = CN_ERR_CORRUPT_PAGE;
        if (status != CN_OK) break;
        uint64_t writer = 0;
        uint32_t stmt = 0;
        txn_suffix_read(key.ptr + key.len - FMT_VERSION_SUFFIX_BYTES, &writer, &stmt);
        if (writer < walk->oldest) walk->oldest = writer;
        if (i + 1 == STEP_ENTRIES) {
            memcpy(walk->key, key.ptr, key.len);
            walk->len = (uint32_t)key.len;
        }
        status = bt_next(&cur);
    }
    bt_cursor_close(&cur);
    *done = status == CN_EOF;
    return *done ? CN_OK : status;
}

/* registered writers always use live meta tree; */
static const bt_tree *status_tree(struct txn *txn)
{
    const struct txn_env *env = txn->mgr->env;
    if (txn_id(txn)) return &env->meta->tree;
    sch_gate_shared(env->gate);
    const bt_tree *tree = txn_view(txn)->meta;
    sch_gate_release(env->gate);
    return tree;
}

/* KS_STATUS of the reader's view. */
static cn_status status_row(struct txn *txn, uint64_t id, bool guarded, struct txn_status *out)
{
    const struct txn_env *env = txn->mgr->env;
    uint8_t key[TXN_STATUS_KEY_BYTES];
    txn_status_key(key, id);
    bt_cursor cur;
    cn_status status;
    for (;;) {
        status = bt_group_first(&cur, env->pool, env->sm, status_tree(txn), (cn_slice){key, sizeof key});
        if (status != CN_MISS || guarded) break;
        status = bt_miss_wait(&cur);
        if (status != CN_OK) break;
    }
    if (status == CN_MISS) txn->miss_id = id;
    if (status == CN_EOF) {
        *out = (struct txn_status){.state = TXN_ABORTED};
        status = CN_OK;
    } else if (status == CN_OK) {
        cn_slice entry_key, entry_val;
        bool lob = false;
        struct fmt_status_row row;
        status = bt_entry(&cur, &entry_key, &entry_val, &lob);
        base_cursor rcur = {entry_val.ptr, entry_val.ptr + entry_val.len};
        if (status == CN_OK && (lob || entry_key.len != sizeof key || entry_val.len != FMT_STATUS_ROW_BYTES ||
                                !fmt_status_row_decode(&rcur, &row) || row.csn == 0))
            status = CN_ERR_CORRUPT_PAGE;
        if (status == CN_OK) {
            bool outcome_only = (row.flags & FMT_STATUS_OUTCOME_ONLY) != 0;
            *out = (struct txn_status){.csn = row.csn, .state = outcome_only ? TXN_ABORTED : TXN_COMMITTED};
            if (!outcome_only) txn_cache_put(txn->mgr, id, row.csn);
        }
    }
    bt_cursor_close(&cur);
    return status;
}

cn_status txn_status_get(struct txn *txn, uint64_t id, bool guarded, struct txn_status *out)
{
    struct txn_mgr *mgr = txn->mgr;
    *out = (struct txn_status){.state = TXN_ABORTED};
    if (id == 0 || id == atomic_load_explicit(&mgr->last_abort, memory_order_acquire)) return CN_OK;
    if (txn->rw != nullptr && id == txn->rw->id) {
        out->state = txn->state;
        out->csn = txn->rw->csn;
        return CN_OK;
    }
    os_mutex_lock(&mgr->mutex);
    const struct txn *other = txn_index_find(mgr, id);
    if (other != nullptr) *out = (struct txn_status){.csn = other->rw->csn, .state = other->state};
    os_mutex_unlock(&mgr->mutex);
    if (other != nullptr) return CN_OK;
    uint64_t csn = 0;
    if (cache_get(mgr, id, &csn)) {
        *out = (struct txn_status){.csn = csn, .state = TXN_COMMITTED};
        return CN_OK;
    }
    return status_row(txn, id, guarded, out);
}

bool txn_visible(const struct txn *txn, uint64_t writer, uint32_t stmt, const struct txn_status *outcome)
{
    if (txn->rw != nullptr && txn->rw->id != 0 && writer == txn->rw->id) return stmt <= txn->stmt;
    return outcome->state == TXN_COMMITTED && outcome->csn <= txn->snapshot;
}

cn_status txn_version_visible(struct txn *txn, uint64_t writer, uint32_t stmt, bool guarded, bool *visible,
                              uint64_t *csn)
{
    struct txn_status outcome;
    *visible = false;
    *csn = 0;
    CN_TRY(txn_status_get(txn, writer, guarded, &outcome));
    *visible = txn_visible(txn, writer, stmt, &outcome);
    if (outcome.state == TXN_COMMITTED) *csn = outcome.csn;
    return CN_OK;
}

cn_status txn_miss_wait(struct txn *txn, bt_cursor *cur)
{
    uint64_t id = txn->miss_id;
    txn->miss_id = 0;
    struct txn_status outcome;
    // A status lookup that missed closed its own cursor. Otherwise cur named the page.
    return id != 0 ? txn_status_get(txn, id, false, &outcome) : bt_miss_wait(cur);
}

/* another version of a transaction which the caller cannot install over (active, committing or committed since S); */
static bool blocks(const struct txn *txn, const struct txn_status *outcome)
{
    return outcome->state == TXN_ACTIVE || outcome->state == TXN_COMMITTING ||
           (outcome->state == TXN_COMMITTED && outcome->csn > txn->snapshot);
}

static cn_status conflict(struct txn *txn, cn_slice key, uint64_t other)
{
    txn_conflict_note(txn, (uint16_t)(key.ptr[0] << 8 | key.ptr[1]), other);
    return CN_ERR_CONFLICT;
}

static cn_status install_check(struct txn *txn, bt_cursor *miss, cn_slice key, bool resume, cn_slice *next,
                               uint64_t *first_leaf)
{
    const struct txn_env *env = txn->mgr->env;
    const struct txn_rw *part = txn->rw;
    bt_tree *delta = &txn->mgr->delta;
    bool same = false;
    cn_status status =
        resume ? bt_seek_from(miss, key, BT_GE, &same) : bt_guard_seek(miss, env->pool, env->sm, delta, key);
    if (next && status == CN_EOF) return CN_EOF;
    // A group whose versions are all aborted can exhaust the cursor. Even then, bound this check by its starting leaf.
    if (first_leaf) *first_leaf = bt_cursor_leaf(miss);
    for (; status == CN_OK; status = bt_group_next(miss, key)) {
        cn_slice entry_key, entry_val;
        bool lob = false;
        status = bt_entry(miss, &entry_key, &entry_val, &lob);
        if (status != CN_OK) break;
        if (entry_key.len < key.len || memcmp(entry_key.ptr, key.ptr, key.len) != 0) {
            if (next) *next = entry_key;
            break;
        }
        if (entry_key.len != key.len + FMT_VERSION_SUFFIX_BYTES) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        uint64_t writer;
        uint32_t stmt;
        txn_suffix_read(entry_key.ptr + key.len, &writer, &stmt);
        if (writer == part->id) break;
        struct txn_status outcome;
        status = txn_status_get(txn, writer, true, &outcome);
        if (status != CN_OK) break;
        if (outcome.state == TXN_ABORTED) continue;
        if (blocks(txn, &outcome)) status = conflict(txn, key, writer);
        break;
    }
    if (status == CN_MISS && txn->miss_id == 0) return CN_MISS;
    if (!next || (status != CN_OK && status != CN_EOF)) bt_cursor_close(miss);
    if (status != CN_OK && status != CN_EOF) return status;
    return CN_OK;
}

cn_status txn_install_leaf(struct txn *txn, struct sm_edit *edit, bt_cursor *miss, struct bt_update *items,
                           uint32_t count, uint32_t *done)
{
    const struct txn_env *env = txn->mgr->env;
    for (uint32_t i = 0; i < count; i++) {
        cn_slice full = items[i].key;
        if (full.len < 2 + FMT_VERSION_SUFFIX_BYTES || full.len > FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES)
            return CN_ERR_ARGUMENT;
    }
    // All keys stay guarded. A lower bound past several logical keys proves that the whole gap is empty.
    cn_slice next = {0};
    uint64_t leaf = 0;
    for (uint32_t i = 0; i < count; i++) {
        cn_slice full = items[i].key;
        cn_slice key = {full.ptr, full.len - FMT_VERSION_SUFFIX_BYTES};
        if (i && full.len == items[i - 1].key.len && next.len >= key.len && memcmp(key.ptr, next.ptr, key.len) < 0)
            continue;
        next = (cn_slice){0};
        uint64_t here;
        cn_status status = install_check(txn, miss, key, i != 0, &next, &here);
        if (status == CN_EOF) break; // No more delta entries under any of the remaining guards.
        CN_TRY(status);
        if (leaf && here != leaf) {
            count = i;
            break;
        }
        leaf = here;
    }
    if (count) bt_cursor_close(miss);
    return bt_put_leaf(env->pool, env->sm, edit, &txn->mgr->delta, items, count, 0, miss, done);
}

cn_status txn_install(struct txn *txn, struct sm_edit *edit, bt_cursor *miss, cn_slice key, cn_slice value,
                      uint32_t bt_flags)
{
    const struct txn_rw *part = txn->rw;
    CN_ASSERT(part != nullptr && part->id != 0);
    if (key.len < 2 || key.len > FMT_KEY_MAX) return CN_ERR_ARGUMENT;
    const struct txn_env *env = txn->mgr->env;
    bt_tree *delta = &txn->mgr->delta;
    uint8_t full[FMT_KEY_MAX + FMT_VERSION_SUFFIX_BYTES];
    memcpy(full, key.ptr, key.len);
    // A sum keeps one running entry per transaction, under statement 0 as replay writes it, so a read of the counter
    // walks one entry per transaction and not one per statement.
    const bool sum = (bt_flags & BT_PUT_ADD) != 0;
    txn_suffix(full + key.len, part->id, sum ? 0 : txn->stmt);
    cn_slice versioned = {full, key.len + FMT_VERSION_SUFFIX_BYTES};
    if (sum) return bt_put(env->pool, env->sm, edit, delta, versioned, value, bt_flags, nullptr);
    CN_TRY(install_check(txn, miss, key, false, nullptr, nullptr));
    return bt_put(env->pool, env->sm, edit, delta, versioned, value, bt_flags, miss);
}

cn_status txn_group_check(struct txn *txn, bt_cursor *cur, cn_slice prefix, enum txn_check check,
                          struct txn_group_pos *pos)
{
    const struct txn_env *env = txn->mgr->env;
    uint64_t own = txn->rw != nullptr ? txn->rw->id : 0;
    cn_status status = bt_group_first(cur, env->pool, env->sm, &txn->mgr->delta, prefix);
    if (status == CN_OK && pos->started) status = bt_group_seek(cur, prefix, (cn_slice){pos->last, pos->last_len});
    for (; status == CN_OK; status = bt_group_next(cur, prefix)) {
        cn_slice entry_key, entry_val;
        bool lob = false;
        status = bt_entry(cur, &entry_key, &entry_val, &lob);
        if (status != CN_OK) break;
        if (entry_key.len < prefix.len + FMT_VERSION_SUFFIX_BYTES || entry_key.len < 2 + FMT_VERSION_SUFFIX_BYTES ||
            entry_val.len == 0) {
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        uint64_t logical = entry_key.len - FMT_VERSION_SUFFIX_BYTES;
        bool same = pos->started && pos->last_len == entry_key.len && memcmp(entry_key.ptr, pos->last, logical) == 0;
        uint64_t writer;
        uint32_t stmt;
        txn_suffix_read(entry_key.ptr + logical, &writer, &stmt);
        struct txn_status outcome = {.state = TXN_ACTIVE};
        if (writer != own || own == 0) {
            status = txn_status_get(txn, writer, true, &outcome);
            if (status != CN_OK) break;
            if (outcome.state != TXN_ABORTED && blocks(txn, &outcome)) {
                status = conflict(txn, entry_key, writer);
                break;
            }
        }
        bool decided = same && pos->decided;
        if (!decided && outcome.state != TXN_ABORTED && txn_visible(txn, writer, stmt, &outcome)) {
            decided = true;
            if (check == TXN_CHECK_EMPTY && entry_val.ptr[0] != FMT_DELTA_TOMBSTONE) {
                status = CN_ERR_CONSTRAINT;
                break;
            }
        }
        memcpy(pos->last, entry_key.ptr, entry_key.len);
        pos->last_len = (uint16_t)entry_key.len;
        pos->started = true;
        pos->decided = decided;
    }
    if (status == CN_MISS && txn->miss_id == 0) return CN_MISS;
    bt_cursor_close(cur);
    return status == CN_EOF ? CN_OK : status;
}
