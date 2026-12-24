/* Edits at the space limit on os_sim, at max_file_bytes and on a nearly full volume: inserts, deletes, a left trim
 * that frees many large values, a large-value install and a drain splice, each with its pending-free buffer near
 * full, either fail with CN_ERR_DISK_FULL before their first change or complete with their flushes; writes never halt.
 */
#include "bt_test.h"
#include "os_sim.h"

enum : uint32_t {
    MAIN_ID = 96,
    BASE_ID = 98,
    TRIM_ID = 99,
    KEY_BYTES = 256,
    SEEDED = 300,
    BASE_ROWS = 1000,
    TRIM_LOBS = 1200,
    TRIM_PLAN = 12,
    JUNK_PAGES = 3000,
    JUNK_MAX = 8192,
    ROOM = 400,
    NEAR_FULL = 72,
    MARGIN = 64,
    LOB_BYTES = 60000,
    ROUNDS_MAX = 200,
    QUIET = 3,
    OWNERS_MAX = 64,
    STAGE_PAGES = 4096,
};

enum kind : uint32_t { K_INSERT, K_DELETE, K_TRIM, K_LOB, K_SPLICE, KINDS };

static const char *const kind_names[KINDS] = {"insert", "delete", "trim", "lob", "splice"};

static struct reserve_state {
    struct bt_test t;
    bt_tree main, base, trim;
    uint64_t junk[JUNK_MAX];
    uint64_t junk_gen;
    uint32_t n_junk, junk_used;
    uint32_t junk_freed;
    uint64_t next_put, next_del;
    uint64_t rows_before;
    uint64_t setup_pages;
    cn_status late;
    uint32_t n_owners;
    struct {
        uint64_t id;
        bool published;
    } owners[OWNERS_MAX];
    /* staged values and spliced leaves wait for an edit that the space refused */
    uint64_t lob_owner, splice_owner;
    uint8_t lob_val[32];
    uint32_t lob_len, n_cells;
    fmt_pref old[2];
    bool near_turn, edit_refused, edit_done;
    enum kind kind;
    uint32_t done[KINDS], refused[KINDS], near_full[KINDS];
} state;

static buf_pool *pool_of(void)
{
    return bt_test_pool(&state.t);
}

static bool reserve_start(uint64_t max_file_bytes)
{
    os_sim_reset(1);
    struct bt_test *test = &state.t;
    if (bt_test_start(test, 1, 0) != CN_OK) return false;
    // bt_test_start opens without a limit. The new database has nothing yet, so it opens again with one.
    sm_close(test->s.sm);
    if (sm_open(test->s.base.runtime, pool_of(), test->s.base.sch, &test->s.gate, test->s.file.slot, test->s.file.file,
                &test->s.root, max_file_bytes, &test->s.sm) != CN_OK)
        return false;
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    bt_meta_init(&test->meta, test->s.sm, &empty, 0);
    return true;
}

static bool not_halted(void)
{
    struct buf_file_stats stats;
    buf_file_stats(pool_of(), state.t.s.file.slot, &stats);
    return stats.halted == CN_OK;
}

static int key_order(cn_slice lhs, cn_slice rhs)
{
    size_t len = lhs.len < rhs.len ? lhs.len : rhs.len;
    int cmp = len == 0 ? 0 : memcmp(lhs.ptr, rhs.ptr, len);
    return cmp != 0 ? cmp : (lhs.len < rhs.len ? -1 : lhs.len > rhs.len);
}

static cn_slice main_key(uint8_t *buf, uint64_t id)
{
    return bt_test_key(buf, id, 100, 0);
}

