/* The meta-tree rows of the space map, KS_FREED, KS_STAGED and KS_OWNER, and the steps that release, reclaim and retire
 * them. Each change of a row and of its bits is inside one edit. */
#include "bt_internal.h"

enum : uint32_t {
    KS_FREED = 0x8004,
    KS_STAGED = 0x8005,
    KS_OWNER = 0x8007,
    ROW_KEY = 18,
    STAGED_KEY = 26,
    FREED_VAL_MAX = 64,
};

static void put_be(uint8_t *ptr, uint64_t val, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) ptr[i] = (uint8_t)(val >> (8 * (n - 1 - i)));
}

static uint64_t get_be(const uint8_t *ptr, uint32_t n)
{
    uint64_t val = 0;
    for (uint32_t i = 0; i < n; i++) val = val << 8 | ptr[i];
    return val;
}

static cn_slice row_key(uint8_t *buf, uint32_t tag, uint64_t lhs, uint64_t rhs, uint32_t n_parts)
{
    put_be(buf, tag, 2);
    put_be(buf + 2, lhs, 8);
    put_be(buf + 10, rhs, 8);
    return (cn_slice){buf, 2 + 8 * n_parts};
}

/* KS_STAGED: owner, build, first page. n_parts of 1 or 2 gives the owner or (owner, build) prefix. */
static cn_slice staged_key(uint8_t *buf, uint64_t owner, uint64_t build, uint64_t first, uint32_t n_parts)
{
    put_be(buf, KS_STAGED, 2);
    put_be(buf + 2, owner, 8);
    put_be(buf + 10, build, 8);
    put_be(buf + 18, first, 8);
    return (cn_slice){buf, 2 + 8 * n_parts};
}

void bt_meta_init(struct bt_meta *meta, struct sm *map, const struct fmt_tree_ref *ref, uint64_t freed_runs)
{
    memset(meta, 0, sizeof *meta);
    meta->sm = map;
    bt_tree_init(&meta->tree, ref, BT_TREE_ID_META, 0);
    atomic_store_explicit(&meta->freed_rows, freed_runs, memory_order_relaxed);
}

uint64_t bt_meta_freed_rows(const struct bt_meta *meta)
{
    return atomic_load_explicit(&meta->freed_rows, memory_order_relaxed);
}

uint64_t bt_meta_freed_pages(const struct bt_meta *meta)
{
    return atomic_load_explicit(&meta->freed_pages, memory_order_relaxed);
}

/* A delete, a flush round and the next one: what one row change of a step may take. */
static uint32_t step_pages(const struct bt_meta *meta, const struct sm *map, uint32_t ops)
{
    return (ops + 2) * bt_op_pages(&meta->tree, map);
}

cn_status bt_meta_flush_frees(struct bt_meta *meta, struct sm *map, struct sm_edit *edit)
{
    struct fmt_freed_row row;
    uint8_t key[ROW_KEY], val[FREED_VAL_MAX];
    // Each insert may copy meta pages, whose frees join the buffer. A page is copied once per epoch, so this ends.
    while (sm_pending_take(edit, &row, 1) == 1) {
        uint64_t epoch = buf_epoch(map->pool, map->slot);
        uint64_t seq = atomic_fetch_add_explicit(&meta->seq, 1, memory_order_relaxed);
        base_wcursor out = {val, val + sizeof val};
        bool encoded = fmt_freed_row_encode(&row, &out);
        CN_ASSERT(encoded);
        CN_TRY(bt_put(map->pool, map, edit, &meta->tree, row_key(key, KS_FREED, epoch, seq, 2),
                      (cn_slice){val, (uint64_t)(out.p - val)}, BT_PUT_UPSERT, nullptr));
        atomic_fetch_add_explicit(&meta->freed_rows, 1, memory_order_relaxed);
        if (row.kind == FMT_FREED_RUN) atomic_fetch_add_explicit(&meta->freed_pages, row.n_pages, memory_order_relaxed);
    }
    return CN_OK;
}

/* Inside an edit: flushes before the next operation once more than SM_PENDING_FLUSH_AT frees wait. */
static cn_status flush_if_full(struct bt_meta *meta, struct sm *map, struct sm_edit *edit)
{
    return sm_pending_count(edit) > SM_PENDING_FLUSH_AT ? bt_meta_flush_frees(meta, map, edit) : CN_OK;
}

/* Deletes a row and merges the leaf it may leave underfull, two operations of the edit. If emptied leaves were left in
 * place, every later seek across them would walk each one. */
