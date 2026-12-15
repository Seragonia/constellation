/* Bulk build: sorted entries or blocks fill leaves to the last byte, and each sealed page is written once, bottom-up,
 * into staged runs of the owner. An inner page keeps two cells back when it seals, so every one but the root has three
 * children. */
#include "bt_internal.h"
#include "bt_walk.h"

static const struct packed_form forms[] = {
    {FMT_KS_NODE, false, 0, 0},     {FMT_KS_NPROP, true, 1, 0},   {FMT_KS_OUT, false, 4, 1},
    {FMT_KS_IN, false, 4, 1},       {FMT_KS_EPROP, true, 0, 0},   {FMT_KS_LABEL, false, 0, 0},
    {FMT_KS_RTYPE, false, 0, 0},    {FMT_KS_SPOG, false, 4, 1},   {FMT_KS_POSG, false, 0, 0},
    {FMT_KS_OSPG, false, 4, 2},     {FMT_KS_GSPO, false, 0, 0},   {FMT_KS_ID2TERM, true, 0, 0},
    {FMT_KS_STATDELTA, true, 0, 0}, {FMT_KS_FT_POST, true, 0, 0}, {FMT_KS_FT_DOC, true, 0, 0},
    {FMT_KS_FT_STAT, true, 0, 0},
};

const struct packed_form *packed_form_of(uint16_t keyspace)
{
    for (uint32_t i = 0; i < sizeof forms / sizeof forms[0]; i++)
        if (forms[i].keyspace == keyspace) return &forms[i];
    return nullptr;
}

enum : uint32_t {
    KEY_SLOT = 528,
    LEVELS_MAX = MEM_SLAB_BYTES / PS,
    LEAF_AT = 0,
    DIR_AT = LEAF_AT + PS, /* packed: {len, n} of each block */
    SCRATCH_AT = DIR_AT + PS,
    KEYS_AT = SCRATCH_AT + PS, /* the separator of each level's open page */
    FIRST_AT = KEYS_AT + (LEVELS_MAX + 1) * KEY_SLOT,
    LAST_AT = FIRST_AT + KEY_SLOT,
    PREV_AT = LAST_AT + KEY_SLOT,
    BLOCK_AT = PREV_AT + KEY_SLOT,
    EDIT_AT = (BLOCK_AT + (uint32_t)sizeof(struct fmt_block) + 7) & ~7u,
    CELL_SLOT = 640,
    CELLS_MAX = MEM_SLAB_BYTES / CELL_SLOT,
    RUN_PAGES = 64,
    PACKED_HEAD = PACKED_DIR_AT,
};

static_assert(EDIT_AT + sizeof(struct sm_edit) <= MEM_SLAB_BYTES);

static uint8_t *at0(struct bt_builder *bld, uint32_t off)
{
    return (uint8_t *)bld->slabs[0].ptr + off;
}

static uint8_t *level_page(struct bt_builder *bld, uint32_t level)
{
    return (uint8_t *)bld->slabs[1].ptr + (size_t)(level - 1) * PS;
}

static cn_slice key_get(struct bt_builder *bld, uint32_t off)
{
    return (cn_slice){at0(bld, off) + 2, pg_u16(at0(bld, off))};
}

static void key_set(struct bt_builder *bld, uint32_t off, cn_slice key)
{
    pg_put16(at0(bld, off), (uint32_t)key.len);
    memmove(at0(bld, off) + 2, key.ptr, key.len);
}

cn_status bt_build_begin(struct bt_builder *bld, const struct run_ctx *ctx, struct bt_meta *meta, struct sm *map,
                         uint64_t owner, uint16_t keyspace, uint8_t leaf_kind, uint8_t arity, uint8_t key_cols,
                         uint32_t tree_id, bool leaves_only)
{
    memset(bld, 0, sizeof *bld);
    bool packed = leaf_kind == FMT_PAGE_LEAF_PACKED;
    if ((!packed && leaf_kind != FMT_PAGE_LEAF_SLOTTED) || (packed && packed_form_of(keyspace) == nullptr))
        return CN_ERR_ARGUMENT;
    *bld = (struct bt_builder){.ctx = ctx,
                               .meta = meta,
                               .sm = map,
                               .owner = owner,
                               .tree_id = tree_id,
                               .keyspace = keyspace,
                               .leaf_kind = leaf_kind,
                               .arity = arity,
                               .key_cols = key_cols,
                               .leaves_only = leaves_only};
    for (uint32_t i = 0; i < 2; i++) {
        cn_status status = mem_slab_get(ctx->runtime, ctx->account, &bld->slabs[i]);
        if (status != CN_OK) {
            bt_build_abort(bld);
            return status;
        }
        memset(bld->slabs[i].ptr, 0, MEM_SLAB_BYTES);
    }
    leaf_init(at0(bld, LEAF_AT));
    bld->started = true;
    return CN_OK;
}