/* Allocates n pages that nothing links, in edits of at most 1,000. */
static cn_status junk_fill(uint32_t n)
{
    struct sm_edit *edit = &state.t.s.edit;
    state.junk_gen = buf_epoch(pool_of(), state.t.s.file.slot);
    while (n > 0 && state.n_junk < JUNK_MAX) {
        uint32_t take = n < 1000 ? n : 1000;
        take = take < JUNK_MAX - state.n_junk ? take : JUNK_MAX - state.n_junk;
        memset(edit, 0, sizeof *edit);
        CN_TRY(sm_reserve_pages(state.t.s.sm, edit, take + sm_test_extra(&state.t.s), SM_ORDINARY));
        for (uint32_t i = 0; i < take; i++) state.junk[state.n_junk++] = sm_alloc(state.t.s.sm, edit, 0);
        sm_unreserve_pages(state.t.s.sm, edit);
        n -= take;
    }
    return CN_OK;
}

/* Frees unlinked pages until pending holds upto entries: the even slots of the pool first, then the odd ones, so no two
 * merge. */
static void junk_free(uint32_t upto)
{
    struct sm_edit *edit = &state.t.s.edit;
    const uint32_t half = (state.n_junk + 1) / 2;
    while (sm_pending_count(edit) < upto && state.junk_used < state.n_junk) {
        uint32_t slot = state.junk_used++;
        sm_free(edit, state.junk[slot < half ? 2 * slot : 2 * (slot - half) + 1], 1, state.junk_gen);
        state.junk_freed++;
    }
}

/* Reserves as the Edits rule does, for ops operations and ops + 2 flushes. A refusal must leave the map as it was. */
static cn_status edit_open(const bt_tree *tree, uint32_t ops, enum sm_class cls)
{
    struct bt_test *test = &state.t;
    struct sm *map = test->s.sm;
    struct sm_edit *edit = &test->s.edit;
    const uint64_t free_pages = map->free_pages, reserved = map->reserved, file_pages = map->file_pages;
    const fmt_pref meta_root = test->meta.tree.ref.root;
    memset(edit, 0, sizeof *edit);
    CN_TRY(sch_edit_begin(test->s.base.sch, &test->s.gate, &test->wait));
    uint32_t pages = ops * bt_op_pages(tree, map) + (ops + 2) * bt_op_pages(&test->meta.tree, map);
    cn_status status = sm_reserve_pages(map, edit, pages, cls);
    if (status != CN_OK) {
        sch_edit_end(test->s.base.sch, &test->s.gate);
        bool same = map->free_pages == free_pages && map->reserved == reserved && map->file_pages == file_pages &&
                    bt_test_pref_eq(test->meta.tree.ref.root, meta_root) && !edit->changed && edit->reserved == 0 &&
                    edit->slot == 0 && edit->alloc_leaf == nullptr && sm_pending_count(edit) == 0;
        if (status != CN_ERR_DISK_FULL || !same) state.late = status == CN_ERR_DISK_FULL ? CN_ERR_ARGUMENT : status;
        state.edit_refused = true;
        return status;
    }
    state.rows_before = bt_meta_freed_rows(&test->meta);
    state.junk_freed = 0;
    if (state.near_turn) junk_free(SM_PENDING_FLUSH_AT);
    return CN_OK;
}

/* Between two operations of an edit, flushes as its caller does. */
static cn_status edit_between(void)
{
    struct sm_edit *edit = &state.t.s.edit;
    return sm_pending_count(edit) > SM_PENDING_FLUSH_AT ? bt_meta_flush_frees(&state.t.meta, state.t.s.sm, edit)
                                                        : CN_OK;
}

/* Fills the buffer near full for the edit whose turn it is, flushes, and halts on any failure after the reservation. */
static cn_status edit_close(cn_status status)
{
    struct bt_test *test = &state.t;
    struct sm_edit *edit = &test->s.edit;
    if (status == CN_OK && state.near_turn) junk_free(NEAR_FULL);
    state.near_full[state.kind] += status == CN_OK && sm_pending_count(edit) >= NEAR_FULL;
    if (status == CN_OK) status = bt_meta_flush_frees(&test->meta, test->s.sm, edit);
    if (status != CN_OK) {
        state.late = status;
        if (edit->changed) buf_file_halt(pool_of(), test->s.file.slot, status);
    } else if (sm_pending_count(edit) != 0 || bt_meta_freed_rows(&test->meta) < state.rows_before + state.junk_freed) {
        state.late = CN_ERR_ARGUMENT;
    }
    state.edit_done = status == CN_OK;
    sm_unreserve_pages(test->s.sm, edit);
    sch_edit_end(test->s.base.sch, &test->s.gate);
    return status;
}

