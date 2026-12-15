#include "exec_internal.h"

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "REL and NODE cells copy val's little-endian body");

enum : uint32_t {
    BITS_WORD = 64,
    FIXED_TAG_MASK = 0xF8u,
    OV_COL = EXEC_COLS_MAX - 1, /* the overflow column of a wide batch, and its first logical column */
    /* A wide row's overflow body streams into a writer kept at the slab's top while the row is open. */
    OV_WRITER_BYTES = (sizeof(struct lob_writer) + alignof(struct lob_writer) - 1) & ~(alignof(struct lob_writer) - 1),
    OV_ENTRY_MAX = 2 + 1 + 2 + FMT_INLINE_VALUE_MAX,
};
static_assert(alignof(struct lob_writer) <= 64 && MEM_SLAB_BYTES % 64 == 0);

/* Transient row-building state lives in the header's reserved bytes and is zero between rows. */
struct row_state {
    uint32_t heap_start; /* heap_used when the row began */
    uint32_t ov_start;   /* slab offset of the open row's overflow body in the heap; 0 for none */
    uint32_t ov_next;    /* the overflow column after the last one set */
    uint32_t ov_nested;  /* temp large values the body names */
    uint8_t open;
    uint8_t overflow;
    uint8_t streaming; /* the body goes to the writer at the slab's top */
    uint8_t has_loc;   /* the body arrived whole as a large value: loc */
    lob_loc loc;
};
static_assert(sizeof(struct row_state) <= sizeof(((struct exec_batch *)nullptr)->reserved));

static struct row_state *row_state(struct exec_batch *batch)
{
    return (struct row_state *)(void *)batch->reserved;
}

/* A row's count of a temp large value; temps only ever makes the batch full early, so an aborted row leaves it. */
static cn_status temp_ref(struct exec_ctx *ctx, struct exec_batch *batch, const val_ref *value)
{
    CN_TRY(exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw));
    if (batch->temps < UINT16_MAX) batch->temps++;
    return CN_OK;
}

static struct lob_writer *ov_writer(struct exec_batch *batch)
{
    return (struct lob_writer *)(void *)((uint8_t *)batch + MEM_SLAB_BYTES - OV_WRITER_BYTES);
}

enum exec_body exec_tag_body(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_INTEGER:
    case FMT_TAG_FLOAT: return EXEC_BODY_SCALAR;
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_LIST:
    case FMT_TAG_VALUE_MAP:
    case FMT_TAG_OBJECT_PATH:
    case FMT_TAG_MAP:
    case FMT_TAG_PATH:
    case FMT_TAG_DECIMAL:
    case FMT_TAG_IRI:
    case FMT_TAG_RDF_LITERAL:
    case FMT_TAG_RDF_TRIPLE:
    case FMT_TAG_VECTOR:
    case FMT_TAG_SET:
    case FMT_TAG_PROPERTY: return EXEC_BODY_BYTES;
    case FMT_TAG_NULL:
    case FMT_TAG_FALSE:
    case FMT_TAG_TRUE:
    case FMT_TAG_UNBOUND: return EXEC_BODY_NONE;
    default: return EXEC_BODY_RAW;
    }
}

bool exec_tag_known(uint8_t tag)
{
    return tag <= FMT_TAG_OBJECT_PATH;
}

bool exec_value_write(base_wcursor *cursor, const val_ref *value)
{
    bool ok = base_wr_u8(cursor, value->tag);
    switch (exec_tag_body(value->tag)) {
    case EXEC_BODY_SCALAR: return ok && base_wr_u64le(cursor, (uint64_t)value->u.i);
    case EXEC_BODY_RAW: return ok && base_wr_bytes(cursor, value->u.raw, sizeof value->u.raw);
    case EXEC_BODY_BYTES:
        return ok && value->u.s.len <= FMT_INLINE_VALUE_MAX && base_wr_u16le(cursor, (uint16_t)value->u.s.len) &&
               base_wr_bytes(cursor, value->u.s.ptr, value->u.s.len);
    default: return ok;
    }
}

bool exec_value_read(base_cursor *cursor, val_ref *out)
{
    *out = (val_ref){0};
    uint64_t scalar = 0;
    uint16_t len = 0;
    const uint8_t *bytes = nullptr;
    if (!base_rd_u8(cursor, &out->tag) || !exec_tag_known(out->tag)) return false;
    switch (exec_tag_body(out->tag)) {
    case EXEC_BODY_SCALAR:
        if (!base_rd_u64le(cursor, &scalar)) return false;
        out->u.i = (int64_t)scalar;
        return true;
    case EXEC_BODY_RAW:
        if (!base_rd_bytes(cursor, sizeof out->u.raw, &bytes)) return false;
        memcpy(out->u.raw, bytes, sizeof out->u.raw);
        return true;
    case EXEC_BODY_BYTES:
        if (!base_rd_u16le(cursor, &len) || len > FMT_INLINE_VALUE_MAX || !base_rd_bytes(cursor, len, &bytes))
            return false;
        out->u.s = (cn_slice){bytes, len};
        return true;
    default: return true;
    }
}

static uint32_t col_width(uint8_t kind)
{
    static const uint8_t width[] = {[EXEC_COL_FIXED8] = 8,
                                    [EXEC_COL_CELL] = sizeof(struct exec_cell),
                                    [EXEC_COL_REL] = sizeof(struct exec_rel),
                                    [EXEC_COL_NODE] = sizeof(struct exec_node)};
    return kind < sizeof width ? width[kind] : sizeof(struct exec_cell);
}

static struct exec_col *dir(const struct exec_batch *batch)
{
    return (struct exec_col *)(void *)((uint8_t *)batch + EXEC_BATCH_HDR_BYTES);
}

static uint8_t *at(const struct exec_batch *batch, uint32_t off)
{
    return (uint8_t *)batch + off;
}

static uint32_t align8(uint32_t value)
{
    return (value + 7u) & ~7u;
}

static bool is_wide(const struct exec_batch *batch)
{
    return batch->n_cols > EXEC_COLS_MAX;
}

/* Physical columns: all of a narrow batch, the direct ones and the overflow column of a wide one. */
static uint32_t n_phys(const struct exec_batch *batch)
{
    return is_wide(batch) ? EXEC_COLS_MAX : batch->n_cols;
}

uint32_t exec_batch_phys(const struct exec_batch *batch)
{
    return n_phys(batch);
}

uint32_t exec_batch_direct(const struct exec_batch *batch)
{
    return is_wide(batch) ? OV_COL : batch->n_cols;
}

static bool def_ok(uint8_t kind, uint8_t flags)
{
    uint8_t tag = (uint8_t)(flags >> EXEC_COL_TAG_SHIFT);
    if ((flags & ~(FIXED_TAG_MASK | EXEC_COL_BOUND_BITMAP)) != 0) return false;
    if (kind == EXEC_COL_FIXED8) return tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT || tag == FMT_TAG_TRUE;
    return (kind == EXEC_COL_CELL || kind == EXEC_COL_REL || kind == EXEC_COL_NODE) && tag == 0;
}

/* What the layout depends on: the physical column count, the summed cell widths, the bitmap count, and whether the
 * slab keeps room for the overflow writer. */
struct shape {
    uint32_t n, width, bitmaps;
    bool wide;
};

static void shape_add(struct shape *shape, uint8_t kind, uint8_t flags)
{
    shape->n++;
    shape->width += col_width(kind);
    shape->bitmaps += 1u + (flags & EXEC_COL_BOUND_BITMAP);
}

/* Fixed bytes of one row: cells, selection entry and one bit per bitmap, rounded up to a byte. */
static uint32_t fixed_bytes(const struct shape *shape)
{
    return 2 + shape->width + (shape->bitmaps + 7) / 8;
}