/* Enough pages in the current run for need pages; a run's unused tail goes back first. Resumable after CN_WAIT. */
static cn_status pages_ensure(struct bt_builder *bld, uint32_t need)
{
    if (bld->run_pages - bld->run_used >= need) return CN_OK;
    struct sm_edit *edit = (struct sm_edit *)at0(bld, EDIT_AT);
    if (bld->run_used < bld->run_pages) {
        memset(edit, 0, sizeof *edit);
        CN_TRY(bt_meta_stage_trim(bld->meta, bld->sm, edit, bld->owner, bld->build, bld->run_first, bld->run_used,
                                  &bld->wait));
        bld->run_pages = bld->run_used;
    }
    uint64_t first = 0;
    memset(edit, 0, sizeof *edit);
    CN_TRY(bt_meta_stage_run(bld->meta, bld->sm, edit, bld->owner, bld->build, RUN_PAGES, (enum sm_class)bld->cls,
                             &bld->wait, &first));
    bld->run_first = first;
    bld->run_pages = RUN_PAGES;
    bld->run_used = 0;
    return CN_OK;
}

/* Writes image from byte 28 on into a new page of the run; the header before it is buf_new's. */
static cn_status page_write(struct bt_builder *bld, const uint8_t *image, uint8_t type, uint32_t level, fmt_pref *out)
{
    CN_ASSERT(bld->run_used < bld->run_pages);
    buf_frame *frame = nullptr;
    buf_pool *pool = bld->sm->pool;
    CN_TRY(buf_new(pool, bld->sm->slot, bld->run_first + bld->run_used++, type, bld->tree_id, &frame));
    uint8_t *data = buf_data(frame);
    memcpy(data + HDR_N_AT, image + HDR_N_AT, PS - HDR_N_AT);
    pg_put16(data + HDR_LEVEL_AT, level);
    *out = pg_pref(data);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    bld->n_pages++;
    return CN_OK;
}

static cn_status cell_push(struct bt_builder *bld, uint32_t level, struct fmt_inner_cell *cell);

static bool f64_less(uint64_t lhs, uint64_t rhs)
{
    double left, right;
    memcpy(&left, &lhs, 8);
    memcpy(&right, &rhs, 8);
    return left < right;
}

/* Two kinds that differ give kind 0, which never skips. */
static void summary_union(struct fmt_summary *acc, const struct fmt_summary *add, bool first)
{
    if (first || acc->kind != add->kind) {
        *acc = first ? *add : (struct fmt_summary){0};
        return;
    }
    bool lower = false, higher = false;
    switch (acc->kind) {
    case FMT_SUMMARY_INT:
        lower = (int64_t)add->min < (int64_t)acc->min;
        higher = (int64_t)add->max > (int64_t)acc->max;
        break;
    case FMT_SUMMARY_FLOAT:
        lower = f64_less(add->min, acc->min);
        higher = f64_less(acc->max, add->max);
        break;
    case FMT_SUMMARY_PREFIX:
        lower = add->min < acc->min;
        higher = add->max > acc->max;
        break;
    default: break;
    }
    if (lower) acc->min = add->min;
    if (higher) acc->max = add->max;
    acc->type_mask |= add->type_mask;
    acc->has_nan |= add->has_nan;
    acc->sig |= add->sig;
}