/* Retires a published owner or reclaims an unpublished one. One that the space refuses waits for the end. */
static void owner_settle(uint64_t owner, bool published)
{
    struct bt_test *test = &state.t;
    cn_status status = CN_OK;
    bool done = false;
    for (uint32_t i = 0; i < 256 && status == CN_OK && !done; i++)
        status = published
                     ? bt_meta_retire_step(&test->meta, test->s.sm, &test->s.edit, owner, 16, &test->wait, &done)
                     : bt_meta_reclaim_step(&test->meta, test->s.sm, &test->s.edit, owner, 16, &test->wait, &done);
    if (status == CN_ERR_DISK_FULL && state.n_owners < OWNERS_MAX) {
        state.owners[state.n_owners].id = owner;
        state.owners[state.n_owners++].published = published;
    } else if (status != CN_OK || !done) {
        state.late = status != CN_OK ? status : CN_ERR_BUSY;
    }
}

static cn_status op_insert(void)
{
    static uint8_t kbuf[KEY_BYTES], vbuf[900];
    CN_TRY(edit_open(&state.main, 2, SM_ORDINARY));
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < 2 && status == CN_OK; i++) {
        if (i > 0) status = edit_between();
        if (status == CN_OK)
            status = bt_put(pool_of(), state.t.s.sm, &state.t.s.edit, &state.main, main_key(kbuf, state.next_put + i),
                            bt_test_val(vbuf, state.next_put + i, 0, sizeof vbuf), BT_PUT_UPSERT, nullptr);
    }
    CN_TRY(edit_close(status));
    state.next_put += 2;
    return CN_OK;
}

/* Two deletes from the left and a rebalance there: underfull leaves merge and free their pages. */
static cn_status op_delete(void)
{
    static uint8_t kbuf[KEY_BYTES];
    if (state.next_del + 2 > state.next_put) return CN_EOF;
    CN_TRY(edit_open(&state.main, 3, SM_MAINTENANCE));
    struct sm_edit *edit = &state.t.s.edit;
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < 2 && status == CN_OK; i++) {
        if (i > 0) status = edit_between();
        if (status == CN_OK)
            status = bt_del(pool_of(), state.t.s.sm, edit, &state.main, main_key(kbuf, state.next_del + i), nullptr);
    }
    if (status == CN_OK) status = edit_between();
    if (status == CN_OK)
        status = bt_rebalance(pool_of(), state.t.s.sm, edit, &state.main, main_key(kbuf, state.next_del + 1));
    CN_TRY(edit_close(status));
    state.next_del += 2;
    return CN_OK;
}

/* Once inserts are refused, takes the leftmost leaves of a tree of small large values. The step flushes at 79
 * pending. */
static cn_status op_trim(void)
{
    static struct bt_free_plan plan;
    if (state.refused[K_INSERT] == 0 || state.trim.ref.root.page_id == 0) return CN_EOF;
    CN_TRY(bt_free_tree_plan(&state.t.ctx, &state.trim, state.t.s.sm, TRIM_PLAN, &plan));
    cn_status status = edit_open(&state.trim, 2 + (plan.n_pages + plan.n_lobs) / 64, SM_MAINTENANCE);
    if (status == CN_OK) {
        bool done = false;
        status = edit_close(
            bt_free_tree_step(pool_of(), state.t.s.sm, &state.t.meta, &state.t.s.edit, &state.trim, &plan, &done));
    }
    bt_free_plan_drop(&plan);
    return status;
}