uint32_t exec_row_fixed_bytes(const struct exec_batch *batch)
{
    struct shape shape = {0};
    for (uint32_t i = 0; i < n_phys(batch); i++) shape_add(&shape, dir(batch)[i].kind, dir(batch)[i].flags);
    return fixed_bytes(&shape);
}

static uint32_t first_vector(uint32_t n)
{
    return align8(EXEC_BATCH_HDR_BYTES + 8 * n);
}

/* The heap start for cap rows; the selection vector ends the vectors. */
static uint32_t layout_end(const struct shape *shape, uint32_t cap, uint32_t *sel_off)
{
    uint32_t words = (cap + BITS_WORD - 1) / BITS_WORD;
    *sel_off = first_vector(shape->n) + shape->width * cap + 8 * words * shape->bitmaps;
    return align8(*sel_off + 2 * cap);
}

/* The variable bytes a row of this fixed width may have. */
static uint32_t heap_min(uint32_t fixed)
{
    return fixed < EXEC_ROW_BYTES_MAX ? EXEC_ROW_BYTES_MAX - fixed : 0;
}

/* Capacity leaves a heap that takes the variable bytes of any row, and the overflow writer of a wide one. */
static uint32_t heap_reserve(const struct shape *shape)
{
    return heap_min(fixed_bytes(shape)) + (shape->wide ? OV_WRITER_BYTES : 0);
}

/* rows = clamp(usable / fixed_row_width, 1, 1,024), then lowered until the bitmaps' rounding fits too. */
static uint32_t capacity(const struct shape *shape, uint32_t *sel_off, uint32_t *heap_start)
{
    uint32_t fixed = fixed_bytes(shape);
    uint32_t reserve = first_vector(shape->n) + heap_reserve(shape);
    uint32_t cap = reserve < MEM_SLAB_BYTES ? (MEM_SLAB_BYTES - reserve) / fixed : 0;
    cap = cap > EXEC_BATCH_ROWS_MAX ? EXEC_BATCH_ROWS_MAX : cap == 0 ? 1 : cap;
    *heap_start = layout_end(shape, cap, sel_off);
    while (cap > 1 && *heap_start + heap_reserve(shape) > MEM_SLAB_BYTES)
        *heap_start = layout_end(shape, --cap, sel_off);
    return *heap_start + heap_reserve(shape) > MEM_SLAB_BYTES ? 0 : cap;
}

/* Each vector's offset: the previous ones' cells and bitmaps for cap rows. */
static uint32_t next_offset(uint32_t off, uint8_t kind, uint8_t flags, uint32_t cap)
{
    uint32_t words = (cap + BITS_WORD - 1) / BITS_WORD;
    return off + col_width(kind) * cap + 8 * words * (1u + (flags & EXEC_COL_BOUND_BITMAP));
}

/* The physical column definitions: cols, with the overflow column in place of the last one of a wide schema. */
static struct exec_col_def phys_def(const struct exec_col_def *cols, uint32_t n_cols, uint32_t col)
{
    return n_cols > EXEC_COLS_MAX && col == OV_COL ? (struct exec_col_def){EXEC_COL_CELL, 0, 0} : cols[col];
}

cn_status exec_batch_init(struct exec_batch *dest, const struct exec_col_def *cols, uint32_t n_cols, uint64_t morsel,
                          uint64_t batch)
{
    if (n_cols > EXEC_SCHEMA_COLS_MAX) return CN_ERR_INTERNAL;
    uint32_t phys = n_cols > EXEC_COLS_MAX ? EXEC_COLS_MAX : n_cols;
    struct shape shape = {.wide = n_cols > EXEC_COLS_MAX};
    for (uint32_t i = 0; i < phys; i++) {
        struct exec_col_def def = phys_def(cols, n_cols, i);
        if (!def_ok(def.kind, def.flags)) return CN_ERR_INTERNAL;
        shape_add(&shape, def.kind, def.flags);
    }
    uint32_t sel = 0;
    uint32_t heap = 0;
    uint32_t cap = capacity(&shape, &sel, &heap);
    if (cap == 0) return CN_ERR_INTERNAL;
    memset(dest, 0, sizeof *dest);
    struct exec_col *column = dir(dest);
    uint32_t off = first_vector(phys);
    memset(column + phys, 0, off - EXEC_BATCH_HDR_BYTES - 8 * phys);
    for (uint32_t i = 0; i < phys; i++) {
        struct exec_col_def def = phys_def(cols, n_cols, i);
        column[i] = (struct exec_col){off, def.kind, def.flags, def.group};
        off = next_offset(off, def.kind, def.flags, cap);
    }
    dest->n_cols = (uint16_t)n_cols;
    dest->capacity = (uint16_t)cap;
    dest->sel_off = sel;
    dest->heap_start = heap;
    dest->morsel = morsel;
    dest->batch = batch;
    exec_batch_clear(dest);
    return CN_OK;
}

void exec_batch_clear(struct exec_batch *batch)
{
    batch->rows = 0;
    batch->n_sel = 0;
    batch->has_sel = 0;
    batch->heap_used = 0;
    batch->temps = 0;
    memset(batch->reserved, 0, sizeof batch->reserved);
    uint32_t words = (batch->capacity + BITS_WORD - 1u) / BITS_WORD;
    for (uint32_t i = 0; i < n_phys(batch); i++) {
        const struct exec_col *column = &dir(batch)[i];
        uint32_t bitmaps = 1u + (column->flags & EXEC_COL_BOUND_BITMAP);
        memset(at(batch, column->offset + col_width(column->kind) * batch->capacity), 0, (size_t)8 * words * bitmaps);
    }
}

static uint64_t *valid_words(const struct exec_batch *batch, uint32_t col)
{
    const struct exec_col *column = &dir(batch)[col];
    return (uint64_t *)(void *)at(batch, column->offset + col_width(column->kind) * batch->capacity);
}

static uint64_t *bound_words(const struct exec_batch *batch, uint32_t col)
{
    if ((dir(batch)[col].flags & EXEC_COL_BOUND_BITMAP) == 0) return nullptr;
    return valid_words(batch, col) + (batch->capacity + BITS_WORD - 1u) / BITS_WORD;
}

static bool bit_get(const uint64_t *words, uint32_t idx)
{
    return (words[idx / BITS_WORD] >> (idx % BITS_WORD) & 1u) != 0;
}

static void bit_put(uint64_t *words, uint32_t idx, bool flag)
{
    uint64_t mask = 1ull << (idx % BITS_WORD);
    words[idx / BITS_WORD] = flag ? words[idx / BITS_WORD] | mask : words[idx / BITS_WORD] & ~mask;
}

// cppcheck-suppress-begin constParameterPointer ; exec.h fixes these signatures; callers write through the result
uint64_t *exec_col_fixed(struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch) && dir(batch)[col].kind == EXEC_COL_FIXED8);
    return (uint64_t *)(void *)at(batch, dir(batch)[col].offset);
}

struct exec_rel *exec_col_rel(struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch) && dir(batch)[col].kind == EXEC_COL_REL);
    return (struct exec_rel *)(void *)at(batch, dir(batch)[col].offset);
}

struct exec_cell *exec_col_cells(struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch) && dir(batch)[col].kind == EXEC_COL_CELL);
    return (struct exec_cell *)(void *)at(batch, dir(batch)[col].offset);
}

struct exec_node *exec_col_node(struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch) && dir(batch)[col].kind == EXEC_COL_NODE);
    return (struct exec_node *)(void *)at(batch, dir(batch)[col].offset);
}

uint8_t exec_col_kind_of(const struct exec_batch *batch, uint32_t col)
{
    return col < exec_batch_direct(batch) ? dir(batch)[col].kind : 0;
}