/* The rows and the summary union of an inner page's cells. */
static void page_totals(const uint8_t *page, uint64_t *rows, struct fmt_summary *sum)
{
    *rows = 0;
    *sum = (struct fmt_summary){0};
    for (uint32_t i = 0; i < pg_n(page); i++) {
        struct fmt_inner_cell cell;
        struct fmt_summary summary = {0};
        bool decoded = inner_cell(page, i, &cell);
        CN_ASSERT(decoded);
        base_cursor cur = {cell.summary.ptr, cell.summary.ptr + cell.summary.len};
        decoded = fmt_summary_decode(&cur, &summary);
        CN_ASSERT(decoded);
        *rows += cell.rows;
        summary_union(sum, &summary, i == 0);
    }
}

/* Writes level's open page and hands its cell to the level above. */
// NOLINTNEXTLINE(misc-no-recursion): one call per tree level
static cn_status inner_seal(struct bt_builder *bld, uint32_t level)
{
    const uint8_t *page = level_page(bld, level);
    fmt_pref pref;
    CN_TRY(page_write(bld, page, FMT_PAGE_INNER, level, &pref));
    struct fmt_summary sum;
    uint8_t sum_bytes[FMT_INNER_SUMMARY_MAX];
    struct fmt_inner_cell cell = {.child = pref, .key = key_get(bld, KEYS_AT + level * KEY_SLOT)};
    page_totals(page, &cell.rows, &sum);
    base_wcursor out = {sum_bytes, sum_bytes + sizeof sum_bytes};
    bool encoded = fmt_summary_encode(&sum, &out);
    CN_ASSERT(encoded);
    cell.summary = (cn_slice){sum_bytes, (uint64_t)(out.p - sum_bytes)};
    // The cell's key lives in the level's slot, which the page started next reuses: copy it out first.
    uint8_t key[KEY_BUF];
    memcpy(key, cell.key.ptr, cell.key.len);
    cell.key.ptr = key;
    return cell_push(bld, level + 1, &cell);
}

// NOLINTNEXTLINE(misc-no-recursion): one call per tree level
static cn_status cell_push(struct bt_builder *bld, uint32_t level, struct fmt_inner_cell *cell)
{
    CN_ASSERT(level < LEVELS_MAX);
    uint8_t *page = level_page(bld, level);
    if (level > bld->levels) {
        bld->levels = (uint8_t)level;
        inner_init(page, level);
    }
    uint32_t size =
        INNER_CELL_HEAD + (uint32_t)cell->key.len + (cell->summary.len == 0 ? 1 : (uint32_t)cell->summary.len);
    if (pg_n(page) > 0 && page_room(page, true) < size + 2) {
        // Two cells move to the next page, so the last page of a level never has fewer than three children.
        uint8_t moved[2][FMT_INNER_CELL_MAX];
        uint32_t n = pg_n(page);
        for (uint32_t i = 0; i < 2; i++) {
            struct fmt_inner_cell icell;
            base_wcursor out = {moved[i], moved[i] + FMT_INNER_CELL_MAX};
            bool copied = inner_cell(page, n - 2 + i, &icell) && fmt_inner_cell_encode(&icell, &out);
            CN_ASSERT(copied);
        }
        slots_truncate(page, n - 2, true);
        CN_TRY(inner_seal(bld, level));
        inner_init(page, level);
        for (uint32_t i = 0; i < 2; i++) {
            struct fmt_inner_cell icell;
            base_cursor src = {moved[i], moved[i] + FMT_INNER_CELL_MAX};
            bool decoded = fmt_inner_cell_decode(&src, &icell);
            CN_ASSERT(decoded);
            if (i == 0) {
                key_set(bld, KEYS_AT + level * KEY_SLOT, icell.key);
                icell.key = (cn_slice){nullptr, 0};
            }
            inner_insert(page, i, &icell);
        }
        CN_ASSERT(page_room(page, true) >= size + 2);
    }
    if (pg_n(page) == 0) {
        key_set(bld, KEYS_AT + level * KEY_SLOT, cell->key);
        struct fmt_inner_cell first = *cell;
        first.key = (cn_slice){nullptr, 0};
        inner_insert(page, 0, &first);
    } else {
        inner_insert(page, pg_n(page), cell);
    }
    return CN_OK;
}

static cn_status leaf_seal(struct bt_builder *bld);