static cn_status row_del(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, cn_slice key)
{
    cn_status status = bt_del(map->pool, map, edit, &meta->tree, key, nullptr);
    return status == CN_OK ? bt_rebalance(map->pool, map, edit, &meta->tree, key) : status;
}

/* Inside an edit: deletes the rows of n keys of len bytes each. */
static cn_status rows_del(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, const uint8_t *keys, uint32_t len,
                          uint32_t n)
{
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) {
        status = flush_if_full(meta, map, edit);
        if (status == CN_OK) status = row_del(meta, map, edit, (cn_slice){keys + (uint64_t)i * len, len});
    }
    return status;
}

static cn_status edit_open(struct sm *map, struct sm_edit *edit, uint32_t pages, enum sm_class cls,
                           struct sch_wait_desc *wait)
{
    memset(edit, 0, sizeof *edit);
    CN_TRY(sch_edit_begin(map->sch, map->gate, wait));
    // A page check that froze its view before this edit sees that pages have moved since.
    if (cls == SM_RELEASE) sm_release_gen_advance(map);
    cn_status status = sm_reserve_pages(map, edit, pages, cls);
    if (status != CN_OK) sch_edit_end(map->sch, map->gate);
    return status;
}

static cn_status edit_close(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, cn_status status)
{
    if (status == CN_OK) status = bt_meta_flush_frees(meta, map, edit);
    if (status != CN_OK && edit->changed) buf_file_halt(map->pool, map->slot, status);
    sm_unreserve_pages(map, edit);
    sch_edit_end(map->sch, map->gate);
    return status;
}

cn_status bt_meta_stage_run(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner, uint64_t build,
                            uint32_t n_pages, enum sm_class cls, struct sch_wait_desc *wait, uint64_t *first_page)
{
    *first_page = 0;
    CN_TRY(edit_open(map, edit, step_pages(meta, map, 1), cls, wait));
    uint64_t first = 0;
    // A refused claim leaves the map whole, so its copies are recorded as frees and writes go on.
    const cn_status claimed = sm_claim_run(map, edit, n_pages, &first);
    cn_status status = CN_OK;
    if (claimed == CN_OK) {
        uint8_t key[STAGED_KEY], val[8];
        base_put_le64(val, n_pages);
        status = bt_put(map->pool, map, edit, &meta->tree, staged_key(key, owner, build, first, 3), (cn_slice){val, 8},
                        BT_PUT_UPSERT, nullptr);
        // The row and the bits change in one edit, so a checkpoint captures both or neither.
        if (status == CN_OK) sm_claim_commit(map, edit);
    }
    status = edit_close(meta, map, edit, status);
    if (status == CN_OK && claimed == CN_OK) *first_page = first;
    return status == CN_OK ? claimed : status;
}

struct rows {
    uint32_t n;
    uint8_t keys[BT_STEP_ROWS][STAGED_KEY];
    uint64_t vals[BT_STEP_ROWS];
};

static cn_status rows_read(struct bt_meta *meta, struct sm *map, cn_slice prefix, uint32_t max, struct rows *out)
{
    bt_cursor cursor;
    out->n = 0;
    cn_status status = bt_seek(&cursor, map->pool, map, &meta->tree, prefix, BT_GE);
    while (status == CN_OK && out->n < max) {
        cn_slice key, val;
        bool lob = false;
        status = bt_entry(&cursor, &key, &val, &lob);
        if (status != CN_OK || key.len < prefix.len || memcmp(key.ptr, prefix.ptr, prefix.len) != 0) break;
        if (key.len != STAGED_KEY || val.len != 8 || lob) {
            sm_corruption_seen(map, 0);
            status = CN_ERR_CORRUPT_PAGE;
            break;
        }
        memcpy(out->keys[out->n], key.ptr, STAGED_KEY);
        out->vals[out->n++] = base_le64(val.ptr);
        status = bt_next(&cursor);
    }
    bt_cursor_close(&cursor);
    return status == CN_EOF ? CN_OK : status;
}

cn_status bt_meta_stage_trim(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner, uint64_t build,
                             uint64_t first_page, uint32_t used, struct sch_wait_desc *wait)
{
    struct rows rows;
    uint8_t key[STAGED_KEY];
    cn_slice staged = staged_key(key, owner, build, first_page, 3);
    CN_TRY(rows_read(meta, map, staged, 1, &rows));
    if (rows.n == 0 || used >= rows.vals[0]) return CN_OK;
    uint64_t n = rows.vals[0];
    // The tail was never written, so it has no frame.
    bool detached = buf_pages_detach(map->pool, map->slot, first_page + used, n - used);
    CN_ASSERT(detached);
    CN_TRY(edit_open(map, edit, step_pages(meta, map, 2), SM_RELEASE, wait));
    cn_status status = sm_pin_leaf(map, edit, first_page);
    if (status == CN_OK && used == 0) {
        status = row_del(meta, map, edit, staged);
    } else if (status == CN_OK) {
        uint8_t val[8];
        base_put_le64(val, used);
        status = bt_put(map->pool, map, edit, &meta->tree, staged, (cn_slice){val, 8}, BT_PUT_UPSERT, nullptr);
    }
    if (status == CN_OK) sm_clear_run(map, edit, first_page + used, n - used);
    return edit_close(meta, map, edit, status);
}