uint8_t exec_col_flags_of(const struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch));
    return dir(batch)[col].flags;
}

uint64_t *exec_col_valid(struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch));
    return valid_words(batch, col);
}

uint64_t *exec_col_bound(struct exec_batch *batch, uint32_t col)
{
    CN_ASSERT(col < exec_batch_direct(batch));
    return bound_words(batch, col);
}

uint16_t *exec_batch_sel(struct exec_batch *batch)
{
    return (uint16_t *)(void *)at(batch, batch->sel_off);
}
// cppcheck-suppress-end constParameterPointer

uint32_t exec_batch_bytes(const struct exec_batch *batch)
{
    return batch->heap_start + batch->heap_used;
}

bool exec_batch_span(const struct exec_batch *batch, uint32_t i, uint32_t *off, uint32_t *len)
{
    const uint32_t phys = n_phys(batch);
    const uint32_t words = (batch->capacity + BITS_WORD - 1u) / BITS_WORD;
    if (i < 2) {
        *off = i == 0 ? 0 : EXEC_BATCH_HDR_BYTES;
        *len = i == 0 ? EXEC_BATCH_HDR_BYTES : first_vector(phys) - EXEC_BATCH_HDR_BYTES;
        return true;
    }
    i -= 2;
    if (i < 2 * phys) {
        const struct exec_col *column = &dir(batch)[i / 2];
        const uint32_t width = col_width(column->kind);
        *off = column->offset + (i % 2 == 0 ? 0 : width * batch->capacity);
        *len = i % 2 == 0 ? width * batch->rows : 8 * words * (1u + (column->flags & EXEC_COL_BOUND_BITMAP));
        return true;
    }
    i -= 2 * phys;
    *off = i == 0 ? batch->sel_off : batch->heap_start;
    *len = i == 0 ? 2u * batch->n_sel : batch->heap_used;
    return i < 2;
}

bool exec_batch_flat(const struct exec_batch *batch)
{
    for (uint32_t i = 0; i < EXEC_COLS_MAX / 64; i++)
        if (batch->unflat[i] != 0) return false;
    return true;
}

void exec_batch_assert_flat(const struct exec_batch *batch, uint32_t group)
{
    CN_ASSERT(group < EXEC_COLS_MAX && (batch->unflat[group / 64] >> (group % 64) & 1u) == 0);
}

static struct exec_cell *cell_at(const struct exec_batch *batch, uint32_t col, uint32_t row)
{
    return (struct exec_cell *)(void *)at(batch, dir(batch)[col].offset) + row;
}

void exec_cell_phys_get(const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out)
{
    CN_ASSERT(col < n_phys(batch) && row < batch->capacity);
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (!bit_get(valid_words(batch, col), row)) {
        const uint64_t *bound = bound_words(batch, col);
        if (bound != nullptr && !bit_get(bound, row)) out->tag = FMT_TAG_UNBOUND;
        return;
    }
    const struct exec_col *column = &dir(batch)[col];
    if (column->kind == EXEC_COL_FIXED8) {
        uint64_t value = ((const uint64_t *)(const void *)at(batch, column->offset))[row];
        out->tag = (uint8_t)(column->flags >> EXEC_COL_TAG_SHIFT);
        if (out->tag == FMT_TAG_TRUE) out->tag = value != 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE;
        memcpy(&out->u.i, &value, sizeof value);
        if (out->tag == FMT_TAG_TRUE || out->tag == FMT_TAG_FALSE) out->u.i = 0;
    } else if (column->kind != EXEC_COL_CELL) {
        out->tag = column->kind == EXEC_COL_REL ? FMT_TAG_RELATIONSHIP : FMT_TAG_NODE;
        memcpy(out->u.raw, at(batch, column->offset + row * col_width(column->kind)), col_width(column->kind));
    } else {
        const struct exec_cell *cell = cell_at(batch, col, row);
        out->tag = cell->tag;
        if (cell->heap_off != 0)
            out->u.s = (cn_slice){at(batch, cell->heap_off), cell->u.len};
        else
            memcpy(out->u.raw, cell->u.raw, sizeof cell->u.raw);
    }
}

void exec_cell_get(const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out)
{
    CN_ASSERT(col < exec_batch_direct(batch));
    exec_cell_phys_get(batch, col, row, out);
}

/* Overflow bodies: entries in column order, each the column as u16 LE and the value as exec_value_write writes it;
 * a null column has no entry. Read in order from the heap or from a temp large value. */
struct ov_cursor {
    base_cursor inline_cur;
    const struct run_ctx *run;
    lob_loc loc;
    uint64_t pos;
    uint32_t n_cols;
    uint32_t next; /* the smallest column the next entry may have */
    bool large;
};

static cn_status ov_open(struct ov_cursor *cursor, const struct run_ctx *run, const val_ref *body, uint32_t n_cols)
{
    *cursor = (struct ov_cursor){.n_cols = n_cols, .next = OV_COL, .large = body->tag == FMT_TAG_LOB_REF};
    if (!cursor->large) {
        cursor->inline_cur = (base_cursor){body->u.s.ptr, body->u.s.ptr + body->u.s.len};
        return CN_OK;
    }
    cursor->run = run;
    memcpy(&cursor->loc, body->u.raw, sizeof cursor->loc);
    return CN_OK;
}

/* Exactly n bytes of a large body; at_start makes a clean end CN_EOF. */
static cn_status ov_take(struct ov_cursor *cursor, uint8_t *dst, uint32_t n, bool at_start)
{
    for (uint32_t done = 0; done < n;) {
        uint32_t got = 0;
        cn_status status = lob_read(cursor->run->pool, nullptr, &cursor->loc, cursor->pos, dst + done, n - done, &got);
        if (status == CN_EOF && at_start && done == 0) return CN_EOF;
        if (status == CN_EOF || (status == CN_OK && got == 0)) return CN_ERR_CORRUPT_TEMP;
        CN_TRY(status);
        done += got;
        cursor->pos += got;
    }
    return CN_OK;
}

/* The next entry, CN_EOF after the last; buf (FMT_INLINE_VALUE_MAX bytes) holds a large body's content. */
static cn_status ov_next(struct ov_cursor *cursor, uint8_t *buf, uint32_t *col, val_ref *out)
{
    uint16_t idx = 0;
    if (!cursor->large) {
        if (cursor->inline_cur.p == cursor->inline_cur.end) return CN_EOF;
        if (!base_rd_u16le(&cursor->inline_cur, &idx) || !exec_value_read(&cursor->inline_cur, out))
            return CN_ERR_CORRUPT_TEMP;
    } else {
        uint8_t head[3];
        uint8_t fixed[sizeof out->u.raw];
        CN_TRY(ov_take(cursor, head, sizeof head, true));
        idx = (uint16_t)(head[0] | head[1] << 8);
        *out = (val_ref){.tag = head[2]};
        if (!exec_tag_known(out->tag)) return CN_ERR_CORRUPT_TEMP;
        switch (exec_tag_body(out->tag)) {
        case EXEC_BODY_SCALAR:
            CN_TRY(ov_take(cursor, fixed, 8, false));
            memcpy(&out->u.i, fixed, 8);
            break;
        case EXEC_BODY_RAW: CN_TRY(ov_take(cursor, out->u.raw, sizeof out->u.raw, false)); break;
        case EXEC_BODY_BYTES: {
            CN_TRY(ov_take(cursor, fixed, 2, false));
            uint32_t len = fixed[0] | (uint32_t)fixed[1] << 8;
            if (len > FMT_INLINE_VALUE_MAX) return CN_ERR_CORRUPT_TEMP;
            if (buf == nullptr) return CN_ERR_INTERNAL; /* only an inline body is read without one */
            CN_TRY(ov_take(cursor, buf, len, false));
            out->u.s = (cn_slice){buf, len};
            break;
        }
        default: break;
        }
    }
    if (idx < cursor->next || idx >= cursor->n_cols || out->tag == FMT_TAG_NULL) return CN_ERR_CORRUPT_TEMP;
    cursor->next = idx + 1u;
    *col = idx;
    return CN_OK;
}

