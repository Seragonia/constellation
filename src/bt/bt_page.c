/* Tree pages: checks of untrusted page bytes, cell access, in-place edits and compaction. bt writes every slotted leaf
 * with prefix_len 0 and refuses another, so a leaf's keys are stored whole. */
#include "bt_internal.h"

static const uint8_t no_summary[1] = {0};

bool page_valid(const uint8_t *page, uint8_t type, uint32_t tree_id, uint32_t level)
{
    uint32_t n = pg_n(page), free_off = pg_u16(page + HDR_FREE_AT);
    uint32_t tree = (uint32_t)page[HDR_TREE_AT] | (uint32_t)page[HDR_TREE_AT + 1] << 8 |
                    (uint32_t)page[HDR_TREE_AT + 2] << 16 | (uint32_t)page[HDR_TREE_AT + 3] << 24;
    if (page[HDR_TYPE_AT] != type || tree != tree_id || pg_level(page) != level) return false;
    if (type == FMT_PAGE_LEAF_PACKED) {
        // n_blocks, then the directory; each block lies after it, inside the page.
        uint32_t dir_end = PACKED_DIR_AT + 4 * n;
        if (pg_u16(page + 32) != n || n == 0 || dir_end > PS || free_off < dir_end) return false;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t off = pg_u16(page + PACKED_DIR_AT + (size_t)4 * i),
                     rows = pg_u16(page + PACKED_DIR_AT + (size_t)4 * i + 2);
            if (off < dir_end || off >= free_off || rows == 0 || rows > FMT_BLOCK_ROWS_MAX) return false;
            if (i > 0 && off <= pg_u16(page + PACKED_DIR_AT + (size_t)4 * (i - 1))) return false;
        }
        return free_off <= PS;
    }
    bool inner = type == FMT_PAGE_INNER;
    uint32_t base = slots_at(inner);
    if (n > SLOTS_MAX || free_off != base + 2 * n || free_off > PS) return false;
    if (!inner && pg_u16(page + 32) != 0) return false;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = pg_u16(page + base + (size_t)2 * i);
        if (off < free_off || off > PS - (inner ? INNER_CELL_HEAD : LEAF_CELL_HEAD)) return false;
    }
    return !inner || n > 0;
}

/* page_valid for a fixed frame: the walk over the slots runs once per load of the frame, the header on every fix. */
bool frame_valid(buf_frame *frame, uint8_t type, uint32_t tree_id, uint32_t level)
{
    const uint8_t *page = buf_data(frame);
    if (buf_shape_checked(frame)) {
        uint32_t tree = (uint32_t)page[HDR_TREE_AT] | (uint32_t)page[HDR_TREE_AT + 1] << 8 |
                        (uint32_t)page[HDR_TREE_AT + 2] << 16 | (uint32_t)page[HDR_TREE_AT + 3] << 24;
        return page[HDR_TYPE_AT] == type && tree == tree_id && pg_level(page) == level;
    }
    if (!page_valid(page, type, tree_id, level)) return false;
    buf_shape_set(frame);
    return true;
}

bool leaf_cell(const uint8_t *page, uint32_t idx, struct fmt_leaf_cell *out)
{
    base_cursor cur = {page + pg_u16(page + LEAF_SLOTS_AT + (size_t)2 * idx), page + PS};
    return fmt_leaf_cell_decode(&cur, out);
}

bool inner_cell(const uint8_t *page, uint32_t idx, struct fmt_inner_cell *out)
{
    base_cursor cur = {page + pg_u16(page + INNER_SLOTS_AT + (size_t)2 * idx), page + PS};
    return fmt_inner_cell_decode(&cur, out);
}

/* The size of a cell that decodes; 0 otherwise. */
uint32_t cell_size(const uint8_t *page, uint32_t idx, bool inner)
{
    if (inner) {
        struct fmt_inner_cell cell;
        return inner_cell(page, idx, &cell) ? INNER_CELL_HEAD + (uint32_t)cell.key.len + (uint32_t)cell.summary.len : 0;
    }
    struct fmt_leaf_cell cell;
    return leaf_cell(page, idx, &cell) ? LEAF_CELL_HEAD + (uint32_t)cell.key.len + (uint32_t)cell.value.len : 0;
}

