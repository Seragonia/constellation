/* The structure walk of one tree (CN_CHECK_PAGES): page checks, key bounds, entry and page counts, large values. */
#include <string.h>

#include "bt_internal.h"

enum : uint32_t {
    CK_DEPTH = FMT_TREE_HEIGHT_MAX + 1,
    CK_LOB_DEPTH = FMT_LOB_DEPTH_MAX + 2,
    CK_KEY = FMT_INNER_KEY_MAX + 2,
    CK_LOB_DATA = FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES,
    CK_LOB_FANOUT = CK_LOB_DATA / 16,
    CK_LOB_ENTRY_BYTES = 16,
};

enum ck_kind : uint8_t { CK_INNER, CK_LEAF };

struct ck_frame {
    fmt_pref pref;
    uint32_t level;
    uint32_t next;
    uint32_t n;
    uint32_t row; /* a packed leaf: the next row of block next */
    uint32_t lo_len, hi_len;
    uint8_t kind;
    bool entered, visited, has_lo, has_hi;
    uint8_t lo[CK_KEY], hi[CK_KEY];
};

struct ck_lob {
    fmt_pref pref;
    uint64_t base;
    uint64_t n_data;
    uint32_t level;
    uint32_t next, n;
    bool entered, visited;
};

struct ck_state {
    struct bt_tree tree;
    struct fmt_tree_ref ref;
    struct fmt_block block;
    struct ck_frame stack[CK_DEPTH];
    struct ck_lob lobs[CK_LOB_DEPTH];
    uint64_t entries, pages;
    uint32_t depth, lob_depth;
    bool started, counted, skipped, paused;
};
static_assert(sizeof(struct ck_state) <= BT_CHECK_BYTES);

struct ck_run {
    buf_pool *pool;
    struct sm *map;
    struct ck_state *st;
    bt_check_visit_fn *visit;
    bt_check_sink_fn *sink;
    void *ctx;
};

static uint64_t lob_span(uint32_t level)
{
    uint64_t span = 1;
    for (uint32_t i = 1; i < level; i++) span *= CK_LOB_FANOUT;
    return span;
}

static uint64_t lob_pages(uint64_t len)
{
    return len / CK_LOB_DATA + (len % CK_LOB_DATA != 0);
}

static cn_slice key_of(const uint8_t *buf, uint32_t len)
{
    return (cn_slice){buf, len};
}

static void key_store(uint8_t *dst, uint32_t *len, cn_slice key)
{
    memcpy(dst, key.ptr, key.len);
    *len = (uint32_t)key.len;
}

static bool in_range(const struct ck_frame *f, cn_slice key)
{
    if (f->has_lo && key_cmp(key, key_of(f->lo, f->lo_len)) < 0) return false;
    return !f->has_hi || key_cmp(key, key_of(f->hi, f->hi_len)) < 0;
}

static cn_status report(struct ck_run *run, uint8_t kind, uint64_t page, uint32_t level, cn_status status,
                        uint64_t expected, uint64_t found, cn_slice key)
{
    const struct bt_check_problem problem = {.kind = kind,
                                             .level = (uint8_t)level,
                                             .tree_id = run->st->tree.tree_id,
                                             .page = page,
                                             .status = status,
                                             .expected = expected,
                                             .found = found,
                                             .key = key};
    cn_status out = run->sink(run->ctx, &problem);
    if (out != CN_PENDING) return out;
    run->st->paused = true;
    return CN_OK;
}

static cn_status corrupt_at(struct ck_run *run, fmt_pref pref, uint32_t level, cn_status status)
{
    run->st->skipped = true;
    return report(run, BT_CHECK_CORRUPT, pref.page_id, level, status, 0, 0, (cn_slice){nullptr, 0});
}

static cn_status drop(struct ck_run *run, struct ck_frame *f, cn_status status)
{
    run->st->depth--;
    return corrupt_at(run, f->pref, f->level, status);
}

