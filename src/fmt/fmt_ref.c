/* Page references, large-value descriptors and tree references. */
#include "fmt_cursor.h"

bool fmt_pref_encode(const fmt_pref *pref, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u64le(&cur, pref->page_id) && base_wr_u64le(&cur, pref->write_gen);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_pref_decode(base_cursor *input, fmt_pref *out)
{
    *out = (fmt_pref){0};
    base_cursor cur = *input;
    bool ok = base_rd_u64le(&cur, &out->page_id) && base_rd_u64le(&cur, &out->write_gen);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

enum : uint64_t {
    LOB_PAGE_BYTES = FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES,
    LOB_FANOUT = (FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES) / (2 * sizeof(uint64_t)),
};

/* The depth that the writer reaches for len bytes: 0 while one data page holds them, and one more for each index
 * level. */
static uint32_t lob_depth(uint64_t len)
{
    uint64_t reach = LOB_PAGE_BYTES;
    uint32_t depth = 0;
    for (; len > reach; depth++)
        if (ckd_mul(&reach, reach, (uint64_t)LOB_FANOUT)) reach = UINT64_MAX;
    return depth;
}

/* A large value has content. Its depth is the one that its length needs or, for a freed one, any depth from that up to
 * the depth of the largest length, because release shortens it from its end and keeps its index pages. In the database
 * file, page 0 is a root slot, and values of 1,000 bytes or fewer are stored inline. The content is a value whose
 * encoding can exceed 1,000 bytes: one with a count, or a vector. */
static bool lob_valid(const struct fmt_lob *lob, enum fmt_lob_place place)
{
    uint32_t depth = lob_depth(lob->len);
    bool freed = place == FMT_LOB_FREED;
    if (place != FMT_LOB_HEAD && lob->inner_tag >= FMT_TAG_VALUE_MAP) return false;
    return lob->len != 0 && (place == FMT_LOB_HEAD || lob->root.page_id != 0) &&
           (place != FMT_LOB_DB || lob->len >= FMT_INLINE_VALUE_MAX) &&
           (freed ? lob->depth >= depth && lob->depth <= lob_depth(UINT64_MAX) : lob->depth == depth) &&
           ((fmt_value_head_layout(lob->inner_tag) & FMT_HEAD_COUNT) || lob->inner_tag == FMT_TAG_VECTOR);
}

bool fmt_lob_write(const struct fmt_lob *lob, enum fmt_lob_place place, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = lob_valid(lob, place) && fmt_pref_encode(&lob->root, &cur) && base_wr_u64le(&cur, lob->len) &&
              base_wr_u8(&cur, lob->depth) && base_wr_u8(&cur, lob->inner_tag) && fmt_wr_zeros(&cur, sizeof lob->pad);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_lob_read(base_cursor *input, enum fmt_lob_place place, struct fmt_lob *out)
{
    *out = (struct fmt_lob){0};
    base_cursor cur = *input;
    bool ok = fmt_pref_decode(&cur, &out->root) && base_rd_u64le(&cur, &out->len) && base_rd_u8(&cur, &out->depth) &&
              base_rd_u8(&cur, &out->inner_tag) && fmt_rd_zeros(&cur, sizeof out->pad) && lob_valid(out, place);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_lob_encode(const struct fmt_lob *lob, base_wcursor *out)
{
    return fmt_lob_write(lob, FMT_LOB_DB, out);
}

bool fmt_lob_decode(base_cursor *input, struct fmt_lob *out)
{
    return fmt_lob_read(input, FMT_LOB_DB, out);
}

/* The all-zero reference means no tree. A tree has slotted or packed leaves, 1 to 35 levels and no flag; a slotted tree
 * has no columns, and a packed one has 1 <= key_cols <= arity <= 6. */
static bool tree_ref_valid(const struct fmt_tree_ref *ref)
{
    if (ref->root.page_id == 0)
        return ref->root.write_gen == 0 && ref->height == 0 && ref->leaf_kind == 0 && ref->arity == 0 &&
               ref->flags == 0 && ref->key_cols == 0 && ref->n_pages == 0 && ref->n_entries == 0;
    bool columns_valid = ref->leaf_kind == FMT_PAGE_LEAF_SLOTTED
                             ? ref->arity == 0 && ref->key_cols == 0
                             : ref->leaf_kind == FMT_PAGE_LEAF_PACKED && ref->arity <= FMT_ARITY_MAX &&
                                   ref->key_cols >= 1 && ref->key_cols <= ref->arity;
    return columns_valid && ref->height >= 1 && ref->height <= FMT_TREE_HEIGHT_MAX && ref->flags == 0;
}

bool fmt_tree_ref_encode(const struct fmt_tree_ref *ref, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = tree_ref_valid(ref) && fmt_pref_encode(&ref->root, &cur) && base_wr_u8(&cur, ref->height) &&
              base_wr_u8(&cur, ref->leaf_kind) && base_wr_u8(&cur, ref->arity) && base_wr_u8(&cur, ref->flags) &&
              base_wr_u8(&cur, ref->key_cols) && fmt_wr_zeros(&cur, sizeof ref->pad) &&
              base_wr_u64le(&cur, ref->n_pages) && base_wr_u64le(&cur, ref->n_entries);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_tree_ref_decode(base_cursor *input, struct fmt_tree_ref *out)
{
    *out = (struct fmt_tree_ref){0};
    base_cursor cur = *input;
    bool ok = fmt_pref_decode(&cur, &out->root) && base_rd_u8(&cur, &out->height) &&
              base_rd_u8(&cur, &out->leaf_kind) && base_rd_u8(&cur, &out->arity) && base_rd_u8(&cur, &out->flags) &&
              base_rd_u8(&cur, &out->key_cols) && fmt_rd_zeros(&cur, sizeof out->pad) &&
              base_rd_u64le(&cur, &out->n_pages) && base_rd_u64le(&cur, &out->n_entries) && tree_ref_valid(out);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