uint32_t page_room(const uint8_t *page, bool inner)
{
    // Check overlap in slot order, even when cells were allocated in reverse order.
    uint64_t occupied[PS / 64] = {0};
    uint32_t first = pg_u16(page + HDR_FREE_AT), used = first, n = pg_n(page), base = slots_at(inner);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = pg_u16(page + base + (size_t)2 * i);
        if (off < first || off >= PS) return UINT32_MAX;
        uint32_t size = cell_size(page, i, inner);
        if (size == 0 || size > PS - off) return UINT32_MAX;
        used += size;
        for (uint32_t end = off + size; off < end;) {
            uint32_t next = (off | 63u) + 1;
            uint64_t mask = UINT64_MAX << (off % 64);
            if (next > end) mask &= UINT64_MAX >> (next - end);
            if (occupied[off / 64] & mask) return UINT32_MAX;
            occupied[off / 64] |= mask;
            off = next;
        }
    }
    return used > PS ? UINT32_MAX : PS - used;
}

/* Lowest cell offset: the end of the gap. */
static uint32_t gap_end(const uint8_t *page, bool inner)
{
    uint32_t low = PS, n = pg_n(page), base = slots_at(inner);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t off = pg_u16(page + base + (size_t)2 * i);
        low = off < low ? off : low;
    }
    return low;
}

/* Slides every cell to the page end, highest first, so each move goes up over space already free. False when the
 * cells overlap or overrun the page. */
bool page_compact(uint8_t *page, bool inner)
{
    uint16_t order[SLOTS_MAX];
    uint32_t n = pg_n(page), base = slots_at(inner);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t j = i;
        uint16_t off = pg_u16(page + base + (size_t)2 * i);
        for (; j > 0 && pg_u16(page + base + (size_t)2 * order[j - 1]) < off; j--) order[j] = order[j - 1];
        order[j] = (uint16_t)i;
    }
    uint32_t top = PS, floor = pg_u16(page + HDR_FREE_AT);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t slot = order[k], off = pg_u16(page + base + (size_t)2 * slot), size = cell_size(page, slot, inner);
        if (size == 0 || off + size > top || top - size < floor) return false;
        memmove(page + top - size, page + off, size);
        top -= size;
        pg_put16(page + base + (size_t)2 * slot, top);
    }
    return true;
}

static uint32_t slot_cell_key(const uint8_t *page, uint32_t idx, bool inner, cn_slice *key)
{
    if (inner) {
        struct fmt_inner_cell cell;
        if (!inner_cell(page, idx, &cell)) return 0;
        *key = cell.key;
    } else {
        struct fmt_leaf_cell cell;
        if (!leaf_cell(page, idx, &cell)) return 0;
        *key = cell.key;
    }
    return 1;
}

bool leaf_find(const uint8_t *page, cn_slice key, bool after, uint32_t *slot, bool *equal)
{
    uint32_t low = 0, high = pg_n(page);
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        cn_slice here;
        if (!slot_cell_key(page, mid, false, &here)) return false;
        int cmp = key_cmp(here, key);
        if (cmp < 0 || (after && cmp == 0)) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    *slot = low;
    *equal = false;
    cn_slice here;
    if (!after && low < pg_n(page)) {
        if (!slot_cell_key(page, low, false, &here)) return false;
        *equal = key_cmp(here, key) == 0;
    }
    return true;
}

bool inner_find(const uint8_t *page, cn_slice key, bool before, uint32_t *entry)
{
    // Entry 0 covers everything below entry 1, whatever its key holds.
    uint32_t low = 1, high = pg_n(page);
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        cn_slice here;
        if (!slot_cell_key(page, mid, true, &here)) return false;
        int cmp = key_cmp(here, key);
        if (cmp < 0 || (!before && cmp == 0)) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    *entry = low - 1;
    return true;
}