static cn_status drop_lob(struct ck_run *run, struct ck_lob *f, cn_status status)
{
    run->st->lob_depth--;
    return corrupt_at(run, f->pref, f->level, status);
}

static cn_status visit_page(struct ck_run *run, fmt_pref pref, uint32_t tree_id, bool *visited)
{
    if (*visited) return CN_OK;
    if (pref.page_id != 0) CN_TRY(run->visit(run->ctx, pref.page_id, tree_id));
    *visited = true;
    return CN_OK;
}

static cn_status fix_page(struct ck_run *run, fmt_pref pref, uint8_t type, uint32_t tree_id, uint32_t level,
                          buf_frame **out)
{
    CN_TRY(buf_fix(run->pool, run->map->slot, pref, type, tree_id, BUF_SHARED, out));
    if (frame_valid(*out, type, tree_id, level)) return CN_OK;
    buf_unfix(run->pool, *out, BUF_SHARED);
    *out = nullptr;
    return CN_ERR_CORRUPT_PAGE;
}

static cn_status fix_lob(struct ck_run *run, fmt_pref pref, uint8_t type, buf_frame **out)
{
    CN_TRY(buf_fix(run->pool, run->map->slot, pref, type, 0, BUF_SHARED, out));
    if (pg_level(buf_data(*out)) == 0) return CN_OK;
    buf_unfix(run->pool, *out, BUF_SHARED);
    *out = nullptr;
    return CN_ERR_CORRUPT_PAGE;
}

static cn_status check_key(struct ck_run *run, const struct ck_frame *f, cn_slice key, bool has_prev, cn_slice prev)
{
    if (has_prev && key_cmp(key, prev) <= 0)
        return report(run, BT_CHECK_ORDER, f->pref.page_id, f->level, CN_OK, 0, 0, key);
    if (!in_range(f, key)) return report(run, BT_CHECK_BOUND, f->pref.page_id, f->level, CN_OK, 0, 0, key);
    return CN_OK;
}