static cn_status lob_stage(uint64_t owner, uint64_t seed, uint32_t len, enum sm_class cls, uint8_t *val,
                           uint32_t *val_len)
{
    static struct lob_writer writer;
    static uint8_t chunk[20000];
    const struct lob_target target = {&state.t.ctx, &state.t.meta, state.t.s.sm, owner, state.t.s.file.slot};
    cn_status status = lob_write_begin(&writer, &target, FMT_TAG_STRING);
    writer.cls = cls;
    for (uint32_t off = 0; status == CN_OK && off < len;) {
        uint32_t n = len - off < sizeof chunk ? len - off : (uint32_t)sizeof chunk;
        memset(chunk, (int)(seed + off), n);
        status = lob_write(&writer, (cn_slice){chunk, n});
        off += n;
    }
    lob_loc loc;
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    if (status != CN_OK) {
        lob_write_abort(&writer);
        return status;
    }
    base_wcursor out = {val, val + 32};
    if (!fmt_lob_encode(&loc.lob, &out)) return CN_ERR_ARGUMENT;
    *val_len = (uint32_t)(out.p - val);
    return CN_OK;
}

static cn_status lob_next(void)
{
    uint64_t owner = bt_test_owner(&state.t);
    cn_status status = lob_stage(owner, owner, LOB_BYTES, SM_ORDINARY, state.lob_val, &state.lob_len);
    if (status == CN_OK) state.lob_owner = owner;
    if (status != CN_OK) owner_settle(owner, false);
    return status;
}

/* The staged value is installed over the old one in main, which goes to sm_free_lob, with its owner published, and the
 * next one is staged. After two installs the next one waits for a refused insert, whose reservation is the same. */
static cn_status op_lob(void)
{
    static uint8_t kbuf[KEY_BYTES];
    if (state.lob_owner == 0) return lob_next();
    if (state.done[K_LOB] >= 2 && state.refused[K_INSERT] == 0) return CN_EOF;
    CN_TRY(edit_open(&state.main, 2, SM_ORDINARY));
    struct sm_edit *edit = &state.t.s.edit;
    cn_status status = bt_put(pool_of(), state.t.s.sm, edit, &state.main, bt_test_key(kbuf, 1, 0, 0),
                              (cn_slice){state.lob_val, state.lob_len}, BT_PUT_LOB, nullptr);
    if (status == CN_OK) status = edit_between();
    if (status == CN_OK) status = bt_meta_publish(&state.t.meta, state.t.s.sm, edit, state.lob_owner);
    CN_TRY(edit_close(status));
    owner_settle(state.lob_owner, true);
    state.lob_owner = 0;
    cn_status staged = lob_next();
    return staged == CN_ERR_DISK_FULL ? CN_OK : staged;
}

static uint32_t rd16(const uint8_t *ptr)
{
    return (uint32_t)ptr[0] | (uint32_t)ptr[1] << 8;
}

static bool root_cell(const bt_tree *tree, uint32_t idx, uint8_t *buf, cn_slice *key, fmt_pref *child)
{
    buf_frame *frame = nullptr;
    if (buf_fix(pool_of(), state.t.s.file.slot, tree->ref.root, FMT_PAGE_INNER, tree->tree_id, BUF_SHARED, &frame) !=
        CN_OK)
        return false;
    const uint8_t *page = buf_data(frame);
    struct fmt_inner_cell cell = {0};
    base_cursor cur = {page + rd16(page + 32 + (size_t)2 * idx), page + FMT_PAGE_SIZE};
    bool decoded = idx < rd16(page + 28) && fmt_inner_cell_decode(&cur, &cell);
    if (decoded) {
        memcpy(buf, cell.key.ptr, cell.key.len);
        *key = (cn_slice){buf, cell.key.len};
        *child = cell.child;
    }
    buf_unfix(pool_of(), frame, BUF_SHARED);
    return decoded;
}

static struct bt_builder splice_bld;

static void splice_drop(void)
{
    bt_build_abort(&splice_bld);
    owner_settle(state.splice_owner, false);
    state.splice_owner = 0;
}

static struct fmt_inner_cell splice_cells[64];
static uint8_t splice_from[KEY_BYTES], splice_dst[KEY_BYTES];
static cn_slice splice_range[2];