cn_status bt_build_child(struct bt_builder *bld, struct fmt_inner_cell cell)
{
    if (bld->leaf_rows) {
        CN_TRY(pages_ensure(bld, (uint32_t)bld->levels + 2));
        CN_TRY(leaf_seal(bld));
    }
    CN_TRY(pages_ensure(bld, (uint32_t)bld->levels + 2));
    CN_TRY(cell_push(bld, 1, &cell));
    pg_put16(at0(bld, PREV_AT), 0);
    bld->n_pages++;
    bld->n_entries += cell.rows;
    return CN_OK;
}

static bool packed(const struct bt_builder *bld)
{
    return bld->leaf_kind == FMT_PAGE_LEAF_PACKED;
}

static uint32_t packed_used(struct bt_builder *bld)
{
    uint32_t n = pg_n(at0(bld, LEAF_AT)), used = PACKED_HEAD + 4 * n;
    for (uint32_t i = 0; i < n; i++) used += pg_u16(at0(bld, DIR_AT) + (size_t)4 * i);
    return used;
}

static void cells_settle(struct bt_builder *bld)
{
    if (bld->cells_taken == 0) return;
    uint8_t *cells = (uint8_t *)bld->slabs[1].ptr;
    memmove(cells, cells + (size_t)bld->cells_taken * CELL_SLOT, (size_t)(bld->n_cells - bld->cells_taken) * CELL_SLOT);
    bld->n_cells -= bld->cells_taken;
    bld->cells_taken = 0;
}

static uint32_t seal_pages(const struct bt_builder *bld)
{
    return bld->leaves_only ? 1 : (uint32_t)bld->levels + 2;
}

/* Writes the open leaf and hands its cell up, or keeps it for bt_build_take_cells. The caller ensured the pages. */
static cn_status leaf_seal(struct bt_builder *bld)
{
    uint8_t *leaf = at0(bld, LEAF_AT);
    uint32_t n = pg_n(leaf);
    CN_ASSERT(n > 0);
    uint8_t *image = leaf;
    if (packed(bld)) {
        // Directory then blocks, laid out now that the count is known.
        image = at0(bld, SCRATCH_AT);
        memset(image, 0, PS);
        uint32_t off = PACKED_HEAD + 4 * n, from = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t len = pg_u16(at0(bld, DIR_AT) + (size_t)4 * i);
            pg_put16(image + PACKED_DIR_AT + (size_t)4 * i, off);
            pg_put16(image + PACKED_DIR_AT + (size_t)4 * i + 2, pg_u16(at0(bld, DIR_AT) + (size_t)4 * i + 2));
            memcpy(image + off, leaf + PACKED_HEAD + from, len);
            off += len;
            from += len;
        }
        pg_put16(image + 32, n);
        pg_put16(image + HDR_N_AT, n);
        pg_put16(image + HDR_FREE_AT, off);
    }
    fmt_pref pref;
    CN_TRY(page_write(bld, image, bld->leaf_kind, 0, &pref));
    // cppcheck-suppress variableScope ; cell.key points into key after the if
    uint8_t key[KEY_BUF], sum_bytes[FMT_INNER_SUMMARY_MAX];
    struct fmt_inner_cell cell = {.child = pref, .rows = bld->leaf_rows};
    if (bld->n_entries > bld->leaf_rows) {
        cn_slice prev = key_get(bld, PREV_AT), first = key_get(bld, FIRST_AT);
        cell.key = prev.len ? (cn_slice){key, separator(prev, first, key)} : first;
    }
    const struct packed_form *form = packed(bld) ? packed_form_of(bld->keyspace) : nullptr;
    struct fmt_summary sum = form != nullptr && form->summary_kind != 0 ? bld->leaf_sum : (struct fmt_summary){0};
    base_wcursor out = {sum_bytes, sum_bytes + sizeof sum_bytes};
    bool encoded = fmt_summary_encode(&sum, &out);
    CN_ASSERT(encoded);
    cell.summary = (cn_slice){sum_bytes, (uint64_t)(out.p - sum_bytes)};
    key_set(bld, PREV_AT, key_get(bld, LAST_AT));
    memset(leaf, 0, PS);
    leaf_init(leaf);
    bld->leaf_rows = 0;
    if (bld->emit != nullptr) {
        bld->emit(bld->emit_ctx, &cell);
        return CN_OK;
    }
    if (!bld->leaves_only) return cell_push(bld, 1, &cell);
    CN_ASSERT(bld->n_cells < CELLS_MAX);
    uint8_t *slot = (uint8_t *)bld->slabs[1].ptr + (size_t)bld->n_cells++ * CELL_SLOT;
    base_put_le64(slot, cell.child.page_id);
    base_put_le64(slot + 8, cell.child.write_gen);
    base_put_le64(slot + 16, cell.rows);
    pg_put16(slot + 24, (uint32_t)cell.key.len);
    pg_put16(slot + 26, (uint32_t)cell.summary.len);
    memcpy(slot + 28, cell.key.ptr, cell.key.len);
    memcpy(slot + 28 + FMT_INNER_KEY_MAX, cell.summary.ptr, cell.summary.len);
    return CN_OK;
}