static cn_status enter_inner(struct ck_run *run, struct ck_frame *f)
{
    struct ck_state *st = run->st;
    CN_TRY(visit_page(run, f->pref, st->tree.tree_id, &f->visited));
    buf_frame *frame = nullptr;
    cn_status status = fix_page(run, f->pref, FMT_PAGE_INNER, st->tree.tree_id, f->level, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop(run, f, status);
    CN_TRY(status);
    const uint8_t *page = buf_data(frame);
    const uint32_t n = pg_n(page);
    struct fmt_inner_cell cell;
    cn_slice prev = {nullptr, 0};
    bool decoded = true;
    for (uint32_t j = 1; status == CN_OK && decoded && j < n; j++) {
        decoded = inner_cell(page, j, &cell);
        if (!decoded) break;
        status = check_key(run, f, cell.key, j > 1, prev);
        prev = cell.key;
    }
    buf_unfix(run->pool, frame, BUF_SHARED);
    if (status != CN_OK) return status;
    if (!decoded) return drop(run, f, CN_ERR_CORRUPT_PAGE);
    st->pages++;
    f->n = n;
    f->next = 0;
    f->entered = true;
    return CN_OK;
}

static cn_status packed_leaf(struct ck_run *run, const struct ck_frame *f, const uint8_t *page)
{
    struct ck_state *st = run->st;
    const struct fmt_keyspace_info *form = packed_form_of(st->tree.keyspace);
    if (form == nullptr) return CN_ERR_CORRUPT_PAGE;
    const uint32_t key_len = 8u * st->ref.key_cols;
    uint8_t prev[CK_KEY], key[CK_KEY];
    bool has_prev = false;
    for (uint32_t i = 0; i < pg_n(page); i++) {
        uint32_t off = 0, rows = 0, len = 0;
        if (!packed_block(page, i, &off, &rows, &len)) return CN_ERR_CORRUPT_PAGE;
        const base_cursor bytes = {page + off, page + off + len};
        CN_TRY(fmt_packed_block_decode(bytes, st->tree.keyspace, rows, st->ref.arity, st->ref.key_cols, form->has_value,
                                       &st->block, nullptr));
        st->entries += st->block.n_rows;
        for (uint32_t r = 0; r < st->block.n_rows; r++) {
            uint64_t cols[FMT_ARITY_MAX] = {0};
            for (uint32_t c = 0; c < st->ref.key_cols; c++) cols[c] = st->block.columns[c][r];
            key_of_columns(cols, st->ref.key_cols, key);
            CN_TRY(check_key(run, f, key_of(key, key_len), has_prev, key_of(prev, key_len)));
            memcpy(prev, key, key_len);
            has_prev = true;
        }
    }
    return CN_OK;
}

static cn_status slotted_leaf(struct ck_run *run, const struct ck_frame *f, const uint8_t *page)
{
    struct ck_state *st = run->st;
    uint8_t prev[CK_KEY];
    uint32_t prev_len = 0;
    bool has_prev = false;
    for (uint32_t i = 0; i < pg_n(page); i++) {
        struct fmt_leaf_cell cell;
        if (!leaf_cell(page, i, &cell) || cell.key.len > CK_KEY) return CN_ERR_CORRUPT_PAGE;
        st->entries++;
        CN_TRY(check_key(run, f, cell.key, has_prev, key_of(prev, prev_len)));
        key_store(prev, &prev_len, cell.key);
        has_prev = true;
    }
    return CN_OK;
}

static cn_status enter_leaf(struct ck_run *run, struct ck_frame *f)
{
    struct ck_state *st = run->st;
    CN_TRY(visit_page(run, f->pref, st->tree.tree_id, &f->visited));
    const uint8_t type = page_type_at(&st->tree, 0);
    buf_frame *frame = nullptr;
    cn_status status = fix_page(run, f->pref, type, st->tree.tree_id, 0, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop(run, f, status);
    CN_TRY(status);
    const uint8_t *page = buf_data(frame);
    status = type == FMT_PAGE_LEAF_PACKED ? packed_leaf(run, f, page) : slotted_leaf(run, f, page);
    f->n = pg_n(page);
    buf_unfix(run->pool, frame, BUF_SHARED);
    if (status == CN_ERR_CORRUPT_PAGE) return drop(run, f, status);
    CN_TRY(status);
    st->pages++;
    f->next = 0;
    f->row = 0;
    f->entered = true;
    return CN_OK;
}

static cn_status inner_next(struct ck_run *run, struct ck_frame *f)
{
    struct ck_state *st = run->st;
    if (f->next == f->n) {
        st->depth--;
        return CN_OK;
    }
    buf_frame *frame = nullptr;
    cn_status status = fix_page(run, f->pref, FMT_PAGE_INNER, st->tree.tree_id, f->level, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop(run, f, status);
    CN_TRY(status);
    const uint8_t *page = buf_data(frame);
    struct fmt_inner_cell cell, edge;
    bool ok = inner_cell(page, f->next, &cell);
    if (ok && f->next + 1 < f->n) ok = inner_cell(page, f->next + 1, &edge);
    if (ok) {
        struct ck_frame *child = &st->stack[st->depth];
        *child =
            (struct ck_frame){.pref = cell.child, .level = f->level - 1, .kind = f->level > 1 ? CK_INNER : CK_LEAF};
        if (f->next == 0) {
            child->has_lo = f->has_lo;
            key_store(child->lo, &child->lo_len, key_of(f->lo, f->lo_len));
        } else {
            child->has_lo = true;
            key_store(child->lo, &child->lo_len, cell.key);
        }
        if (f->next + 1 < f->n) {
            child->has_hi = true;
            key_store(child->hi, &child->hi_len, edge.key);
        } else {
            child->has_hi = f->has_hi;
            key_store(child->hi, &child->hi_len, key_of(f->hi, f->hi_len));
        }
        st->depth++;
        f->next++;
    }
    buf_unfix(run->pool, frame, BUF_SHARED);
    if (!ok) {
        st->depth--;
        return corrupt_at(run, f->pref, f->level, CN_ERR_CORRUPT_PAGE);
    }
    return CN_OK;
}

static bool lob_ref_valid(const struct fmt_lob *lob)
{
    return lob->len != 0 && lob->depth < FMT_LOB_DEPTH_MAX && (lob->depth != 0 || lob_pages(lob->len) == 1);
}

static void lob_push(struct ck_state *st, const struct fmt_lob *lob)
{
    st->lobs[st->lob_depth++] = (struct ck_lob){.pref = lob->root, .level = lob->depth, .n_data = lob_pages(lob->len)};
}

/* The next large value of a packed leaf, from block f->next and row f->row on: those of its values that are
 * references. */
static cn_status packed_next(struct ck_run *run, struct ck_frame *f)
{
    struct ck_state *st = run->st;
    const struct fmt_keyspace_info *form = packed_form_of(st->tree.keyspace);
    if (form == nullptr || !form->has_value) {
        st->depth--;
        return CN_OK;
    }
    buf_frame *frame = nullptr;
    cn_status status = fix_page(run, f->pref, FMT_PAGE_LEAF_PACKED, st->tree.tree_id, 0, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop(run, f, status);
    CN_TRY(status);
    const uint8_t *page = buf_data(frame);
    for (; f->next < f->n; f->next++, f->row = 0) {
        uint32_t off = 0, rows = 0, len = 0;
        bool ok = packed_block(page, f->next, &off, &rows, &len) &&
                  fmt_packed_block_decode((base_cursor){page + off, page + off + len}, st->tree.keyspace, rows,
                                          st->ref.arity, st->ref.key_cols, true, &st->block, nullptr) == CN_OK;
        for (; ok && f->row < st->block.n_rows; f->row++) {
            const struct fmt_value_ref *value = &st->block.values[f->row];
            if (value->tag != FMT_TAG_LOB_REF) continue;
            struct fmt_lob lob;
            base_cursor cur = {value->body.ptr, value->body.ptr + value->body.len};
            ok = fmt_lob_decode(&cur, &lob) && lob_ref_valid(&lob);
            if (!ok) break;
            f->row++;
            buf_unfix(run->pool, frame, BUF_SHARED);
            lob_push(st, &lob);
            return CN_OK;
        }
        if (!ok) {
            buf_unfix(run->pool, frame, BUF_SHARED);
            st->depth--;
            return corrupt_at(run, f->pref, f->level, CN_ERR_CORRUPT_PAGE);
        }
    }
    buf_unfix(run->pool, frame, BUF_SHARED);
    st->depth--;
    return CN_OK;
}

static cn_status leaf_next(struct ck_run *run, struct ck_frame *f)
{
    struct ck_state *st = run->st;
    if (page_type_at(&st->tree, 0) == FMT_PAGE_LEAF_PACKED) return packed_next(run, f);
    buf_frame *frame = nullptr;
    cn_status status = fix_page(run, f->pref, FMT_PAGE_LEAF_SLOTTED, st->tree.tree_id, 0, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop(run, f, status);
    CN_TRY(status);
    const uint8_t *page = buf_data(frame);
    for (uint32_t j = f->next; j < f->n; j++) {
        struct fmt_leaf_cell cell;
        if (!leaf_cell(page, j, &cell)) {
            buf_unfix(run->pool, frame, BUF_SHARED);
            st->depth--;
            return corrupt_at(run, f->pref, f->level, CN_ERR_CORRUPT_PAGE);
        }
        if (!cell.value_is_lob) continue;
        // The reference is the cell's last LOB_BYTES, as the writer and the maintenance read it. A delta cell has its
        // flag byte before it.
        struct fmt_lob lob;
        base_cursor cur = {cell.value.ptr + cell.value.len - LOB_BYTES, cell.value.ptr + cell.value.len};
        const bool ok = cell.value.len >= LOB_BYTES && fmt_lob_decode(&cur, &lob) && lob_ref_valid(&lob);
        f->next = j + 1;
        buf_unfix(run->pool, frame, BUF_SHARED);
        if (!ok) return corrupt_at(run, f->pref, f->level, CN_ERR_CORRUPT_PAGE);
        lob_push(st, &lob);
        return CN_OK;
    }
    buf_unfix(run->pool, frame, BUF_SHARED);
    st->depth--;
    return CN_OK;
}

static cn_status enter_lob(struct ck_run *run, struct ck_lob *f)
{
    struct ck_state *st = run->st;
    CN_TRY(visit_page(run, f->pref, 0, &f->visited));
    buf_frame *frame = nullptr;
    if (f->level == 0) {
        cn_status status = fix_lob(run, f->pref, FMT_PAGE_LOB_DATA, &frame);
        if (status == CN_ERR_CORRUPT_PAGE) return drop_lob(run, f, status);
        CN_TRY(status);
        buf_unfix(run->pool, frame, BUF_SHARED);
        st->pages += st->tree.tree_id == BT_TREE_ID_DELTA;
        st->lob_depth--;
        return CN_OK;
    }
    cn_status status = fix_lob(run, f->pref, FMT_PAGE_LOB_INDEX, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop_lob(run, f, status);
    CN_TRY(status);
    const uint8_t *page = buf_data(frame);
    const uint64_t remaining = f->n_data - f->base, span = lob_span(f->level);
    uint64_t need = remaining / span + (remaining % span != 0);
    need = need < CK_LOB_FANOUT ? need : CK_LOB_FANOUT;
    const uint32_t n = pg_n(page);
    const bool exact = n == need && pg_u16(page + HDR_FREE_AT) == FMT_PAGE_HDR_BYTES + CK_LOB_ENTRY_BYTES * n;
    buf_unfix(run->pool, frame, BUF_SHARED);
    if (!exact) {
        st->lob_depth--;
        st->skipped = true;
        return report(run, BT_CHECK_CORRUPT, f->pref.page_id, f->level, CN_ERR_CORRUPT_PAGE, need, n,
                      (cn_slice){nullptr, 0});
    }
    st->pages += st->tree.tree_id == BT_TREE_ID_DELTA;
    f->n = n;
    f->next = 0;
    f->entered = true;
    return CN_OK;
}

static cn_status lob_next(struct ck_run *run, struct ck_lob *f)
{
    struct ck_state *st = run->st;
    if (f->next == f->n) {
        st->lob_depth--;
        return CN_OK;
    }
    buf_frame *frame = nullptr;
    cn_status status = fix_lob(run, f->pref, FMT_PAGE_LOB_INDEX, &frame);
    if (status == CN_ERR_CORRUPT_PAGE) return drop_lob(run, f, status);
    CN_TRY(status);
    const uint8_t *pos = buf_data(frame) + FMT_PAGE_HDR_BYTES + (size_t)f->next * CK_LOB_ENTRY_BYTES;
    struct ck_lob *child = &st->lobs[st->lob_depth];
    *child = (struct ck_lob){.pref = {base_le64(pos), base_le64(pos + 8)},
                             .base = f->base + f->next * lob_span(f->level),
                             .n_data = f->n_data,
                             .level = f->level - 1};
    buf_unfix(run->pool, frame, BUF_SHARED);
    st->lob_depth++;
    f->next++;
    return CN_OK;
}

static cn_status step(struct ck_run *run)
{
    struct ck_state *st = run->st;
    if (st->lob_depth > 0) {
        struct ck_lob *f = &st->lobs[st->lob_depth - 1];
        return f->entered ? lob_next(run, f) : enter_lob(run, f);
    }
    struct ck_frame *f = &st->stack[st->depth - 1];
    if (f->kind == CK_INNER) return f->entered ? inner_next(run, f) : enter_inner(run, f);
    return f->entered ? leaf_next(run, f) : enter_leaf(run, f);
}

static cn_status totals(struct ck_run *run)
{
    struct ck_state *st = run->st;
    if (st->skipped) return CN_OK;
    if (st->entries != st->ref.n_entries)
        CN_TRY(report(run, BT_CHECK_COUNT, st->ref.root.page_id, 0, CN_OK, st->ref.n_entries, st->entries,
                      (cn_slice){nullptr, 0}));
    if (st->pages != st->ref.n_pages)
        CN_TRY(report(run, BT_CHECK_PAGES, st->ref.root.page_id, 0, CN_OK, st->ref.n_pages, st->pages,
                      (cn_slice){nullptr, 0}));
    return CN_OK;
}

static cn_status drive(struct ck_run *run, uint32_t budget, bool *done)
{
    struct ck_state *st = run->st;
    while ((st->depth > 0 || st->lob_depth > 0) && budget > 0) {
        cn_status status = step(run);
        if (status != CN_OK) return status;
        budget--;
        if (st->paused) {
            st->paused = false;
            return CN_PENDING;
        }
    }
    if (st->depth > 0 || st->lob_depth > 0) return CN_OK;
    if (!st->counted) {
        st->counted = true;
        CN_TRY(totals(run));
        if (st->paused) {
            st->paused = false;
            return CN_PENDING;
        }
    }
    *done = true;
    return CN_OK;
}

cn_status bt_check_tree(buf_pool *pool, struct sm *map, const struct fmt_tree_ref *ref, uint32_t tree_id,
                        uint16_t keyspace, uint32_t budget, struct bt_check *check, bt_check_visit_fn *visit,
                        bt_check_sink_fn *sink, void *ctx, bool *done)
{
    struct ck_state *st = (struct ck_state *)(void *)check->opaque;
    struct ck_run run = {pool, map, st, visit, sink, ctx};
    *done = false;
    if (budget == 0) return CN_ERR_ARGUMENT;
    if (!st->started) {
        st->started = true;
        st->ref = *ref;
        bt_tree_init(&st->tree, ref, tree_id, keyspace);
        if (ref->root.page_id != 0 && (ref->height == 0 || ref->height > FMT_TREE_HEIGHT_MAX)) {
            st->skipped = true;
            CN_TRY(report(&run, BT_CHECK_CORRUPT, ref->root.page_id, 0, CN_ERR_CORRUPT_PAGE, 0, 0,
                          (cn_slice){nullptr, 0}));
        } else if (ref->root.page_id != 0) {
            st->stack[0] = (struct ck_frame){
                .pref = ref->root, .level = ref->height - 1, .kind = ref->height > 1 ? CK_INNER : CK_LEAF};
            st->depth = 1;
        }
    }
    return drive(&run, budget, done);
}

cn_status bt_check_lob(buf_pool *pool, struct sm *map, const struct fmt_lob *lob, uint32_t budget,
                       struct bt_check *check, bt_check_visit_fn *visit, bt_check_sink_fn *sink, void *ctx, bool *done)
{
    struct ck_state *st = (struct ck_state *)(void *)check->opaque;
    struct ck_run run = {pool, map, st, visit, sink, ctx};
    *done = false;
    if (budget == 0) return CN_ERR_ARGUMENT;
    if (!st->started) {
        st->started = true;
        st->counted = true;
        if (lob->len == 0 || lob->depth >= FMT_LOB_DEPTH_MAX || (lob->depth == 0 && lob_pages(lob->len) != 1)) {
            st->skipped = true;
            CN_TRY(report(&run, BT_CHECK_CORRUPT, lob->root.page_id, lob->depth, CN_ERR_CORRUPT_PAGE, 0, 0,
                          (cn_slice){nullptr, 0}));
        } else {
            st->lobs[0] = (struct ck_lob){.pref = lob->root, .level = lob->depth, .n_data = lob_pages(lob->len)};
            st->lob_depth = 1;
        }
    }
    return drive(&run, budget, done);
}