/* The second and third leaves of the base are rebuilt with new values and staged. Their old pages are noted to be
 * freed. */
static cn_status splice_stage(uint32_t round)
{
    static uint8_t kbuf[KEY_BYTES], vbuf[200];
    cn_slice unused;
    fmt_pref last;
    if (!root_cell(&state.base, 1, splice_from, &splice_range[0], &state.old[0]) ||
        !root_cell(&state.base, 2, splice_dst, &unused, &state.old[1]) ||
        !root_cell(&state.base, 3, splice_dst, &splice_range[1], &last))
        return CN_ERR_ARGUMENT;
    state.splice_owner = bt_test_owner(&state.t);
    cn_status status = bt_build_begin(&splice_bld, &state.t.ctx, &state.t.meta, state.t.s.sm, state.splice_owner, 0,
                                      FMT_PAGE_LEAF_SLOTTED, 0, 0, BASE_ID, true);
    for (uint64_t id = 0; status == CN_OK && id < BASE_ROWS; id++) {
        cn_slice key = bt_test_key(kbuf, id, 0, 0);
        if (key_order(key, splice_range[0]) >= 0 && key_order(key, splice_range[1]) < 0)
            status = bt_build_add(&splice_bld, key, bt_test_val(vbuf, id, round, sizeof vbuf), false);
    }
    bt_tree built;
    if (status == CN_OK) status = bt_build_end(&splice_bld, &built);
    state.n_cells = status == CN_OK ? bt_build_take_cells(&splice_bld, splice_cells, 64) : 0;
    if (status != CN_OK) splice_drop();
    return status;
}

/* The staged leaves are spliced in and the old ones freed, with the reservation of a drain step's four operations, and
 * the next ones are staged. After two splices the next one waits for a refused delete, which reserves less. */
static cn_status op_splice(uint32_t round)
{
    if (state.splice_owner == 0) return splice_stage(round);
    if (state.done[K_SPLICE] >= 2 && state.refused[K_DELETE] == 0) return CN_EOF;
    CN_TRY(edit_open(&state.base, 4, SM_MAINTENANCE));
    struct sm_edit *edit = &state.t.s.edit;
    cn_status status = bt_splice(pool_of(), state.t.s.sm, edit, &state.base, splice_range[0], splice_range[1],
                                 splice_cells, state.n_cells);
    for (uint32_t i = 0; i < 2 && status == CN_OK; i++) sm_free(edit, state.old[i].page_id, 1, state.old[i].write_gen);
    if (status == CN_OK) status = edit_between();
    if (status == CN_OK) status = bt_meta_publish(&state.t.meta, state.t.s.sm, edit, state.splice_owner);
    CN_TRY(edit_close(status));
    bt_build_abort(&splice_bld);
    owner_settle(state.splice_owner, true);
    state.splice_owner = 0;
    cn_status staged = splice_stage(round);
    return staged == CN_ERR_DISK_FULL ? CN_OK : staged;
}

static cn_status op_run(enum kind kind, uint32_t round)
{
    switch (kind) {
    case K_INSERT: return op_insert();
    case K_DELETE: return op_delete();
    case K_TRIM: return op_trim();
    case K_LOB: return op_lob();
    default: return op_splice(round);
    }
}