/* Room for size bytes in the gap, compacting first if needed; the caller checked page_room. */
static uint32_t gap_take(uint8_t *page, bool inner, uint32_t size)
{
    uint32_t free_off = pg_u16(page + HDR_FREE_AT);
    if (gap_end(page, inner) < free_off + 2 + size) {
        bool compacted = page_compact(page, inner);
        CN_ASSERT(compacted);
    }
    uint32_t end = gap_end(page, inner);
    CN_ASSERT(end >= free_off + 2 + size);
    return end - size;
}

static void slot_open(uint8_t *page, uint32_t idx, bool inner, uint32_t off)
{
    uint32_t n = pg_n(page), base = slots_at(inner);
    memmove(page + base + (size_t)2 * (idx + 1), page + base + (size_t)2 * idx, (size_t)2 * (n - idx));
    pg_put16(page + base + (size_t)2 * idx, off);
    pg_put16(page + HDR_N_AT, n + 1);
    pg_put16(page + HDR_FREE_AT, base + 2 * (n + 1));
}

/* Merge the new slots from the end. Stop before a replacement, which may own a LOB. */
uint32_t leaf_insert_sorted(uint8_t *page, uint32_t pos, const struct bt_update *items, uint32_t count, uint32_t room)
{
    uint16_t at[SLOTS_MAX];
    uint32_t n = pg_n(page), take = 0, bytes = 0;
    while (take < count && n + take < SLOTS_MAX) {
        const struct bt_update *item = &items[take];
        uint32_t size = LEAF_CELL_HEAD + (uint32_t)item->key.len + (uint32_t)item->value.len + 2;
        if (bytes + size > room) break;
        while (pos < n) {
            struct fmt_leaf_cell cell;
            bool ok = leaf_cell(page, pos, &cell);
            CN_ASSERT(ok);
            int cmp = key_cmp(cell.key, item->key);
            if (!cmp) goto install;
            if (cmp > 0) break;
            pos++;
        }
        at[take++] = (uint16_t)pos;
        bytes += size;
    }
install:
    CN_ASSERT(take > 0);
    uint32_t off = gap_take(page, false, bytes - 2) + 2 * (take - 1), end = n;
    uint8_t *slots = page + LEAF_SLOTS_AT;
    for (uint32_t i = take; i-- > 0;) {
        const struct fmt_leaf_cell cell = {.key = items[i].key, .value = items[i].value};
        base_wcursor cur = {page + off, page + PS};
        bool ok = fmt_leaf_cell_encode(&cell, &cur);
        CN_ASSERT(ok);
        uint32_t slot = at[i] + i;
        if (end > at[i]) memmove(slots + 2 * (slot + 1), slots + 2 * at[i], 2 * (end - at[i]));
        pg_put16(slots + 2 * slot, off);
        end = at[i];
        off = (uint32_t)(cur.p - page);
    }
    pg_put16(page + HDR_N_AT, n + take);
    pg_put16(page + HDR_FREE_AT, LEAF_SLOTS_AT + 2 * (n + take));
    return take;
}

void leaf_insert(uint8_t *page, uint32_t idx, cn_slice key, cn_slice val, bool lob)
{
    uint32_t size = LEAF_CELL_HEAD + (uint32_t)key.len + (uint32_t)val.len;
    uint32_t off = gap_take(page, false, size);
    const struct fmt_leaf_cell cell = {.key = key, .value = val, .value_is_lob = lob};
    base_wcursor cur = {page + off, page + off + size};
    bool encoded = fmt_leaf_cell_encode(&cell, &cur);
    CN_ASSERT(encoded);
    slot_open(page, idx, false, off);
}

void inner_insert(uint8_t *page, uint32_t idx, const struct fmt_inner_cell *cell)
{
    struct fmt_inner_cell copy = *cell;
    if (copy.summary.len == 0) copy.summary = (cn_slice){no_summary, 1};
    uint32_t size = INNER_CELL_HEAD + (uint32_t)copy.key.len + (uint32_t)copy.summary.len;
    uint32_t off = gap_take(page, true, size);
    base_wcursor cur = {page + off, page + off + size};
    bool encoded = fmt_inner_cell_encode(&copy, &cur);
    CN_ASSERT(encoded);
    slot_open(page, idx, true, off);
}