static cn_status ov_corrupt(struct exec_ctx *ctx, cn_status status)
{
    if (status == CN_ERR_CORRUPT_TEMP) return base_error_set(ctx->run.error, status, 0, "temp overflow column");
    return status;
}

cn_status exec_cell_read(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t col, uint32_t row, uint8_t *buf,
                         val_ref *out)
{
    if (col < exec_batch_direct(batch)) {
        exec_cell_get(batch, col, row, out);
        return CN_OK;
    }
    CN_ASSERT(col < batch->n_cols);
    val_ref body;
    exec_cell_phys_get(batch, OV_COL, row, &body);
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (body.tag == FMT_TAG_NULL) return CN_OK;
    struct ov_cursor cursor;
    CN_TRY(ov_open(&cursor, &ctx->run, &body, batch->n_cols));
    for (;;) {
        uint32_t at_col = 0;
        val_ref value;
        cn_status status = ov_next(&cursor, buf, &at_col, &value);
        if (status == CN_EOF || (status == CN_OK && at_col > col)) return CN_OK;
        if (status != CN_OK) return ov_corrupt(ctx, status);
        if (at_col == col) {
            *out = value;
            return CN_OK;
        }
    }
}

cn_status exec_ov_open_body(struct exec_ctx *ctx, const val_ref *body, uint32_t n_cols, struct exec_ov_iter *iter)
{
    static_assert(sizeof(struct ov_cursor) <= sizeof iter->state);
    iter->ctx = ctx;
    iter->done = body->tag == FMT_TAG_NULL;
    if (iter->done) return CN_OK;
    return ov_corrupt(ctx, ov_open((struct ov_cursor *)(void *)iter->state, &ctx->run, body, n_cols));
}

cn_status exec_ov_open(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t row, struct exec_ov_iter *iter)
{
    val_ref body = {.tag = FMT_TAG_NULL};
    if (is_wide(batch)) exec_cell_phys_get(batch, OV_COL, row, &body);
    return exec_ov_open_body(ctx, &body, batch->n_cols, iter);
}

cn_status exec_ov_next(struct exec_ov_iter *iter, uint32_t *col, val_ref *out)
{
    if (iter->done) return CN_EOF;
    cn_status status = ov_next((struct ov_cursor *)(void *)iter->state, iter->buf, col, out);
    iter->done = status != CN_OK;
    return status == CN_EOF ? CN_EOF : ov_corrupt(iter->ctx, status);
}

cn_status exec_row_read(struct exec_ctx *ctx, struct exec_row_reader *reader, const struct exec_batch *batch,
                        uint32_t row, uint32_t col, val_ref *out)
{
    if (col < exec_batch_direct(batch)) {
        exec_cell_get(batch, col, row, out);
        return CN_OK;
    }
    CN_ASSERT(col < batch->n_cols);
    if (!reader->open || col < reader->last) {
        CN_TRY(exec_ov_open(ctx, batch, row, &reader->iter));
        reader->open = true;
        reader->ahead = false;
    }
    reader->last = col;
    while (!reader->ahead || reader->at < col) {
        cn_status status = exec_ov_next(&reader->iter, &reader->at, &reader->value);
        if (status == CN_EOF)
            reader->at = UINT32_MAX;
        else
            CN_TRY(status);
        reader->ahead = true;
    }
    *out = reader->at == col ? reader->value : (val_ref){.tag = FMT_TAG_NULL};
    return CN_OK;
}

/* Adds or gives back one reference on each temp large value a body names, also when it is itself a large value whose
 * own references the table walks at its drop. */