static void setup_body(void *, uint32_t, int *failed)
{
    struct bt_test *test = &state.t;
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[900];
    const struct fmt_tree_ref empty = {.leaf_kind = FMT_PAGE_LEAF_SLOTTED};
    CN_CHECK(junk_fill(JUNK_PAGES) == CN_OK);
    bt_tree_init(&state.main, &empty, MAIN_ID, 0);
    for (state.next_put = 0; state.next_put < SEEDED; state.next_put++)
        CN_CHECK(bt_test_put(test, &state.main, main_key(kbuf, state.next_put),
                             bt_test_val(vbuf, state.next_put, 0, sizeof vbuf), BT_PUT_UPSERT) == CN_OK);
    CN_CHECK(state.main.ref.height == 3);
    uint8_t val[32];
    uint32_t val_len = 0;
    uint64_t owner = bt_test_owner(test);
    CN_CHECK(lob_stage(owner, 0, LOB_BYTES, SM_ORDINARY, val, &val_len) == CN_OK);
    CN_CHECK(bt_test_put(test, &state.main, bt_test_key(kbuf, 1, 0, 0), (cn_slice){val, val_len}, BT_PUT_LOB) == CN_OK);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    bt_tree_init(&state.trim, &empty, TRIM_ID, 0);
    owner = bt_test_owner(test);
    for (uint64_t id = 0; id < TRIM_LOBS; id++) {
        CN_CHECK(lob_stage(owner, id, FMT_INLINE_VALUE_MAX, SM_ORDINARY, val, &val_len) == CN_OK);
        CN_CHECK(bt_test_put(test, &state.trim, bt_test_key(kbuf, id, 200, 0), (cn_slice){val, val_len}, BT_PUT_LOB) ==
                 CN_OK);
    }
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    owner = bt_test_owner(test);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, test->s.sm, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, BASE_ID,
                            false) == CN_OK);
    for (uint64_t id = 0; id < BASE_ROWS; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, 200), false) == CN_OK);
    CN_CHECK(bt_build_end(&bld, &state.base) == CN_OK && state.base.ref.height == 2);
    CN_CHECK(bt_test_publish_owner(test, owner) == CN_OK);
    // Every free page of the file joins the unlinked ones. The room left is one growth, contiguous as staging needs.
    uint64_t over = sm_free_pages(test->s.sm), extra = 2ull * sm_test_extra(&test->s);
    CN_CHECK(over <= extra || junk_fill((uint32_t)(over - extra)) == CN_OK);
    bt_test_publish(test);
    CN_CHECK(buf_flush_gen(pool_of(), test->s.file.slot, buf_epoch(pool_of(), test->s.file.slot) - 1) == CN_OK);
}

static void fill_body(void *, uint32_t, int *failed)
{
    uint32_t quiet = 0;
    for (uint32_t round = 0; round < ROUNDS_MAX && quiet < QUIET; round++) {
        bool any = false;
        for (uint32_t kind = 0; kind < KINDS; kind++) {
            state.edit_refused = state.edit_done = false;
            state.kind = (enum kind)kind;
            state.near_turn = round < 2 || round % KINDS == kind;
            cn_status status = op_run((enum kind)kind, round);
            if (state.late != CN_OK || (status != CN_OK && status != CN_ERR_DISK_FULL && status != CN_EOF))
                printf("  round %u %s: %d, after the reservation %d\n", round, kind_names[kind], (int)status,
                       (int)state.late);
            CN_CHECK(state.late == CN_OK && (status == CN_OK || status == CN_ERR_DISK_FULL || status == CN_EOF));
            CN_CHECK(not_halted());
            state.done[kind] += state.edit_done;
            state.refused[kind] += status == CN_ERR_DISK_FULL && state.edit_refused;
            any = any || state.edit_done;
        }
        quiet = any ? 0 : quiet + 1;
        bt_test_publish(&state.t);
    }
    // Every kind completed an edit, one of them near full, and saw its reservation refused at the limit.
    CN_CHECK(quiet == QUIET);
    for (uint32_t kind = 0; kind < KINDS; kind++)
        CN_CHECK(state.done[kind] > 0 && state.near_full[kind] > 0 && state.refused[kind] > 0);
}

static bool main_reads(void)
{
    static bt_cursor cur;
    static uint8_t kbuf[KEY_BYTES];
    cn_status status = bt_seek(&cur, pool_of(), state.t.s.sm, &state.main, main_key(kbuf, state.next_del), BT_GE);
    bool ok = true;
    for (uint64_t id = state.next_del; ok && id < state.next_put; id++) {
        cn_slice key, val;
        bool lob = false;
        ok = status == CN_OK && bt_entry(&cur, &key, &val, &lob) == CN_OK && key_order(key, main_key(kbuf, id)) == 0;
        status = bt_next(&cur);
    }
    bt_cursor_close(&cur);
    return ok && status == CN_EOF;
}