/* Strictly after the last key added; the first key of a leaf is kept for its separator. */
static bool key_next(struct bt_builder *bld, cn_slice key)
{
    return bld->n_entries == 0 || key_cmp(key, key_get(bld, LAST_AT)) > 0;
}

static void key_taken(struct bt_builder *bld, cn_slice first, cn_slice last)
{
    if (bld->leaf_rows == 0) key_set(bld, FIRST_AT, first);
    key_set(bld, LAST_AT, last);
}

cn_status bt_build_add(struct bt_builder *bld, cn_slice key, cn_slice val, bool val_is_lob)
{
    CN_ASSERT(bld->started && !packed(bld));
    cells_settle(bld);
    if (key.len == 0 || key.len > FMT_INNER_KEY_MAX || val.len > VAL_MAX || (val_is_lob && val.len != LOB_BYTES) ||
        !key_next(bld, key))
        return CN_ERR_ARGUMENT;
    uint8_t *leaf = at0(bld, LEAF_AT);
    uint32_t size = LEAF_CELL_HEAD + (uint32_t)key.len + (uint32_t)val.len;
    if (pg_n(leaf) > 0 && page_room(leaf, false) < size + 2) {
        CN_TRY(pages_ensure(bld, seal_pages(bld)));
        CN_TRY(leaf_seal(bld));
    }
    leaf_insert(leaf, pg_n(leaf), key, val, val_is_lob);
    key_taken(bld, key, key);
    bld->leaf_rows++;
    bld->n_entries++;
    return CN_OK;
}

static void block_slice(struct fmt_block *dst, const struct fmt_block *src, uint32_t start, uint32_t n)
{
    dst->n_rows = n;
    dst->keyspace = src->keyspace;
    dst->arity = src->arity;
    dst->key_cols = src->key_cols;
    dst->has_value = src->has_value;
    for (uint32_t col = 0; col < src->arity; col++)
        memcpy(dst->columns[col], src->columns[col] + start, n * sizeof src->columns[col][0]);
    if (src->has_value) memcpy(dst->values, src->values + start, n * sizeof src->values[0]);
}

/* The most rows from start that encode into room, at least one, or 0. */
static uint32_t block_fit(struct bt_builder *bld, const struct fmt_block *block, uint32_t start, uint8_t *dst,
                          uint32_t room, uint32_t *len)
{
    struct fmt_block *part = (struct fmt_block *)at0(bld, BLOCK_AT);
    uint32_t low = 0, high = block->n_rows - start;
    // Largest m with an encoding that fits; the whole rest is tried first.
    for (uint32_t mid = high; low < high;) {
        block_slice(part, block, start, mid);
        if (fmt_packed_block_encode(part, dst, room, len) == CN_OK) {
            if (mid == high) return mid;
            low = mid;
        } else {
            high = mid - 1;
        }
        mid = low + (high - low + 1) / 2;
    }
    if (low > 0) {
        block_slice(part, block, start, low);
        cn_status status = fmt_packed_block_encode(part, dst, room, len);
        CN_ASSERT(status == CN_OK);
    }
    return low;
}