static cn_status body_refs(struct exec_lobs *lobs, const struct run_ctx *run, const val_ref *body, uint32_t n_cols,
                           bool add)
{
    if (body->tag == FMT_TAG_LOB_REF) {
        if (!add) exec_lob_unref(lobs, (const lob_loc *)(const void *)body->u.raw);
        return add ? exec_lob_ref(lobs, (const lob_loc *)(const void *)body->u.raw) : CN_OK;
    }
    struct ov_cursor cursor;
    CN_TRY(ov_open(&cursor, run, body, n_cols));
    for (;;) {
        uint32_t col = 0;
        val_ref value;
        cn_status status = ov_next(&cursor, nullptr, &col, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (!exec_lob_is_temp(run, &value)) continue;
        if (add)
            CN_TRY(exec_lob_ref(lobs, (const lob_loc *)(const void *)value.u.raw));
        else
            exec_lob_unref(lobs, (const lob_loc *)(const void *)value.u.raw);
    }
}

cn_status exec_body_refs(struct exec_ctx *ctx, const val_ref *body, uint32_t n_cols, bool add)
{
    return ov_corrupt(ctx, body_refs(ctx->lobs, &ctx->run, body, n_cols, add));
}

void exec_ov_body_drop(struct exec_lobs *lobs, const struct run_ctx *run, const lob_loc *loc)
{
    val_ref body = {.tag = FMT_TAG_LOB_REF};
    memcpy(body.u.raw, loc, sizeof *loc);
    struct ov_cursor cursor;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    if (ov_open(&cursor, run, &body, EXEC_SCHEMA_COLS_MAX) != CN_OK) return; /* the rest waits for the table's close */
    for (;;) {
        uint32_t col = 0;
        val_ref value;
        if (ov_next(&cursor, buf, &col, &value) != CN_OK) return;
        if (exec_lob_is_temp(run, &value)) exec_lob_unref(lobs, (const lob_loc *)(const void *)value.u.raw);
    }
}

/* Zero cells and null bits for row; bound marks it bound where the column keeps that bitmap. */
// cppcheck-suppress constParameterPointer ; the row is written through the batch
static void row_reset(struct exec_batch *batch, uint32_t row, bool bound)
{
    for (uint32_t col = 0; col < n_phys(batch); col++) {
        const struct exec_col *column_c = &dir(batch)[col];
        memset(at(batch, column_c->offset + row * col_width(column_c->kind)), 0, col_width(column_c->kind));
        bit_put(valid_words(batch, col), row, false);
        uint64_t *words = bound_words(batch, col);
        if (words != nullptr) bit_put(words, row, bound);
    }
}

cn_status exec_batch_row_begin(struct exec_batch *batch)
{
    struct row_state *rstate = row_state(batch);
    CN_ASSERT(!rstate->open);
    if (batch->rows == batch->capacity || batch->temps >= EXEC_BATCH_TEMPS) return CN_PENDING;
    row_reset(batch, batch->rows, true);
    *rstate = (struct row_state){.heap_start = batch->heap_used, .ov_next = OV_COL, .open = 1};
    return CN_OK;
}

void exec_batch_pad_unbound(struct exec_batch *batch, uint32_t first, uint32_t end)
{
    CN_ASSERT(row_state(batch)->open);
    uint32_t direct = exec_batch_direct(batch);
    for (uint32_t col = first; col < end && col < direct; col++) {
        uint64_t *bound = bound_words(batch, col);
        if (bound != nullptr) bit_put(bound, batch->rows, false);
    }
}

/* The open row's overflow body bytes in the heap. */
static uint32_t ov_len(struct exec_batch *batch)
{
    const struct row_state *rstate = row_state(batch);
    return rstate->ov_start == 0 ? 0 : batch->heap_start + batch->heap_used - rstate->ov_start;
}

/* Bytes of the open row's direct bodies in the heap. */
static uint32_t row_var(struct exec_batch *batch)
{
    return batch->heap_used - row_state(batch)->heap_start - ov_len(batch);
}

static uint32_t heap_free(struct exec_batch *batch)
{
    uint32_t top = MEM_SLAB_BYTES - (row_state(batch)->streaming ? OV_WRITER_BYTES : 0);
    return top - batch->heap_start - batch->heap_used;
}

/* The open row's largest body in the heap: its column, or UINT32_MAX with *len 0. */
static uint32_t largest_body(const struct exec_batch *batch, uint64_t *len)
{
    uint32_t best = UINT32_MAX;
    *len = 0;
    for (uint32_t col = 0; col < exec_batch_direct(batch); col++) {
        if (dir(batch)[col].kind != EXEC_COL_CELL || !bit_get(valid_words(batch, col), batch->rows)) continue;
        const struct exec_cell *cell = cell_at(batch, col, batch->rows);
        if (cell->heap_off != 0 && cell->u.len > *len) best = col, *len = cell->u.len;
    }
    return best;
}

/* Spills the open row's body of column best to a temp large value and closes the gap it leaves in the heap. */
static cn_status spill_body(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t best)
{
    uint32_t row = batch->rows;
    struct exec_cell *cell = cell_at(batch, best, row);
    uint64_t best_len = cell->u.len;
    val_ref src_value = {.tag = cell->tag, .u.s = {at(batch, cell->heap_off), cell->u.len}};
    val_ref ref;
    CN_TRY(exec_lob_spill(ctx, &src_value, &ref));
    uint32_t hole = cell->heap_off;
    uint32_t len = (uint32_t)best_len;
    uint32_t end = batch->heap_start + batch->heap_used;
    memmove(at(batch, hole), at(batch, hole + len), end - hole - len);
    batch->heap_used -= len;
    for (uint32_t col = 0; col < exec_batch_direct(batch); col++) {
        if (dir(batch)[col].kind != EXEC_COL_CELL) continue;
        struct exec_cell *other = cell_at(batch, col, row);
        if (other->heap_off > hole) other->heap_off -= len;
    }
    if (row_state(batch)->ov_start > hole) row_state(batch)->ov_start -= len;
    *cell = (struct exec_cell){.tag = FMT_TAG_LOB_REF};
    memcpy(cell->u.raw, ref.u.raw, sizeof cell->u.raw);
    return CN_OK;
}

// cppcheck-suppress constParameterPointer ; the cell is written through the batch
static cn_status put_fixed(struct exec_batch *batch, uint32_t col, uint32_t row, const val_ref *value)
{
    const struct exec_col *column = &dir(batch)[col];
    uint8_t tag = (uint8_t)(column->flags >> EXEC_COL_TAG_SHIFT);
    uint64_t bits = 0;
    if (tag == FMT_TAG_TRUE && (value->tag == FMT_TAG_TRUE || value->tag == FMT_TAG_FALSE))
        bits = value->tag == FMT_TAG_TRUE;
    else if (value->tag == tag)
        memcpy(&bits, &value->u.i, sizeof bits);
    else
        return CN_ERR_INTERNAL;
    ((uint64_t *)(void *)at(batch, column->offset))[row] = bits;
    return CN_OK;
}

/* Copies len bytes into the open row's heap below its overflow body; the slab offset, or 0 when they do not fit. */
static uint32_t heap_put(struct exec_batch *batch, const uint8_t *bytes, uint32_t len)
{
    struct row_state *rstate = row_state(batch);
    if (len > heap_free(batch)) return 0;
    uint32_t end = batch->heap_start + batch->heap_used;
    uint32_t off = rstate->ov_start != 0 ? rstate->ov_start : end;
    memmove(at(batch, off + len), at(batch, off), end - off);
    if (len > 0) memcpy(at(batch, off), bytes, len);
    if (rstate->ov_start != 0) rstate->ov_start += len;
    batch->heap_used += len;
    return off;
}

/* Moves the heap body into a temp large value written at the slab's top; false when the writer has no room. */
static cn_status ov_stream(struct exec_ctx *ctx, struct exec_batch *batch, bool *started)
{
    struct row_state *rstate = row_state(batch);
    uint32_t body = ov_len(batch);
    *started = batch->heap_start + batch->heap_used - body <= MEM_SLAB_BYTES - OV_WRITER_BYTES;
    if (!*started) return CN_OK;
    struct lob_writer *writer = ov_writer(batch);
    struct lob_target target = {.ctx = &ctx->run};
    memset(writer, 0, sizeof *writer);
    cn_status status = lob_write_begin(writer, &target, FMT_TAG_BYTES);
    if (status == CN_OK && body > 0) status = lob_write(writer, (cn_slice){at(batch, rstate->ov_start), body});
    if (status != CN_OK) {
        lob_write_abort(writer); /* the body stays in the heap */
        *started = false;
        return status;
    }
    rstate->streaming = 1;
    batch->heap_used -= body;
    rstate->ov_start = 0;
    return CN_OK;
}

static cn_status ov_set(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t col, const val_ref *value)
{
    struct row_state *rstate = row_state(batch);
    if (col < rstate->ov_next || rstate->has_loc) return CN_ERR_INTERNAL; /* overflow columns go in order, once */
    rstate->ov_next = col + 1;
    if (value->tag == FMT_TAG_NULL) return CN_OK;
    if (!exec_tag_known(value->tag)) return CN_ERR_INTERNAL;
    uint8_t entry[OV_ENTRY_MAX];
    base_wcursor cursor = {entry, entry + sizeof entry};
    if (!base_wr_u16le(&cursor, (uint16_t)col) || !exec_value_write(&cursor, value)) return CN_ERR_INTERNAL;
    uint32_t len = (uint32_t)(cursor.p - entry);
    if (!rstate->streaming && (ov_len(batch) + len > FMT_INLINE_VALUE_MAX || len > heap_free(batch))) {
        bool started = false;
        if (ov_len(batch) + len > FMT_INLINE_VALUE_MAX || batch->rows == 0) CN_TRY(ov_stream(ctx, batch, &started));
        if (!started) {
            rstate->overflow = 1; /* a fresh batch takes it */
            return CN_OK;
        }
    }
    /* The reference is taken before the entry is stored, so a dropped row never gives back one it did not take. */
    bool temp = exec_lob_is_temp(&ctx->run, value);
    if (temp) CN_TRY(temp_ref(ctx, batch, value));
    cn_status status = CN_OK;
    if (rstate->streaming) {
        status = lob_write(ov_writer(batch), (cn_slice){entry, len});
    } else {
        if (rstate->ov_start == 0) rstate->ov_start = batch->heap_start + batch->heap_used;
        memcpy(at(batch, batch->heap_start + batch->heap_used), entry, len);
        batch->heap_used += len;
    }
    if (status != CN_OK && temp) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw);
    if (status == CN_OK) rstate->ov_nested += temp;
    return status;
}

