/* Inner and slotted-leaf cells, and the zone-map summary of an inner cell. */
#include "fmt_cursor.h"

/* The bytes of a cell value: an inline value of up to 1,000 bytes or a 32-byte fmt_lob, each preceded by a delta flag
 * byte in the delta tree. */
enum : uint32_t { INLINE_CELL_VALUE_MAX = FMT_INLINE_VALUE_MAX + 1, LOB_CELL_VALUE = 32 };

static bool leaf_value_len_valid(uint64_t len, bool is_lob)
{
    return is_lob ? len == LOB_CELL_VALUE || len == LOB_CELL_VALUE + 1 : len <= INLINE_CELL_VALUE_MAX;
}

/* The summary bytes are exactly one summary, so a child without a summary has the kind-0 byte; an unknown kind may
 * carry bytes that this build does not read. */
static bool summary_exact(cn_slice summary)
{
    if (summary.len == 0) return false;
    base_cursor cur = {summary.ptr, summary.ptr + summary.len};
    struct fmt_summary decoded;
    return fmt_summary_decode(&cur, &decoded) && (decoded.kind > FMT_SUMMARY_SIGNATURE || cur.p == cur.end);
}

bool fmt_inner_cell_encode(const struct fmt_inner_cell *cell, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = cell->key.len <= FMT_INNER_KEY_MAX && cell->summary.len <= FMT_INNER_SUMMARY_MAX &&
              summary_exact(cell->summary) && base_wr_u16le(&cur, (uint16_t)cell->key.len) &&
              base_wr_u16le(&cur, (uint16_t)cell->summary.len) && fmt_pref_encode(&cell->child, &cur) &&
              base_wr_u64le(&cur, cell->rows) && base_wr_bytes(&cur, cell->key.ptr, cell->key.len) &&
              base_wr_bytes(&cur, cell->summary.ptr, cell->summary.len);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_inner_cell_decode(base_cursor *input, struct fmt_inner_cell *out)
{
    *out = (struct fmt_inner_cell){0};
    base_cursor cur = *input;
    uint16_t key_len = 0;
    uint16_t sum_len = 0;
    bool ok = base_rd_u16le(&cur, &key_len) && base_rd_u16le(&cur, &sum_len) && key_len <= FMT_INNER_KEY_MAX &&
              sum_len <= FMT_INNER_SUMMARY_MAX && fmt_pref_decode(&cur, &out->child) &&
              base_rd_u64le(&cur, &out->rows) && fmt_rd_slice(&cur, key_len, &out->key) &&
              fmt_rd_slice(&cur, sum_len, &out->summary) && summary_exact(out->summary);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

bool fmt_leaf_cell_encode(const struct fmt_leaf_cell *cell, base_wcursor *out)
{
    base_wcursor cur = *out;
    uint16_t val_word = (uint16_t)(cell->value.len | (cell->value_is_lob ? FMT_CELL_LOB_FLAG : 0));
    bool ok = cell->key.len <= FMT_LEAF_KEY_MAX && leaf_value_len_valid(cell->value.len, cell->value_is_lob) &&
              base_wr_u16le(&cur, (uint16_t)cell->key.len) && base_wr_u16le(&cur, val_word) &&
              base_wr_bytes(&cur, cell->key.ptr, cell->key.len) &&
              base_wr_bytes(&cur, cell->value.ptr, cell->value.len);
    return fmt_wr_commit(out, cur, ok);
}

bool fmt_leaf_cell_decode(base_cursor *input, struct fmt_leaf_cell *out)
{
    *out = (struct fmt_leaf_cell){0};
    base_cursor cur = *input;
    uint16_t key_len = 0;
    uint16_t val_word = 0;
    bool ok = base_rd_u16le(&cur, &key_len) && base_rd_u16le(&cur, &val_word);
    uint16_t value_len = val_word & (uint16_t)~FMT_CELL_LOB_FLAG;
    out->value_is_lob = (val_word & FMT_CELL_LOB_FLAG) != 0;
    ok = ok && key_len <= FMT_LEAF_KEY_MAX && leaf_value_len_valid(value_len, out->value_is_lob) &&
         fmt_rd_slice(&cur, key_len, &out->key) && fmt_rd_slice(&cur, value_len, &out->value);
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}

/* Bits 12 through 15 do not name a tag class. */
static bool mask_valid(uint16_t type_mask)
{
    return type_mask < 2 * FMT_CLASS_OTHER;
}

bool fmt_summary_encode(const struct fmt_summary *summary, base_wcursor *out)
{
    base_wcursor cur = *out;
    bool ok = base_wr_u8(&cur, summary->kind);
    switch (summary->kind) {
    case FMT_SUMMARY_NONE: break;
    case FMT_SUMMARY_INT:
    case FMT_SUMMARY_FLOAT:
        ok = ok && mask_valid(summary->type_mask) && base_wr_u16le(&cur, summary->type_mask) &&
             base_wr_u64le(&cur, summary->min) && base_wr_u64le(&cur, summary->max) &&
             (summary->kind == FMT_SUMMARY_INT || base_wr_u8(&cur, summary->has_nan));
        break;
    case FMT_SUMMARY_PREFIX:
        ok = ok && mask_valid(summary->type_mask) && base_wr_u16le(&cur, summary->type_mask) &&
             base_wr_u64be(&cur, summary->min) && base_wr_u64be(&cur, summary->max);
        break;
    case FMT_SUMMARY_SIGNATURE: ok = ok && base_wr_u64le(&cur, summary->sig); break;
    default: ok = false;
    }
    return fmt_wr_commit(out, cur, ok);
}

/* An unknown kind decodes as the kind alone. It never lets a reader skip a child, so it is not treated as
 * corruption. */
bool fmt_summary_decode(base_cursor *input, struct fmt_summary *out)
{
    *out = (struct fmt_summary){0};
    base_cursor cur = *input;
    uint8_t has_nan = 0;
    bool ok = base_rd_u8(&cur, &out->kind);
    switch (out->kind) {
    case FMT_SUMMARY_INT:
    case FMT_SUMMARY_FLOAT:
        ok = ok && base_rd_u16le(&cur, &out->type_mask) && mask_valid(out->type_mask) &&
             base_rd_u64le(&cur, &out->min) && base_rd_u64le(&cur, &out->max) &&
             (out->kind == FMT_SUMMARY_INT || (base_rd_u8(&cur, &has_nan) && has_nan <= 1));
        out->has_nan = has_nan == 1;
        break;
    case FMT_SUMMARY_PREFIX:
        ok = ok && base_rd_u16le(&cur, &out->type_mask) && mask_valid(out->type_mask) &&
             base_rd_u64be(&cur, &out->min) && base_rd_u64be(&cur, &out->max);
        break;
    case FMT_SUMMARY_SIGNATURE: ok = ok && base_rd_u64le(&cur, &out->sig); break;
    default: break;
    }
    return fmt_rd_commit(input, cur, ok, out, sizeof *out);
}