static cn_status add_block(struct bt_builder *bld, const struct fmt_block *block, const struct fmt_summary *row_sums,
                           bt_bounds_fn *bounds, const void *ctx, bool filtered)
{
    CN_ASSERT(bld->started && packed(bld));
    cells_settle(bld);
    const struct packed_form *form = packed_form_of(bld->keyspace);
    if (block->keyspace != bld->keyspace || block->arity != bld->arity || block->key_cols != bld->key_cols ||
        block->has_value != form->has_value || block->n_rows == 0 || block->n_rows > FMT_BLOCK_ROWS_MAX ||
        (row_sums != nullptr || bounds != nullptr) != (form->summary_kind == 1))
        return CN_ERR_ARGUMENT;
    for (uint32_t row = 0; row_sums != nullptr && row < block->n_rows; row++) {
        uint8_t bytes[FMT_INNER_SUMMARY_MAX];
        base_wcursor out = {bytes, bytes + sizeof bytes};
        if (row_sums[row].kind > FMT_SUMMARY_PREFIX || !fmt_summary_encode(&row_sums[row], &out))
            return CN_ERR_ARGUMENT;
    }
    uint8_t first[8 * FMT_ARITY_MAX], last[8 * FMT_ARITY_MAX];
    uint64_t cols[FMT_ARITY_MAX];
    uint32_t start = bld->resume;
    bld->resume = 0;
    while (start < block->n_rows) {
        for (uint32_t col = 0; col < bld->key_cols; col++) cols[col] = block->columns[col][start];
        key_of_columns(cols, bld->key_cols, first);
        cn_slice first_key = {first, (size_t)8u * bld->key_cols};
        if (!key_next(bld, first_key)) return CN_ERR_ARGUMENT;
        uint8_t *leaf = at0(bld, LEAF_AT);
        uint32_t n = pg_n(leaf), used = packed_used(bld), len = 0;
        // Block bytes sit in the leaf buffer after the head; the directory is apart until the seal.
        uint32_t room = used + 4 < PS ? PS - used - 4 : 0;
        // A filtered property block came from a single leaf. Encode once in the
        // slice workspace so its bytes survive sealing the preceding page.
        static_assert(sizeof(struct fmt_block) >= PS);
        uint8_t *encoded = at0(bld, BLOCK_AT);
        uint32_t fit;
        if (filtered && !start && fmt_packed_block_encode(block, encoded, PS - PACKED_HEAD - 4, &len) == CN_OK) {
            if (len > room) {
                CN_TRY(pages_ensure(bld, seal_pages(bld)));
                CN_TRY(leaf_seal(bld));
                n = 0;
                used = PACKED_HEAD;
            }
            memcpy(leaf + used - (size_t)4 * n, encoded, len);
            fit = block->n_rows;
        } else {
            fit = block_fit(bld, block, start, leaf + used - (size_t)4 * n, room, &len);
        }
        if (fit == 0) {
            if (n == 0) return CN_ERR_ARGUMENT;
            cn_status status = pages_ensure(bld, seal_pages(bld));
            if (status == CN_OK) status = leaf_seal(bld);
            if (status == CN_WAIT) bld->resume = start;
            CN_TRY(status);
            continue;
        }
        pg_put16(at0(bld, DIR_AT) + (size_t)4 * n, len);
        pg_put16(at0(bld, DIR_AT) + (size_t)4 * n + 2, fit);
        pg_put16(leaf + HDR_N_AT, n + 1);
        for (uint32_t col = 0; col < bld->key_cols; col++) cols[col] = block->columns[col][start + fit - 1];
        key_of_columns(cols, bld->key_cols, last);
        key_taken(bld, first_key, (cn_slice){last, (size_t)8u * bld->key_cols});
        for (uint32_t row = start; form->summary_kind != 0 && row < start + fit;) {
            struct fmt_summary sum;
            uint32_t take = 1;
            if (bounds) {
                take = start + fit - row;
                CN_TRY(bounds(ctx, block->values + row, &take, &sum));
            }
            const struct fmt_summary sig = {.kind = FMT_SUMMARY_SIGNATURE,
                                            .sig = 1ull << (block->columns[form->summary_column][row] % 64)};
            summary_union(&bld->leaf_sum, bounds ? &sum : row_sums ? &row_sums[row] : &sig,
                          bld->leaf_rows == 0 && row == start);
            row += take;
        }
        bld->leaf_rows += fit;
        bld->n_entries += fit;
        start += fit;
    }
    return CN_OK;
}