cn_status exec_batch_cell_set(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t col, const val_ref *value)
{
    struct row_state *rstate = row_state(batch);
    CN_ASSERT(rstate->open && col < batch->n_cols);
    if (col >= exec_batch_direct(batch)) return ov_set(ctx, batch, col, value);
    uint32_t row = batch->rows;
    const struct exec_col *column = &dir(batch)[col];
    if (value->tag == FMT_TAG_NULL || value->tag == FMT_TAG_UNBOUND) {
        uint64_t *bound = bound_words(batch, col);
        if (value->tag == FMT_TAG_UNBOUND && bound == nullptr && column->kind != EXEC_COL_CELL) return CN_ERR_INTERNAL;
        if (bound != nullptr) {
            bit_put(bound, row, value->tag == FMT_TAG_NULL);
            return CN_OK;
        }
        if (value->tag == FMT_TAG_NULL) return CN_OK;
    }
    if (!exec_tag_known(value->tag)) return CN_ERR_INTERNAL;
    if (column->kind == EXEC_COL_FIXED8) {
        CN_TRY(put_fixed(batch, col, row, value));
    } else if (column->kind != EXEC_COL_CELL) {
        if (value->tag != (column->kind == EXEC_COL_REL ? FMT_TAG_RELATIONSHIP : FMT_TAG_NODE)) return CN_ERR_INTERNAL;
        memcpy(at(batch, column->offset + row * col_width(column->kind)), value->u.raw, col_width(column->kind));
    } else {
        struct exec_cell *cell = cell_at(batch, col, row);
        if (bit_get(valid_words(batch, col), row) && cell->heap_off != 0) return CN_ERR_INTERNAL; /* set once */
        val_ref stored = *value;
        if (exec_tag_body(value->tag) == EXEC_BODY_BYTES) {
            if (value->u.s.len > FMT_INLINE_VALUE_MAX) return CN_ERR_INTERNAL;
            uint32_t len = (uint32_t)value->u.s.len;
            uint32_t limit = heap_min(exec_row_fixed_bytes(batch));
            while (row_var(batch) + len > limit) { /* largest first, the new value among them */
                uint64_t largest = 0;
                uint32_t best = largest_body(batch, &largest);
                if (largest < len) {
                    CN_TRY(exec_lob_spill(ctx, value, &stored));
                    break;
                }
                CN_TRY(spill_body(ctx, batch, best));
            }
        }
        *cell = (struct exec_cell){.tag = stored.tag};
        if (exec_tag_body(stored.tag) == EXEC_BODY_BYTES) {
            uint32_t len = (uint32_t)stored.u.s.len;
            uint32_t off = heap_put(batch, stored.u.s.ptr, len);
            if (off == 0) {
                rstate->overflow = 1; /* the row goes to the next batch */
            } else {
                cell->heap_off = off; /* an empty body still lives in the heap */
                cell->u.len = len;
            }
        } else {
            memcpy(cell->u.raw, stored.u.raw, sizeof cell->u.raw);
            if (stored.tag == FMT_TAG_LOB_REF && value->tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, value))
                CN_TRY(temp_ref(ctx, batch, value));
        }
    }
    bit_put(valid_words(batch, col), row, true);
    return CN_OK;
}

bool exec_cell_copy_fixed(const struct exec_batch *batch, uint32_t col, uint32_t row, struct exec_batch *out,
                          uint32_t out_col)
{
    CN_ASSERT(row_state(out)->open && col < exec_batch_direct(batch) && row < batch->capacity);
    if (out_col >= exec_batch_direct(out)) return false;
    const struct exec_col *from = &dir(batch)[col];
    const struct exec_col *to = &dir(out)[out_col];
    if (from->kind == EXEC_COL_CELL || from->kind != to->kind || from->flags != to->flags) return false;
    const uint32_t out_row = out->rows;
    if (bit_get(valid_words(batch, col), row)) {
        const uint32_t width = col_width(from->kind);
        memcpy(at(out, to->offset + out_row * width), at(batch, from->offset + row * width), width);
        bit_put(valid_words(out, out_col), out_row, true);
    } else if (from->flags & EXEC_COL_BOUND_BITMAP) {
        bit_put(bound_words(out, out_col), out_row, bit_get(bound_words(batch, col), row));
    }
    return true;
}

static void bits_fill(uint64_t *words, uint32_t first, uint32_t n)
{
    for (uint32_t idx = first; idx < first + n;) {
        const uint32_t bit = idx % BITS_WORD;
        const uint32_t take = n - (idx - first) < BITS_WORD - bit ? n - (idx - first) : BITS_WORD - bit;
        words[idx / BITS_WORD] |= (take == BITS_WORD ? UINT64_MAX : (1ull << take) - 1) << bit;
        idx += take;
    }
}

/* n copies of one fixed cell; each width is copied with stores of its own size. */
static void cells_repeat(uint8_t *cells, const uint8_t *cell, uint32_t width, uint32_t n)
{
    switch (width) {
    case 8:
        for (uint32_t i = 0; i < n; i++) memcpy(cells + (size_t)i * 8, cell, 8);
        break;
    case sizeof(struct exec_node):
        for (uint32_t i = 0; i < n; i++) memcpy(cells + i * sizeof(struct exec_node), cell, sizeof(struct exec_node));
        break;
    default:
        for (uint32_t i = 0; i < n; i++) memcpy(cells + i * sizeof(struct exec_rel), cell, sizeof(struct exec_rel));
    }
}

bool exec_batch_fixed_prefix(const struct exec_batch *batch, const struct exec_batch *out)
{
    if (is_wide(batch) || is_wide(out) || batch->n_cols > out->n_cols) return false;
    for (uint32_t col = 0; col < out->n_cols; col++) {
        const struct exec_col *to = &dir(out)[col];
        if (to->kind == EXEC_COL_CELL) return false;
        if (col < batch->n_cols && (dir(batch)[col].kind != to->kind || dir(batch)[col].flags != to->flags))
            return false;
    }
    return true;
}

uint32_t exec_rows_repeat(const struct exec_batch *batch, uint32_t row, struct exec_batch *out, uint32_t n)
{
    const uint32_t first = out->rows;
    CN_ASSERT(!row_state(out)->open && n <= (uint32_t)out->capacity - first && row < batch->rows);
    for (uint32_t col = 0; col < out->n_cols; col++) {
        const struct exec_col *to = &dir(out)[col];
        const uint32_t width = col_width(to->kind);
        uint8_t *cells = at(out, to->offset + first * width);
        bool bound = true;
        if (col < batch->n_cols) {
            const uint8_t *cell = at(batch, dir(batch)[col].offset + row * width);
            cells_repeat(cells, cell, width, n);
            if (bit_get(valid_words(batch, col), row)) bits_fill(valid_words(out, col), first, n);
            if (to->flags & EXEC_COL_BOUND_BITMAP) bound = bit_get(bound_words(batch, col), row);
        } else {
            memset(cells, 0, (size_t)n * width);
        }
        if ((to->flags & EXEC_COL_BOUND_BITMAP) && bound) bits_fill(bound_words(out, col), first, n);
    }
    out->rows = (uint16_t)(first + n);
    return first;
}

void exec_rows_valid(struct exec_batch *out, uint32_t col, uint32_t first, uint32_t n)
{
    CN_ASSERT(col < exec_batch_direct(out) && first + n <= out->rows);
    bits_fill(valid_words(out, col), first, n);
}

void exec_batch_defs(const struct exec_batch *batch, struct exec_col_def *defs)
{
    CN_ASSERT(!is_wide(batch));
    for (uint32_t col = 0; col < batch->n_cols; col++) {
        const struct exec_col *column = &dir(batch)[col];
        defs[col] = (struct exec_col_def){.kind = column->kind, .flags = column->flags, .group = column->group};
    }
}

bool exec_batch_same_layout(const struct exec_batch *left, const struct exec_batch *right)
{
    if (left->n_cols != right->n_cols || is_wide(left)) return false;
    for (uint32_t col = 0; col < left->n_cols; col++) {
        const struct exec_col *given = &dir(left)[col], *planned = &dir(right)[col];
        const bool same = given->kind == planned->kind && given->flags == planned->flags;
        // A cell column of the plan may arrive as a fixed-width vector for one batch (a Scan's property column).
        const bool narrowed = planned->kind == EXEC_COL_CELL && planned->flags == 0 && given->kind == EXEC_COL_FIXED8 &&
                              (given->flags & EXEC_COL_BOUND_BITMAP) == 0;
        if (given->group != planned->group || (!same && !narrowed)) return false;
    }
    return true;
}

