/* Keyspace row values that have a layout of their own. */
#include "fmt_cursor.h"

bool fmt_node_row_encode(const struct fmt_node_row *row, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u64le(&cur, row->label_set) && base_wr_u64le(&cur, row->prop_set);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_node_row_decode(base_cursor *input, struct fmt_node_row *out)
{
    *out = (struct fmt_node_row){0};
    base_cursor cur = *input;
    bool ok = base_rd_u64le(&cur, &out->label_set) && base_rd_u64le(&cur, &out->prop_set);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

enum : uint8_t {
    GRAPHS_FLAGS_KNOWN = FMT_GRAPHS_EXPLICIT | FMT_GRAPHS_DROPPED,
    STATUS_FLAGS_KNOWN = FMT_STATUS_OUTCOME_ONLY,
    VEC_CENT_FLAGS_KNOWN = FMT_VEC_CENT_NO_SPLIT,
};

/* Leaf m covers the pages from m x FMT_SM_LEAF_PAGES onward. Pages before the log run hold the root slots and are never
 * allocated. */
enum : uint64_t { FIRST_ALLOCATABLE_PAGE = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE };

/* Registry order: flags before generation. */
bool fmt_graphs_row_encode(const struct fmt_graphs_row *row, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = (row->flags & ~GRAPHS_FLAGS_KNOWN) == 0 && base_wr_u8(&cur, row->flags) &&
              base_wr_u64le(&cur, row->generation) && base_wr_u64le(&cur, row->catalog_id);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_graphs_row_decode(base_cursor *input, struct fmt_graphs_row *out)
{
    *out = (struct fmt_graphs_row){0};
    base_cursor cur = *input;
    bool ok = base_rd_u8(&cur, &out->flags) && (out->flags & ~GRAPHS_FLAGS_KNOWN) == 0 &&
              base_rd_u64le(&cur, &out->generation) && base_rd_u64le(&cur, &out->catalog_id);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_status_row_encode(const struct fmt_status_row *row, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = (row->flags & ~STATUS_FLAGS_KNOWN) == 0 && base_wr_u64le(&cur, row->csn) &&
              base_wr_u64le(&cur, row->nonce) && base_wr_u8(&cur, row->flags);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_status_row_decode(base_cursor *input, struct fmt_status_row *out)
{
    *out = (struct fmt_status_row){0};
    base_cursor cur = *input;
    bool ok = base_rd_u64le(&cur, &out->csn) && base_rd_u64le(&cur, &out->nonce) && base_rd_u8(&cur, &out->flags) &&
              (out->flags & ~STATUS_FLAGS_KNOWN) == 0;
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

static_assert(FMT_SM_PAGES_MAX % FMT_SM_LEAF_PAGES == 0);

/* A freed run holds at least one page, lies inside one SM_LEAF, and starts after the root area and in a leaf of the
 * largest file, so it also ends inside that file. Whether it misses the log run depends on the root: sm checks that. */
static bool run_valid(uint64_t start_page, uint64_t n_pages)
{
    return n_pages >= 1 && n_pages <= FMT_SM_LEAF_PAGES - start_page % FMT_SM_LEAF_PAGES &&
           start_page >= FIRST_ALLOCATABLE_PAGE && start_page < FMT_SM_PAGES_MAX;
}

bool fmt_freed_row_encode(const struct fmt_freed_row *row, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u8(&cur, row->kind) && base_wr_u64le(&cur, row->write_gen);
    if (row->kind == FMT_FREED_RUN)
        ok = ok && run_valid(row->start_page, row->n_pages) && base_wr_u64le(&cur, row->start_page) &&
             base_wr_u64le(&cur, row->n_pages);
    else
        ok = ok && row->kind == FMT_FREED_LOB && fmt_lob_write(&row->lob, FMT_LOB_FREED, &cur);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_freed_row_decode(base_cursor *input, struct fmt_freed_row *out)
{
    *out = (struct fmt_freed_row){0};
    base_cursor cur = *input;
    bool ok = base_rd_u8(&cur, &out->kind) && base_rd_u64le(&cur, &out->write_gen);
    if (out->kind == FMT_FREED_RUN)
        ok = ok && base_rd_u64le(&cur, &out->start_page) && base_rd_u64le(&cur, &out->n_pages) &&
             run_valid(out->start_page, out->n_pages);
    else
        ok = ok && out->kind == FMT_FREED_LOB && fmt_lob_read(&cur, FMT_LOB_FREED, &out->lob);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

/* The end of the range is a delta key, at most a logical key and its version suffix. */
bool fmt_drain_row_encode(const struct fmt_drain_row *row, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = row->range_end.len <= FMT_LEAF_KEY_MAX && base_wr_bytes(&cur, row->range_end.ptr, row->range_end.len) &&
              base_wr_u64le(&cur, row->horizon);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_drain_row_decode(base_cursor *input, struct fmt_drain_row *out)
{
    *out = (struct fmt_drain_row){0};
    size_t remaining = base_cursor_remaining(input);
    if (remaining < sizeof(uint64_t) || remaining - sizeof(uint64_t) > FMT_LEAF_KEY_MAX) return false;
    size_t range_len = remaining - sizeof(uint64_t);
    base_cursor cur = *input;
    bool ok = fmt_rd_slice(&cur, range_len, &out->range_end) && base_rd_u64le(&cur, &out->horizon);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_vec_owner_row_encode(const struct fmt_vec_owner_row *row, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u64le(&cur, row->cluster) && base_wr_u64le(&cur, row->vec);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_vec_owner_row_decode(base_cursor *input, struct fmt_vec_owner_row *out)
{
    *out = (struct fmt_vec_owner_row){0};
    base_cursor cur = *input;
    bool ok = base_rd_u64le(&cur, &out->cluster) && base_rd_u64le(&cur, &out->vec);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_posting_head_encode(const struct fmt_posting_head *head, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_leb128(&cur, head->tf) && base_wr_leb128(&cur, head->doc_tokens);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_posting_head_decode(base_cursor *input, struct fmt_posting_head *out)
{
    *out = (struct fmt_posting_head){0};
    base_cursor cur = *input;
    bool ok = base_rd_leb128(&cur, &out->tf) && base_rd_leb128(&cur, &out->doc_tokens);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_ft_doc_tail_encode(const struct fmt_ft_doc_tail *tail, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u64le(&cur, tail->prop) && base_wr_leb128(&cur, tail->token_count);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_ft_doc_tail_decode(base_cursor *input, struct fmt_ft_doc_tail *out)
{
    *out = (struct fmt_ft_doc_tail){0};
    base_cursor cur = *input;
    bool ok = base_rd_u64le(&cur, &out->prop) && base_rd_leb128(&cur, &out->token_count);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_vec_cent_tail_encode(const struct fmt_vec_cent_tail *tail, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = (tail->flags & ~VEC_CENT_FLAGS_KNOWN) == 0 && base_wr_u64le(&cur, tail->member_count) &&
              base_wr_u8(&cur, tail->flags);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_vec_cent_tail_decode(base_cursor *input, struct fmt_vec_cent_tail *out)
{
    *out = (struct fmt_vec_cent_tail){0};
    base_cursor cur = *input;
    bool ok = base_rd_u64le(&cur, &out->member_count) && base_rd_u8(&cur, &out->flags) &&
              (out->flags & ~VEC_CENT_FLAGS_KNOWN) == 0;
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