cn_status bt_meta_publish(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner)
{
    uint8_t key[ROW_KEY];
    const uint8_t published = 1;
    return bt_put(map->pool, map, edit, &meta->tree, row_key(key, KS_OWNER, owner, 0, 1), (cn_slice){&published, 1},
                  BT_PUT_UPSERT, nullptr);
}

cn_status bt_meta_retire_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner,
                              uint32_t max_rows, struct sch_wait_desc *wait, bool *done)
{
    struct rows rows;
    uint8_t prefix[STAGED_KEY];
    *done = false;
    max_rows = max_rows < BT_EDIT_ROWS ? max_rows : BT_EDIT_ROWS;
    CN_TRY(rows_read(meta, map, staged_key(prefix, owner, 0, 0, 1), max_rows, &rows));
    CN_TRY(edit_open(map, edit, step_pages(meta, map, 2 * (rows.n + 1)), SM_RELEASE, wait));
    // Rows only: the tree or entry that the publication linked owns the pages.
    cn_status status = rows_del(meta, map, edit, rows.keys[0], STAGED_KEY, rows.n);
    if (status == CN_OK && rows.n < max_rows) {
        status = row_del(meta, map, edit, row_key(prefix, KS_OWNER, owner, 0, 1));
        *done = status == CN_OK || status == CN_EOF;
        status = status == CN_EOF ? CN_OK : status;
    }
    return edit_close(meta, map, edit, status);
}

cn_status bt_meta_rows_delete(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, const uint8_t *keys,
                              uint32_t len, uint32_t n, struct sch_wait_desc *wait)
{
    CN_ASSERT(n <= BT_EDIT_ROWS);
    CN_TRY(edit_open(map, edit, step_pages(meta, map, 2 * n), SM_MAINTENANCE, wait));
    return edit_close(meta, map, edit, rows_del(meta, map, edit, keys, len, n));
}

/* One run of a staged or freed: its frames go, then its row and bits are changed in one edit; CN_ERR_BUSY if a frame of
 * it is pinned or in I/O. */
static cn_status run_release(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, cn_slice key, uint64_t first,
                             uint64_t n, struct sch_wait_desc *wait)
{
    // A cursor that saved a reference into the run re-seeks, and a frame it makes now fails the detach.
    sm_release_gen_advance(map);
    if (!buf_pages_detach(map->pool, map->slot, first, n)) return CN_ERR_BUSY;
    CN_TRY(edit_open(map, edit, step_pages(meta, map, 2), SM_RELEASE, wait));
    cn_status status = sm_pin_leaf(map, edit, first);
    if (status == CN_OK) status = row_del(meta, map, edit, key);
    if (status == CN_OK) sm_clear_run(map, edit, first, n);
    return edit_close(meta, map, edit, status);
}

static cn_status reclaim_rows(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, cn_slice prefix,
                              uint32_t max_runs, struct sch_wait_desc *wait, bool *done)
{
    struct rows rows;
    *done = false;
    max_runs = max_runs < BT_STEP_ROWS ? max_runs : BT_STEP_ROWS;
    CN_TRY(rows_read(meta, map, prefix, max_runs, &rows));
    if (rows.n == 0) *done = true;
    for (uint32_t i = 0; i < rows.n; i++) {
        uint64_t first = get_be(rows.keys[i] + 18, 8);
        // Callers loop until the owner is empty, and a lone worker ends a write in flight only by waiting for it.
        cn_status status;
        while ((status = run_release(meta, map, edit, (cn_slice){rows.keys[i], STAGED_KEY}, first, rows.vals[i],
                                     wait)) == CN_ERR_BUSY)
            buf_pages_detach_wait(map->pool, map->slot, first, rows.vals[i]);
        CN_TRY(status);
    }
    return CN_OK;
}

cn_status bt_meta_reclaim_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner,
                               uint32_t max_runs, struct sch_wait_desc *wait, bool *done)
{
    uint8_t prefix[STAGED_KEY];
    return reclaim_rows(meta, map, edit, staged_key(prefix, owner, 0, 0, 1), max_runs, wait, done);
}