cn_status bt_build_add_block(struct bt_builder *bld, const struct fmt_block *block, const struct fmt_summary *row_sums)
{
    return add_block(bld, block, row_sums, nullptr, nullptr, false);
}

cn_status bt_build_packed(struct bt_builder *bld, const struct fmt_block *block, bt_bounds_fn *bounds,
                          const void *ctx, bool filtered)
{
    return add_block(bld, block, nullptr, bounds, ctx, filtered);
}

uint32_t bt_build_take_cells(struct bt_builder *bld, struct fmt_inner_cell *out, uint32_t max)
{
    cells_settle(bld);
    uint32_t n = bld->n_cells < max ? bld->n_cells : max;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *slot = (const uint8_t *)bld->slabs[1].ptr + (size_t)i * CELL_SLOT;
        out[i] = (struct fmt_inner_cell){.child = {base_le64(slot), base_le64(slot + 8)},
                                         .rows = base_le64(slot + 16),
                                         .key = {slot + 28, pg_u16(slot + 24)},
                                         .summary = {slot + 28 + FMT_INNER_KEY_MAX, pg_u16(slot + 26)}};
    }
    bld->cells_taken = n;
    return n;
}

cn_status bt_build_end(struct bt_builder *bld, bt_tree *out)
{
    CN_ASSERT(bld->started);
    cells_settle(bld);
    if (pg_n(at0(bld, LEAF_AT)) > 0) {
        CN_TRY(pages_ensure(bld, seal_pages(bld)));
        CN_TRY(leaf_seal(bld));
    }
    struct fmt_tree_ref ref = {.leaf_kind = bld->leaf_kind,
                               .arity = packed(bld) ? bld->arity : 0,
                               .key_cols = packed(bld) ? bld->key_cols : 0};
    if (!bld->leaves_only && bld->levels > 0) {
        // Each level below the top seals its last page; the top with one child gives that child as the root.
        CN_TRY(pages_ensure(bld, 2u * bld->levels + 1u));
        uint32_t level = 1;
        for (; level < bld->levels; level++) CN_TRY(inner_seal(bld, level));
        const uint8_t *top = level_page(bld, level);
        if (pg_n(top) == 1) {
            struct fmt_inner_cell cell;
            bool decoded = inner_cell(top, 0, &cell);
            CN_ASSERT(decoded);
            ref.root = cell.child;
            ref.height = (uint8_t)level;
        } else {
            CN_TRY(page_write(bld, top, FMT_PAGE_INNER, level, &ref.root));
            ref.height = (uint8_t)(level + 1);
        }
        bld->levels = 0;
    }
    if (bld->run_used < bld->run_pages) {
        struct sm_edit *edit = (struct sm_edit *)at0(bld, EDIT_AT);
        memset(edit, 0, sizeof *edit);
        CN_TRY(bt_meta_stage_trim(bld->meta, bld->sm, edit, bld->owner, bld->build, bld->run_first, bld->run_used,
                                  &bld->wait));
        bld->run_pages = bld->run_used;
    }
    ref.n_pages = bld->n_pages;
    ref.n_entries = bld->n_entries;
    if (ref.root.page_id == 0)
        ref = (struct fmt_tree_ref){.leaf_kind = bld->leaf_kind, .arity = ref.arity, .key_cols = ref.key_cols};
    bt_tree_init(out, &ref, bld->tree_id, bld->keyspace);
    // leaves_only keeps its cells for bt_build_take_cells until the abort.
    if (!bld->leaves_only) bt_build_abort(bld);
    return CN_OK;
}

void bt_build_abort(struct bt_builder *bld)
{
    for (uint32_t i = 0; i < 2; i++) {
        if (bld->slabs[i].ptr != nullptr) mem_slab_put(bld->ctx->runtime, bld->ctx->account, bld->slabs[i]);
        bld->slabs[i].ptr = nullptr;
    }
    bld->started = false;
}

