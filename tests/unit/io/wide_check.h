#ifndef CN_IO_WIDE_CHECK_H
#define CN_IO_WIDE_CHECK_H

#include "exec_internal.h"
#include "io_read.h"

enum : uint32_t { WIDE_NULL_COL = 599, WIDE_TEXT_COL = 699, WIDE_NULL_ROW = 7 };

/* The columns of one file: integers r * 10000 + c or, with flags, booleans (r + c) % 3 == 0. In both, column 599 is
 * null in row 7 and column 699 is the text "q,<r>". */
struct wide_shape {
    uint32_t cols;
    bool flags;
};

static inline bool wide_cell_is(const val_ref *value, uint32_t row, uint32_t f, bool flags)
{
    if (f == WIDE_NULL_COL && row == WIDE_NULL_ROW) return value->tag == FMT_TAG_NULL;
    if (f == WIDE_TEXT_COL) {
        char want[32];
        int n = snprintf(want, sizeof(want), "q,%u", row);
        return value->tag == FMT_TAG_STRING && value->u.s.len == (uint64_t)n &&
               memcmp(value->u.s.ptr, want, (size_t)n) == 0;
    }
    if (flags) return value->tag == ((row + f) % 3 == 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE);
    return value->tag == FMT_TAG_INTEGER && value->u.i == row * 10000 + f;
}

/* The overflow columns come from the row's iterator, so a whole row is read in linear time. */
static inline bool wide_row_is(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t row, uint64_t ordinal,
                               uint64_t sequence, bool flags)
{
    struct exec_ov_iter iter;
    if (exec_ov_open(ctx, batch, row, &iter) != CN_OK) return false;
    uint32_t at = 0;
    val_ref cur = {0};
    cn_status status = exec_ov_next(&iter, &at, &cur);
    bool have = status == CN_OK;
    if (!have && status != CN_EOF) return false;
    val_ref seq;
    exec_cell_get(batch, 0, row, &seq);
    if (seq.u.i != (int64_t)sequence) return false;
    for (uint32_t col = 1; col < batch->n_cols; col++) {
        val_ref value = {.tag = FMT_TAG_NULL};
        if (col < EXEC_COLS_MAX - 1) {
            exec_cell_get(batch, col, row, &value);
        } else if (have && at == col) {
            value = cur;
        }
        if (!wide_cell_is(&value, (uint32_t)ordinal, col - 1, flags)) return false;
        if (col < EXEC_COLS_MAX - 1 || !have || at != col) continue;
        status = exec_ov_next(&iter, &at, &cur);
        have = status == CN_OK;
        if (!have && status != CN_EOF) return false;
    }
    return true;
}

static inline bool wide_batch_is(struct exec_ctx *ctx, const struct exec_batch *batch, uint64_t *seen,
                                 uint64_t sequence_base, struct wide_shape shape)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    static const uint32_t probes[] = {EXEC_COLS_MAX - 1, 600, 700, 0};
    for (uint32_t row = 0; row < batch->rows; row++, (*seen)++) {
        if (!wide_row_is(ctx, batch, row, *seen, *seen + sequence_base, shape.flags)) return false;
        for (uint32_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
            uint32_t col = probes[i] == 0 ? shape.cols : probes[i];
            if (col > shape.cols) continue;
            val_ref value;
            if (exec_cell_read(ctx, batch, col, row, buf, &value) != CN_OK) return false;
            if (!wide_cell_is(&value, (uint32_t)*seen, col - 1, shape.flags)) return false;
        }
    }
    return true;
}

#endif