static void after_body(void *, uint32_t, int *failed)
{
    struct bt_test *test = &state.t;
    static uint8_t kbuf[KEY_BYTES], vbuf[900];
    // Releases run at the limit, then the owners that the space refused settle, and an insert goes in again.
    for (uint32_t i = 0; i < 3; i++) bt_test_publish(test);
    CN_CHECK(bt_test_release(test) == CN_OK);
    if (state.lob_owner != 0) owner_settle(state.lob_owner, false);
    if (state.splice_owner != 0) splice_drop();
    uint32_t n = state.n_owners;
    state.n_owners = 0;
    for (uint32_t i = 0; i < n; i++) owner_settle(state.owners[i].id, state.owners[i].published);
    CN_CHECK(state.late == CN_OK && state.n_owners == 0);
    CN_CHECK(bt_test_put(test, &state.main, main_key(kbuf, state.next_put),
                         bt_test_val(vbuf, state.next_put, 0, sizeof vbuf), BT_PUT_UPSERT) == CN_OK);
    state.next_put++;
    CN_CHECK(main_reads() && state.base.ref.n_entries == BASE_ROWS);
    bt_test_publish(test);
    CN_CHECK(not_halted());
    CN_CHECK(buf_flush_gen(pool_of(), test->s.file.slot, buf_epoch(pool_of(), test->s.file.slot) - 1) == CN_OK);
}

static uint64_t volume_bytes(void)
{
    uint64_t db_bytes = 0, temp = 0;
    bool sized =
        os_file_size(state.t.s.file.file, &db_bytes) == CN_OK && os_file_size(state.t.temp_file.file, &temp) == CN_OK;
    return sized ? db_bytes + temp : 0;
}

/* With max_file_bytes 0 the volume takes one more growth step and MARGIN pages. Otherwise the file limit stops
 * growth. */
static void reserve_run(uint64_t max_file_bytes, int *failed)
{
    struct bt_test *test = &state.t;
    memset(&state, 0, sizeof state);
    CN_CHECK(reserve_start(max_file_bytes));
    bool ok = buf_test_run(&test->s.base, 1, setup_body, nullptr);
    if (ok && max_file_bytes == 0) {
        state.setup_pages = test->s.sm->file_pages;
        uint64_t step = state.setup_pages / 16 > 64 ? state.setup_pages / 16 : 64;
        os_sim_disk_limit(volume_bytes() + (step + MARGIN) * FMT_PAGE_SIZE);
    }
    ok =
        ok && buf_test_run(&test->s.base, 1, fill_body, nullptr) && buf_test_run(&test->s.base, 1, after_body, nullptr);
    os_sim_disk_limit(UINT64_MAX);
    bt_test_stop(test);
    CN_CHECK(ok);
}

CN_TEST(f_sm_edit_reserve_whole)
{
    reserve_run(0, failed);
    if (*failed) return;
    // The same setup, which os_sim repeats page for page, then a file limit ROOM pages above it.
    reserve_run((state.setup_pages + ROOM) * FMT_PAGE_SIZE, failed);
}

/* Drain, trim and purge stage as maintenance. Once ordinary writes have every page above the maintenance reserve, an
 * ordinary run is refused, while a maintenance run, a build and a large value still stage. */