cn_status bt_walk_keys(const bt_tree *tree, struct sm *map, fmt_pref ref, uint8_t bytes[FMT_PAGE_SIZE],
                       bt_visit_key_fn *visit, void *ctx)
{
    buf_frame *frame;
    CN_TRY(buf_fix(map->pool, map->slot, ref, FMT_PAGE_LEAF_SLOTTED, tree->tree_id, BUF_SHARED, &frame));
    bool valid = frame_valid(frame, FMT_PAGE_LEAF_SLOTTED, tree->tree_id, 0);
    if (valid) memcpy(bytes, buf_data(frame), PS);
    buf_unfix(map->pool, frame, BUF_SHARED);
    if (!valid) return CN_ERR_CORRUPT_PAGE;
    for (uint32_t i = 0; i < pg_n(bytes); i++) {
        struct fmt_leaf_cell cell;
        if (!leaf_cell(bytes, i, &cell)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(visit(ctx, &cell));
    }
    return CN_OK;
}

struct walk {
    const bt_tree *tree;
    struct sm *map;
    uint8_t *path;
    bool prefetch;
    bt_visit_fn *visit;
    void *ctx;
};

// NOLINTNEXTLINE(misc-no-recursion): one frame per inner level
static cn_status walk_level(struct walk *walk, uint32_t level, struct fmt_inner_cell cell, cn_slice upper)
{
    CN_TRY(walk->visit(walk->ctx, level, cell, upper));
    if (!level) return CN_OK;
    buf_frame *frame;
    uint8_t *page = walk->path + (level - 1) * PS;
    CN_TRY(buf_fix(walk->map->pool, walk->map->slot, cell.child, FMT_PAGE_INNER, walk->tree->tree_id,
                   BUF_SHARED, &frame));
    bool valid = frame_valid(frame, FMT_PAGE_INNER, walk->tree->tree_id, level);
    if (valid) memcpy(page, buf_data(frame), PS);
    buf_unfix(walk->map->pool, frame, BUF_SHARED);
    if (!valid || !pg_n(page)) return CN_ERR_CORRUPT_PAGE;
    struct fmt_inner_cell child;
    if (!inner_cell(page, 0, &child)) return CN_ERR_CORRUPT_PAGE;
    child.key = cell.key;
    for (uint32_t i = 1; i < pg_n(page); i++) {
        // Submit a slab of leaf pages ahead, including the first one on entry. The
        // directory is needed even for coverage and for trees sharing untouched leaves.
        const uint32_t window = level == 1 ? MEM_SLAB_BYTES / PS : BUF_PREFETCH_MAX;
        if ((level > 1 || walk->prefetch) && (i == 1 || i % window == window / 2)) {
            fmt_pref ahead[BUF_PREFETCH_MAX];
            uint32_t n = 0;
            uint32_t first = i == 1 ? 0 : i + window / 2;
            for (uint32_t j = first; j < pg_n(page) && n < window; j++) {
                struct fmt_inner_cell entry;
                if (!inner_cell(page, j, &entry)) return CN_ERR_CORRUPT_PAGE;
                uint32_t pos = n++;
                while (pos && ahead[pos - 1].page_id > entry.child.page_id) {
                    ahead[pos] = ahead[pos - 1];
                    pos--;
                }
                ahead[pos] = entry.child;
            }
            buf_prefetch(walk->map->pool, walk->map->slot, ahead, n);
        }
        struct fmt_inner_cell next;
        if (!inner_cell(page, i, &next)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(walk_level(walk, level - 1, child, next.key));
        child = next;
    }
    return walk_level(walk, level - 1, child, upper);
}

cn_status bt_walk(const bt_tree *tree, struct sm *map, mem_slab path, bool prefetch, bt_visit_fn *visit, void *ctx)
{
    struct walk walk = {tree, map, path.ptr, prefetch, visit, ctx};
    if (!tree->ref.height || tree->ref.height > LEVELS_MAX) return CN_ERR_ARGUMENT;
    return walk_level(&walk, tree->ref.height - 1u, (struct fmt_inner_cell){.child = tree->ref.root},
                      (cn_slice){nullptr, 0});
}