cn_status exec_cell_phys_set(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t col, const val_ref *value)
{
    struct row_state *rstate = row_state(batch);
    if (!is_wide(batch) || col != OV_COL) return exec_batch_cell_set(ctx, batch, col, value);
    CN_ASSERT(rstate->open && rstate->ov_next == OV_COL);
    rstate->ov_next = batch->n_cols;
    if (value->tag == FMT_TAG_LOB_REF) {
        CN_TRY(exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw));
        memcpy(&rstate->loc, value->u.raw, sizeof rstate->loc);
        rstate->has_loc = 1;
        return CN_OK;
    }
    if (value->tag == FMT_TAG_NULL) return CN_OK;
    if (value->tag != FMT_TAG_BYTES || value->u.s.len == 0) return CN_ERR_INTERNAL;
    struct ov_cursor cursor;
    CN_TRY(ov_open(&cursor, &ctx->run, value, batch->n_cols));
    for (;;) { /* checked before a reference is taken */
        uint32_t idx = 0;
        val_ref entry;
        cn_status status = ov_next(&cursor, nullptr, &idx, &entry);
        if (status == CN_EOF) break;
        if (status != CN_OK) return ov_corrupt(ctx, status);
        rstate->ov_nested += exec_lob_is_temp(&ctx->run, &entry);
    }
    uint32_t len = (uint32_t)value->u.s.len;
    if (len > heap_free(batch)) {
        rstate->ov_nested = 0;
        rstate->overflow = 1;
        return CN_OK;
    }
    CN_TRY(body_refs(ctx->lobs, &ctx->run, value, batch->n_cols, true));
    rstate->ov_start = batch->heap_start + batch->heap_used;
    memcpy(at(batch, rstate->ov_start), value->u.s.ptr, len);
    batch->heap_used += len;
    return CN_OK;
}

/* Gives back the references of row's temp large values. */
static void row_unref(struct exec_lobs *lobs, const struct exec_batch *batch, uint32_t row)
{
    for (uint32_t col = 0; col < n_phys(batch); col++) {
        if (dir(batch)[col].kind != EXEC_COL_CELL || !bit_get(valid_words(batch, col), row)) continue;
        val_ref value;
        exec_cell_phys_get(batch, col, row, &value);
        if (is_wide(batch) && col == OV_COL) {
            (void)body_refs(lobs, exec_lobs_run(lobs), &value, batch->n_cols, false); /* a failure waits for close */
        } else if (value.tag == FMT_TAG_LOB_REF) {
            exec_lob_unref(lobs, (const lob_loc *)(const void *)value.u.raw);
        }
    }
}

/* The open row's overflow body as its cell: inline when it fits, else a temp large value that owns the references
 * of the values it names. */
static cn_status ov_finish(struct exec_ctx *ctx, struct exec_batch *batch)
{
    struct row_state *rstate = row_state(batch);
    lob_loc loc;
    val_ref made = {.tag = FMT_TAG_NULL};
    uint32_t body = ov_len(batch);
    if (rstate->has_loc) {
        loc = rstate->loc;
    } else if (rstate->streaming) {
        cn_status status = lob_write_end(ov_writer(batch), &loc);
        rstate->streaming = 0;
        if (status != CN_OK) {
            lob_write_abort(ov_writer(batch)); /* the references of what it held wait for the table's close */
            return status;
        }
        status = exec_lob_ref(ctx->lobs, &loc);
        if (status != CN_OK) {
            lob_drop_temp(&ctx->run, &loc);
            return status;
        }
        if (rstate->ov_nested > 0) CN_TRY(exec_lob_mark_body(ctx->lobs, &loc));
    } else if (body > 0 && row_var(batch) + body > heap_min(exec_row_fixed_bytes(batch))) {
        CN_TRY(exec_lob_spill_raw(ctx, (cn_slice){at(batch, rstate->ov_start), body}, &made));
        memcpy(&loc, made.u.raw, sizeof loc);
        batch->heap_used -= body;
        rstate->ov_start = 0;
        if (rstate->ov_nested > 0) CN_TRY(exec_lob_mark_body(ctx->lobs, &loc));
    } else if (body > 0) {
        struct exec_cell *cell = cell_at(batch, OV_COL, batch->rows);
        *cell = (struct exec_cell){.tag = FMT_TAG_BYTES, .heap_off = rstate->ov_start, .u.len = body};
        bit_put(valid_words(batch, OV_COL), batch->rows, true);
        return CN_OK;
    } else {
        return CN_OK;
    }
    struct exec_cell *cell = cell_at(batch, OV_COL, batch->rows);
    *cell = (struct exec_cell){.tag = FMT_TAG_LOB_REF};
    memcpy(cell->u.raw, &loc, sizeof loc);
    bit_put(valid_words(batch, OV_COL), batch->rows, true);
    rstate->has_loc = 0;
    return CN_OK;
}

/* Leaves the open row out, giving back what its cells and its overflow body took. */
static void row_drop(struct exec_ctx *ctx, struct exec_batch *batch)
{
    struct row_state *rstate = row_state(batch);
    if (is_wide(batch) && ov_finish(ctx, batch) != CN_OK) {
        if (rstate->ov_start != 0) {
            val_ref body = {.tag = FMT_TAG_BYTES, .u.s = {at(batch, rstate->ov_start), ov_len(batch)}};
            (void)body_refs(ctx->lobs, &ctx->run, &body, batch->n_cols, false);
        }
        if (rstate->has_loc) exec_lob_unref(ctx->lobs, &rstate->loc);
    }
    row_unref(ctx->lobs, batch, batch->rows);
    row_reset(batch, batch->rows, false);
    batch->heap_used = rstate->heap_start;
    *rstate = (struct row_state){0};
}

cn_status exec_batch_row_end(struct exec_ctx *ctx, struct exec_batch *batch)
{
    struct row_state *rstate = row_state(batch);
    CN_ASSERT(rstate->open);
    if (rstate->overflow) {
        row_drop(ctx, batch);
        return CN_PENDING;
    }
    if (is_wide(batch)) {
        cn_status status = ov_finish(ctx, batch);
        if (status != CN_OK) {
            row_drop(ctx, batch);
            return status;
        }
    }
    *rstate = (struct row_state){0};
    batch->rows++;
    return CN_OK;
}

bool exec_batch_row_overflow(struct exec_batch *batch)
{
    return row_state(batch)->overflow != 0;
}

void exec_batch_row_abort(struct exec_ctx *ctx, struct exec_batch *batch)
{
    row_drop(ctx, batch);
}

cn_status exec_row_append(struct exec_ctx *ctx, struct exec_batch *batch, const val_ref *cells, uint32_t n)
{
    CN_ASSERT(n == batch->n_cols);
    CN_TRY(exec_batch_row_begin(batch));
    for (uint32_t col = 0; col < n; col++) {
        cn_status status = exec_batch_cell_set(ctx, batch, col, &cells[col]);
        if (status != CN_OK) {
            exec_batch_row_abort(ctx, batch);
            return status;
        }
    }
    return exec_batch_row_end(ctx, batch);
}

// cppcheck-suppress constParameterPointer ; exec.h fixes the signature
void exec_batch_unref(struct exec_lobs *lobs, struct exec_batch *batch)
{
    if (!batch->temps && !exec_batch_has_lobs(batch)) return;
    for (uint32_t row = 0; row < batch->rows; row++) row_unref(lobs, batch, row);
}

bool exec_batch_has_lobs(const struct exec_batch *batch)
{
    for (uint32_t col = 0; col < n_phys(batch); col++) {
        if (dir(batch)[col].kind != EXEC_COL_CELL) continue;
        for (uint32_t row = 0; row < batch->rows; row++)
            if (bit_get(valid_words(batch, col), row) &&
                (cell_at(batch, col, row)->tag == FMT_TAG_LOB_REF || (is_wide(batch) && col == OV_COL)))
                return true;
    }
    return false;
}