void slot_remove(uint8_t *page, uint32_t idx, bool inner)
{
    uint32_t n = pg_n(page), base = slots_at(inner);
    memmove(page + base + (size_t)2 * idx, page + base + (size_t)2 * (idx + 1), (size_t)2 * (n - idx - 1));
    pg_put16(page + HDR_N_AT, n - 1);
    pg_put16(page + HDR_FREE_AT, base + 2 * (n - 1));
}

void inner_set_child(uint8_t *page, uint32_t idx, fmt_pref child)
{
    // The child reference sits after key_len and sum_len.
    uint8_t *cell = page + pg_u16(page + INNER_SLOTS_AT + (size_t)2 * idx) + 4;
    base_put_le64(cell, child.page_id);
    base_put_le64(cell + 8, child.write_gen);
}

void cell_append(uint8_t *dst, const uint8_t *src, uint32_t idx, bool inner)
{
    uint32_t size = cell_size(src, idx, inner);
    uint32_t off = gap_take(dst, inner, size);
    memcpy(dst + off, src + pg_u16(src + slots_at(inner) + (size_t)2 * idx), size);
    slot_open(dst, pg_n(dst), inner, off);
}

void slots_truncate(uint8_t *page, uint32_t n, bool inner)
{
    pg_put16(page + HDR_N_AT, n);
    pg_put16(page + HDR_FREE_AT, slots_at(inner) + 2 * n);
}

void leaf_init(uint8_t *page)
{
    pg_put16(page + 32, 0);
    pg_put16(page + HDR_N_AT, 0);
    pg_put16(page + HDR_FREE_AT, LEAF_SLOTS_AT);
}

void inner_init(uint8_t *page, uint32_t level)
{
    pg_put16(page + HDR_LEVEL_AT, level);
    pg_put16(page + HDR_N_AT, 0);
    pg_put16(page + HDR_FREE_AT, INNER_SLOTS_AT);
}

uint32_t separator(cn_slice low, cn_slice high, uint8_t *out)
{
    uint32_t i = 0;
    while (i < low.len && i < high.len && low.ptr[i] == high.ptr[i]) i++;
    uint32_t len = i + 1 <= high.len ? i + 1 : (uint32_t)high.len;
    memcpy(out, high.ptr, len);
    return len;
}

bool packed_block(const uint8_t *page, uint32_t idx, uint32_t *off, uint32_t *n_rows, uint32_t *len)
{
    uint32_t n = pg_n(page);
    if (idx >= n) return false;
    *off = pg_u16(page + PACKED_DIR_AT + (size_t)4 * idx);
    *n_rows = pg_u16(page + PACKED_DIR_AT + (size_t)4 * idx + 2);
    uint32_t end = idx + 1 < n ? pg_u16(page + PACKED_DIR_AT + (size_t)4 * (idx + 1)) : pg_u16(page + HDR_FREE_AT);
    *len = end - *off;
    return true;
}

void key_of_columns(const uint64_t *cols, uint8_t key_cols, uint8_t *out)
{
    for (uint32_t col = 0; col < key_cols; col++)
        for (uint32_t rhs = 0; rhs < 8; rhs++) out[8 * col + rhs] = (uint8_t)(cols[col] >> (56 - 8 * rhs));
}

bool packed_first_key(const uint8_t *page, uint32_t idx, uint8_t key_cols, uint8_t *out, uint32_t *len)
{
    uint32_t off = 0, rows = 0, size = 0;
    if (!packed_block(page, idx, &off, &rows, &size)) return false;
    // The first tuple leads the block as LEB128 integers.
    base_cursor cur = {page + off, page + off + size};
    uint64_t cols[FMT_ARITY_MAX] = {0};
    for (uint32_t col = 0; col < key_cols; col++)
        if (!base_rd_leb128(&cur, &cols[col])) return false;
    key_of_columns(cols, key_cols, out);
    *len = 8u * key_cols;
    return true;
}
