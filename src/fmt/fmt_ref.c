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

bool fmt_lob_encode(const struct fmt_lob *lob, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = lob->depth <= FMT_LOB_DEPTH_MAX && fmt_pref_encode(&lob->root, &cur) && base_wr_u64le(&cur, lob->len) &&
              base_wr_u8(&cur, lob->depth) && base_wr_u8(&cur, lob->inner_tag) && fmt_wr_zeros(&cur, sizeof lob->pad);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_lob_decode(base_cursor *input, struct fmt_lob *out)
{
    *out = (struct fmt_lob){0};
    base_cursor cur = *input;
    bool ok = fmt_pref_decode(&cur, &out->root) && base_rd_u64le(&cur, &out->len) && base_rd_u8(&cur, &out->depth) &&
              base_rd_u8(&cur, &out->inner_tag) && fmt_rd_skip(&cur, sizeof out->pad) &&
              out->depth <= FMT_LOB_DEPTH_MAX;
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

static bool tree_ref_valid(const struct fmt_tree_ref *ref)
{
    return ref->arity <= FMT_ARITY_MAX && ref->key_cols <= ref->arity;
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
              base_rd_u8(&cur, &out->key_cols) && fmt_rd_skip(&cur, sizeof out->pad) &&
              base_rd_u64le(&cur, &out->n_pages) && base_rd_u64le(&cur, &out->n_entries) && tree_ref_valid(out);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