cn_status exec_cell_refs(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t col, uint32_t row, bool add)
{
    val_ref value;
    exec_cell_phys_get(batch, col, row, &value);
    if (is_wide(batch) && col == OV_COL && value.tag != FMT_TAG_NULL)
        return ov_corrupt(ctx, body_refs(ctx->lobs, &ctx->run, &value, batch->n_cols, add));
    if (!exec_lob_is_temp(&ctx->run, &value)) return CN_OK;
    if (add) return exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
    exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
    return CN_OK;
}

cn_status exec_batch_ref(struct exec_ctx *ctx, const struct exec_batch *batch)
{
    for (uint32_t col = 0; col < n_phys(batch); col++) {
        if (dir(batch)[col].kind != EXEC_COL_CELL) continue;
        for (uint32_t row = 0; row < batch->rows; row++)
            if (bit_get(valid_words(batch, col), row)) CN_TRY(exec_cell_refs(ctx, batch, col, row, true));
    }
    return CN_OK;
}

static cn_status corrupt(struct base_error *err, const char *what)
{
    return base_error_set(err, CN_ERR_CORRUPT_TEMP, 0, what);
}

static bool zero(const uint8_t *ptr, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (ptr[i] != 0) return false;
    return true;
}

/* An inline overflow body holds whole entries in column order; a large one is checked as it is read. */
static bool ov_ok(const struct exec_batch *batch, uint32_t row)
{
    val_ref body;
    exec_cell_phys_get(batch, OV_COL, row, &body);
    if (body.tag == FMT_TAG_LOB_REF) return true;
    if (body.tag != FMT_TAG_BYTES || body.u.s.len == 0) return false;
    struct ov_cursor cursor;
    if (ov_open(&cursor, nullptr, &body, batch->n_cols) != CN_OK) return false;
    for (;;) {
        uint32_t col = 0;
        val_ref value;
        cn_status status = ov_next(&cursor, nullptr, &col, &value);
        if (status != CN_OK) return status == CN_EOF;
    }
}

/* Every cell of a valid CELL row names a known tag, zero pads and a body inside the heap. */
static bool cells_ok(const struct exec_batch *batch, uint32_t col)
{
    uint32_t end = batch->heap_start + batch->heap_used;
    for (uint32_t row = 0; row < batch->rows; row++) {
        const struct exec_cell *cell = cell_at(batch, col, row);
        if (!bit_get(valid_words(batch, col), row)) {
            if (!zero((const uint8_t *)cell, sizeof *cell)) return false;
            continue;
        }
        if (!exec_tag_known(cell->tag) || cell->tag == FMT_TAG_NULL || !zero(cell->pad, sizeof cell->pad)) return false;
        bool bytes = exec_tag_body(cell->tag) == EXEC_BODY_BYTES;
        if (bytes != (cell->heap_off != 0)) return false;
        if (bytes &&
            (cell->heap_off < batch->heap_start || cell->heap_off > end || cell->u.len > end - cell->heap_off ||
             cell->u.len > FMT_INLINE_VALUE_MAX || !zero(cell->u.raw + 8, sizeof cell->u.raw - 8)))
            return false;
        if (cell->tag == FMT_TAG_UNBOUND && bound_words(batch, col) != nullptr) return false;
        if (is_wide(batch) && col == OV_COL && !ov_ok(batch, row)) return false;
    }
    return true;
}

/* A null row's fixed cell is zero, and a boolean is 0 or 1. */
static bool fixed_ok(const struct exec_batch *batch, uint32_t col)
{
    const struct exec_col *column = &dir(batch)[col];
    uint32_t width = col_width(column->kind);
    for (uint32_t row = 0; row < batch->rows; row++) {
        const uint8_t *ptr = at(batch, column->offset + row * width);
        bool valid = bit_get(valid_words(batch, col), row);
        if (!valid && !zero(ptr, width)) return false;
        if (valid && (column->flags >> EXEC_COL_TAG_SHIFT) == FMT_TAG_TRUE && *(const uint64_t *)(const void *)ptr > 1)
            return false;
    }
    return true;
}

/* Bits at and past rows are zero, and the bound bit of every valid row is set. */
static bool bitmaps_ok(const struct exec_batch *batch, uint32_t col)
{
    uint32_t words = (batch->capacity + BITS_WORD - 1u) / BITS_WORD;
    const uint64_t *bound = bound_words(batch, col);
    for (uint32_t row = batch->rows; row < words * BITS_WORD; row++)
        if (bit_get(valid_words(batch, col), row) || (bound != nullptr && bit_get(bound, row))) return false;
    for (uint32_t row = 0; bound != nullptr && row < batch->rows; row++)
        if (bit_get(valid_words(batch, col), row) && !bit_get(bound, row)) return false;
    return true;
}

cn_status exec_batch_check(const struct exec_batch *batch, uint32_t len, struct base_error *err)
{
    if (len < EXEC_BATCH_HDR_BYTES || len > MEM_SLAB_BYTES) return corrupt(err, "temp batch length");
    if (batch->capacity == 0 || batch->capacity > EXEC_BATCH_ROWS_MAX || batch->rows > batch->capacity ||
        batch->n_sel > batch->rows || batch->has_sel > 1 || (batch->has_sel == 0 && batch->n_sel != 0) ||
        batch->pad != 0 || !zero(batch->reserved, sizeof batch->reserved) ||
        !exec_batch_flat(batch))
        return corrupt(err, "temp batch header");
    uint32_t phys = n_phys(batch);
    if (len < align8(EXEC_BATCH_HDR_BYTES + 8u * phys)) return corrupt(err, "temp batch directory");
    struct shape shape = {.wide = is_wide(batch)};
    for (uint32_t i = 0; i < phys; i++) {
        const struct exec_col *column_c = &dir(batch)[i];
        if (!def_ok(column_c->kind, column_c->flags)) return corrupt(err, "temp batch column");
        if (is_wide(batch) && i == OV_COL &&
            (column_c->kind != EXEC_COL_CELL || column_c->flags != 0 || column_c->group != 0))
            return corrupt(err, "temp batch column");
        shape_add(&shape, column_c->kind, column_c->flags);
    }
    uint32_t sel = 0;
    uint32_t heap = 0;
    uint32_t off = first_vector(phys);
    if (capacity(&shape, &sel, &heap) != batch->capacity || sel != batch->sel_off || heap != batch->heap_start ||
        !zero(at(batch, EXEC_BATCH_HDR_BYTES + 8u * phys), off - EXEC_BATCH_HDR_BYTES - 8u * phys))
        return corrupt(err, "temp batch layout");
    for (uint32_t i = 0; i < phys; i++) {
        if (dir(batch)[i].offset != off) return corrupt(err, "temp batch layout");
        off = next_offset(off, dir(batch)[i].kind, dir(batch)[i].flags, batch->capacity);
    }
    if (batch->heap_used > MEM_SLAB_BYTES - batch->heap_start || len != batch->heap_start + batch->heap_used)
        return corrupt(err, "temp batch heap");
    const uint16_t *picked = (const uint16_t *)(const void *)at(batch, batch->sel_off);
    for (uint32_t i = 0; i < batch->n_sel; i++)
        if (picked[i] >= batch->rows || (i > 0 && picked[i] <= picked[i - 1]))
            return corrupt(err, "temp batch selection");
    for (uint32_t col = 0; col < phys; col++)
        if (!bitmaps_ok(batch, col) ||
            !(dir(batch)[col].kind == EXEC_COL_CELL ? cells_ok(batch, col) : fixed_ok(batch, col)))
            return corrupt(err, "temp batch cell");
    return CN_OK;
}