cn_status bt_meta_reclaim_build_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner,
                                     uint64_t build, uint32_t max_runs, struct sch_wait_desc *wait, bool *done)
{
    uint8_t prefix[STAGED_KEY];
    return reclaim_rows(meta, map, edit, staged_key(prefix, owner, build, 0, 2), max_runs, wait, done);
}

void bt_meta_reclaim_all(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t owner)
{
    for (bool done = false; !done;)
        if (bt_meta_reclaim_step(meta, map, edit, owner, BT_STEP_ROWS, nullptr, &done) != CN_OK) return;
}

/* The smallest owner that has a row of the tag, UINT64_MAX if none. */
static cn_status first_owner(struct bt_meta *meta, struct sm *map, uint32_t tag, uint64_t *owner)
{
    bt_cursor cursor;
    uint8_t prefix[ROW_KEY];
    *owner = UINT64_MAX;
    cn_status status = bt_seek(&cursor, map->pool, map, &meta->tree, row_key(prefix, tag, 0, 0, 0), BT_GE);
    cn_slice key, val;
    bool lob = false;
    if (status == CN_OK) status = bt_entry(&cursor, &key, &val, &lob);
    if (status == CN_OK && key.len >= 2 && get_be(key.ptr, 2) == tag) {
        if (key.len == (tag == KS_STAGED ? STAGED_KEY : ROW_KEY - 8)) {
            *owner = get_be(key.ptr + 2, 8);
        } else {
            sm_corruption_seen(map, 0);
            status = CN_ERR_CORRUPT_PAGE;
        }
    }
    bt_cursor_close(&cursor);
    return status == CN_EOF ? CN_OK : status;
}

cn_status bt_meta_sweep_step(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t floor, uint64_t end,
                             struct sch_wait_desc *wait, bool *done)
{
    uint64_t staged = 0, published = 0;
    bool gone = false;
    *done = false;
    CN_TRY(first_owner(meta, map, KS_STAGED, &staged));
    CN_TRY(first_owner(meta, map, KS_OWNER, &published));
    // An owner before the first published one is unpublished, and below the floor nobody can publish it any more.
    if (staged < floor && staged < published)
        return bt_meta_reclaim_step(meta, map, edit, staged, BT_STEP_ROWS, wait, &gone);
    if (published < end) return bt_meta_retire_step(meta, map, edit, published, BT_STEP_ROWS, wait, &gone);
    *done = true;
    return CN_OK;
}

struct freed {
    uint8_t key[ROW_KEY];
    struct fmt_freed_row row;
    bool valid;
};

static cn_status freed_read(struct bt_meta *meta, struct sm *map, cn_slice from, bool after, struct freed *out,
                            bool *found)
{
    bt_cursor cursor;
    *found = false;
    cn_status status = bt_seek(&cursor, map->pool, map, &meta->tree, from, after ? BT_GT : BT_GE);
    cn_slice key, val;
    bool lob = false;
    if (status == CN_OK) status = bt_entry(&cursor, &key, &val, &lob);
    bt_cursor_close(&cursor);
    if (status == CN_EOF) return CN_OK;
    CN_TRY(status);
    if (key.len < 2 || get_be(key.ptr, 2) != KS_FREED) return CN_OK;
    *found = true;
    base_cursor src = {val.ptr, val.ptr + val.len};
    out->valid = key.len == ROW_KEY && !lob && fmt_freed_row_decode(&src, &out->row) && src.p == src.end;
    memcpy(out->key, key.ptr, key.len < ROW_KEY ? key.len : ROW_KEY);
    // A first write generation of 0 or past the row's epoch would release pages that a view still reaches.
    uint64_t epoch = get_be(out->key + 2, 8);
    if (out->valid && (out->row.write_gen == 0 || out->row.write_gen > epoch)) out->valid = false;
    if (!out->valid) sm_corruption_seen(map, 0);
    return CN_OK;
}

/* Whether a view or durable pin with an epoch in [write_gen, epoch) can still reach the run. */
static bool view_holds(const uint64_t *views, uint32_t n, uint64_t write_gen, uint64_t epoch)
{
    uint32_t low = 0, high = n;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (views[mid] < write_gen) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low < n && views[low] < epoch;
}

/* A freed large value is released from its end, at most 64 data pages and the index pages they empty per step. The row
 * is shortened, or deleted with the root. Each page's SM_LEAF is pinned as the target in turn. */