static void stage_body(void *, uint32_t, int *failed)
{
    struct bt_test *test = &state.t;
    struct sm *map = test->s.sm;
    static struct bt_builder bld;
    static uint8_t kbuf[KEY_BYTES], vbuf[200];
    CN_CHECK(junk_fill(JUNK_MAX) == CN_ERR_DISK_FULL);
    while (junk_fill(1) == CN_OK) {
    }
    CN_CHECK(state.n_junk < JUNK_MAX && sm_file_pages(map) <= STAGE_PAGES);
    uint64_t owner = bt_test_owner(test), first = 0;
    struct sm_edit *edit = &test->s.edit;
    CN_CHECK(bt_meta_stage_run(&test->meta, map, edit, owner, 0, 64, SM_ORDINARY, &test->wait, &first) ==
             CN_ERR_DISK_FULL);
    CN_CHECK(bt_meta_stage_run(&test->meta, map, edit, owner, 0, 64, SM_MAINTENANCE, &test->wait, &first) == CN_OK &&
             first != 0);
    CN_CHECK(bt_build_begin(&bld, &test->ctx, &test->meta, map, owner, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, BASE_ID,
                            false) == CN_OK);
    bld.cls = SM_MAINTENANCE;
    for (uint64_t id = 0; id < 200; id++)
        CN_CHECK(bt_build_add(&bld, bt_test_key(kbuf, id, 0, 0), bt_test_val(vbuf, id, 0, sizeof vbuf), false) ==
                 CN_OK);
    CN_CHECK(bt_build_end(&bld, &state.base) == CN_OK && state.base.ref.n_entries == 200);
    uint8_t val[32];
    uint32_t val_len = 0;
    CN_CHECK(lob_stage(owner, 0, LOB_BYTES, SM_MAINTENANCE, val, &val_len) == CN_OK);
    // The drain publishes in a maintenance edit of its own.
    memset(edit, 0, sizeof *edit);
    CN_CHECK(sch_edit_begin(test->s.base.sch, &test->s.gate, &test->wait) == CN_OK);
    CN_CHECK(sm_reserve_pages(map, edit, 2 * bt_op_pages(&test->meta.tree, map), SM_MAINTENANCE) == CN_OK);
    CN_CHECK(bt_test_end(test, edit, bt_meta_publish(&test->meta, map, edit, owner)) == CN_OK);
    for (bool done = false; !done;)
        CN_CHECK(bt_meta_retire_step(&test->meta, map, edit, owner, 16, &test->wait, &done) == CN_OK);
    CN_CHECK(not_halted());
}

/* The file is at its limit with room for the edit but not for the run, in an epoch that has not copied the map yet. */
static void claim_full_body(void *, uint32_t, int *failed)
{
    struct bt_test *test = &state.t;
    struct sm *map = test->s.sm;
    CN_CHECK(junk_fill(JUNK_MAX) == CN_ERR_DISK_FULL);
    const uint64_t owner = bt_test_owner(test), room = 3ull * bt_op_pages(&test->meta.tree, map) + 32;
    CN_CHECK(map->free_pages > map->maint_reserve + room);
    while (map->free_pages > map->maint_reserve + room) CN_CHECK(junk_fill(1) == CN_OK);
    bt_test_publish(test);
    const uint64_t rows = bt_meta_freed_rows(&test->meta);
    uint64_t first = 0;
    CN_CHECK(bt_meta_stage_run(&test->meta, map, &test->s.edit, owner, 0, 64, SM_ORDINARY, &test->wait, &first) ==
             CN_ERR_DISK_FULL);
    CN_CHECK(first == 0 && not_halted() && sm_frees_held(map) == 0 && bt_meta_freed_rows(&test->meta) > rows);
    CN_CHECK(bt_meta_stage_run(&test->meta, map, &test->s.edit, owner, 0, 64, SM_MAINTENANCE, &test->wait, &first) ==
                 CN_OK &&
             first != 0);
}

CN_TEST(u_bt_stage_claim_full)
{
    struct bt_test *test = &state.t;
    memset(&state, 0, sizeof state);
    CN_CHECK(reserve_start((uint64_t)STAGE_PAGES * FMT_PAGE_SIZE));
    bool ok = buf_test_run(&test->s.base, 1, claim_full_body, nullptr);
    bt_test_stop(test);
    CN_CHECK(ok);
}

CN_TEST(u_bt_stage_maintenance)
{
    struct bt_test *test = &state.t;
    memset(&state, 0, sizeof state);
    CN_CHECK(reserve_start((uint64_t)STAGE_PAGES * FMT_PAGE_SIZE));
    bool ok = buf_test_run(&test->s.base, 1, stage_body, nullptr);
    bt_test_stop(test);
    CN_CHECK(ok);
}