static cn_status lob_release(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, const struct freed *frd,
                             struct sch_wait_desc *wait, bool *gone)
{
    struct lob_tail tail;
    // A read failure leaves the value allocated until a later step reads it. Nothing halts.
    if (lob_release_plan(map->pool, map, &frd->row.lob, &tail) != CN_OK) return CN_ERR_BUSY;
    sm_release_gen_advance(map);
    uint32_t leaves = 1;
    for (uint32_t i = 0; i < tail.n_pages; i++) {
        if (!buf_pages_detach(map->pool, map->slot, tail.pages[i], 1)) return CN_ERR_BUSY;
        leaves += i > 0 && tail.pages[i] / FMT_SM_LEAF_PAGES != tail.pages[i - 1] / FMT_SM_LEAF_PAGES;
    }
    CN_TRY(edit_open(map, edit, step_pages(meta, map, leaves + 1), SM_RELEASE, wait));
    cn_slice key = {frd->key, ROW_KEY};
    cn_status status = sm_pin_leaf(map, edit, tail.pages[0]);
    if (status == CN_OK && tail.new_len == 0) {
        status = row_del(meta, map, edit, key);
    } else if (status == CN_OK) {
        struct fmt_freed_row row = frd->row;
        row.lob.len = tail.new_len;
        uint8_t val[FREED_VAL_MAX];
        base_wcursor out = {val, val + sizeof val};
        bool encoded = fmt_freed_row_encode(&row, &out);
        CN_ASSERT(encoded);
        status = bt_put(map->pool, map, edit, &meta->tree, key, (cn_slice){val, (uint64_t)(out.p - val)}, BT_PUT_UPSERT,
                        nullptr);
    }
    for (uint32_t i = 0; status == CN_OK && i < tail.n_pages; i++) {
        status = sm_pin_leaf(map, edit, tail.pages[i]);
        if (status == CN_OK) sm_clear_run(map, edit, tail.pages[i], 1);
    }
    if (status == CN_OK && tail.new_len == 0) atomic_fetch_sub_explicit(&meta->freed_rows, 1, memory_order_relaxed);
    *gone = tail.new_len == 0;
    return edit_close(meta, map, edit, status);
}

static_assert(BT_RELEASE_KEY == ROW_KEY);

cn_status bt_meta_release_from(struct bt_meta *meta, struct sm *map, struct sm_edit *edit, uint64_t durable_epoch,
                               const uint64_t *view_epochs, uint32_t n_views, uint32_t max_runs,
                               struct bt_release_pos *at, struct sch_wait_desc *wait)
{
    struct freed frd;
    uint8_t from[ROW_KEY];
    cn_slice pos = row_key(from, KS_FREED, 0, 0, 0);
    bool after = false, found = true;
    const struct bt_release_pos start = *at;
    if (at->set) {
        memcpy(from, at->key, ROW_KEY);
        pos.len = ROW_KEY;
        after = !at->again;
    }
    at->set = at->again = false;
    for (uint32_t done = 0; done < max_runs && found; done++) {
        cn_status status = freed_read(meta, map, pos, after, &frd, &found);
        if (status != CN_OK) {
            // A step that waits is called again from where it began.
            if (status == CN_WAIT) *at = start;
            return status;
        }
        if (!found) break;
        memcpy(from, frd.key, ROW_KEY);
        pos = (cn_slice){from, ROW_KEY};
        after = true;
        uint64_t epoch = get_be(frd.key + 2, 8);
        // Rows are in epoch order, so the first one that a root slot can still reach ends the pass.
        if (epoch > durable_epoch) break;
        // The next step starts after the rows this one looked at, so held rows in front never stall the ones behind.
        memcpy(at->key, from, ROW_KEY);
        at->set = done + 1 == max_runs;
        if (!frd.valid || view_holds(view_epochs, n_views, frd.row.write_gen, epoch)) continue;
        if (frd.row.kind == FMT_FREED_RUN) {
            status =
                run_release(meta, map, edit, (cn_slice){frd.key, ROW_KEY}, frd.row.start_page, frd.row.n_pages, wait);
            if (status == CN_OK) atomic_fetch_sub_explicit(&meta->freed_rows, 1, memory_order_relaxed);
        } else {
            bool gone = false;
            status = lob_release(meta, map, edit, &frd, wait, &gone);
            // A large value shortened by one step continues at the next one.
            if (status == CN_OK && !gone) {
                at->set = at->again = true;
                return CN_OK;
            }
        }
        if (status == CN_WAIT) *at = start;
        // A busy run is skipped and retried at the next pass, and later rows go on.
        if (status != CN_OK && status != CN_ERR_BUSY) return status;
    }
    return CN_OK;
}
