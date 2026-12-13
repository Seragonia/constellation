#include "cn_test.h"
#include "exec_test.h"

static struct exec_test fixture;

static const struct exec_col_def mixed_cols[] = {
    {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
    {EXEC_COL_CELL, 0, 1},
    {EXEC_COL_REL, 0, 2},
    {EXEC_COL_FIXED8, FMT_TAG_TRUE << EXEC_COL_TAG_SHIFT | EXEC_COL_BOUND_BITMAP, 3},
};

static bool same(const val_ref *src_value, const val_ref *value)
{
    if (src_value->tag != value->tag) return false;
    switch (exec_tag_body(src_value->tag)) {
    case EXEC_BODY_SCALAR: return src_value->u.i == value->u.i;
    case EXEC_BODY_RAW: return memcmp(src_value->u.raw, value->u.raw, sizeof src_value->u.raw) == 0;
    case EXEC_BODY_BYTES:
        return src_value->u.s.len == value->u.s.len &&
               memcmp(src_value->u.s.ptr, value->u.s.ptr, src_value->u.s.len) == 0;
    default: return true;
    }
}

/* Every kind of cell goes in and comes back, nulls and unbound included. */
static void round_trip(struct exec_batch *dest, int *failed)
{
    CN_CHECK(exec_batch_init(dest, mixed_cols, 4, 7, 9) == CN_OK);
    CN_CHECK(dest->capacity > 0 && dest->capacity <= EXEC_BATCH_ROWS_MAX && dest->morsel == 7 && dest->batch == 9);
    val_ref rel = {.tag = FMT_TAG_RELATIONSHIP};
    for (uint32_t i = 0; i < 40; i++) rel.u.raw[i] = (uint8_t)(i * 7);
    const char *text = "hello";
    val_ref rows[3][4] = {
        {{.tag = FMT_TAG_INTEGER, .u.i = -5},
         {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, 5}},
         rel,
         {.tag = FMT_TAG_TRUE}},
        {{.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_FLOAT, .u.f = 2.5}, {.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_FALSE}},
        {{.tag = FMT_TAG_INTEGER, .u.i = INT64_MAX},
         {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"", 0}},
         {.tag = FMT_TAG_NULL},
         {.tag = FMT_TAG_UNBOUND}},
    };
    for (uint32_t row_i = 0; row_i < 3; row_i++) CN_CHECK(exec_row_append(&fixture.ctx, dest, rows[row_i], 4) == CN_OK);
    CN_CHECK(dest->rows == 3);
    for (uint32_t row_i = 0; row_i < 3; row_i++)
        for (uint32_t col_i = 0; col_i < 4; col_i++) {
            val_ref value;
            exec_cell_get(dest, col_i, row_i, &value);
            CN_CHECK(same(&value, &rows[row_i][col_i]));
        }
    CN_CHECK(exec_batch_check(dest, exec_batch_bytes(dest), fixture.ctx.run.error) == CN_OK);
    /* A value of the wrong type for a fixed column is the plan's fault, and leaves the batch as it was. */
    val_ref bad[4] = {{.tag = FMT_TAG_FLOAT}, {.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_NULL}};
    CN_CHECK(exec_row_append(&fixture.ctx, dest, bad, 4) == CN_ERR_INTERNAL && dest->rows == 3);
    CN_CHECK(exec_batch_check(dest, exec_batch_bytes(dest), fixture.ctx.run.error) == CN_OK);
}

/* Each field the writer would not produce is refused alone. */
static void refusals(struct exec_batch *dest, int *failed)
{
    uint8_t *copy = (uint8_t *)dest + MEM_SLAB_BYTES / 2;
    uint32_t len = exec_batch_bytes(dest);
    CN_CHECK(len <= MEM_SLAB_BYTES / 2);
    struct exec_batch *batch = (struct exec_batch *)(void *)copy;
#define REFUSED(change)                                                                                                \
    do {                                                                                                               \
        memcpy(copy, dest, len);                                                                                       \
        change;                                                                                                        \
        CN_CHECK(exec_batch_check(batch, len, fixture.ctx.run.error) == CN_ERR_CORRUPT_TEMP);                          \
    } while (0)
    REFUSED(batch->pad = 1);
    REFUSED(batch->reserved[3] = 1);
    REFUSED(batch->unflat[0] = 1);
    REFUSED(batch->rows = (uint16_t)(batch->capacity + 1));
    REFUSED(batch->capacity--);
    REFUSED(batch->n_sel = 1);
    REFUSED(batch->heap_used++);
    REFUSED(((struct exec_col *)(void *)(copy + EXEC_BATCH_HDR_BYTES))[1].offset += 8);
    REFUSED(((struct exec_col *)(void *)(copy + EXEC_BATCH_HDR_BYTES))[0].flags |= 1u << 2);
    struct exec_col *dir = (struct exec_col *)(void *)(copy + EXEC_BATCH_HDR_BYTES);
    REFUSED(((struct exec_cell *)(void *)(copy + dir[1].offset))[0].tag = 0x7F);
    REFUSED(((struct exec_cell *)(void *)(copy + dir[1].offset))[0].heap_off = 8);
    REFUSED(((struct exec_cell *)(void *)(copy + dir[1].offset))[0].pad[1] = 1);
    REFUSED(((uint64_t *)(void *)(copy + dir[3].offset))[0] = 2);
    REFUSED(((uint64_t *)(void *)(copy + dir[0].offset))[1] = 5); /* a null row's cell */
    REFUSED(((uint64_t *)(void *)(copy + dir[0].offset + (size_t)8 * batch->capacity))[0] |=
            1u << 5); /* a bit past rows */
    memcpy(copy, dest, len);
    CN_CHECK(exec_batch_check(batch, len + 1, fixture.ctx.run.error) == CN_ERR_CORRUPT_TEMP);
    CN_CHECK(exec_batch_check(batch, len, fixture.ctx.run.error) == CN_OK);
#undef REFUSED
}

/* A row of 40 strings of 1,000 bytes passes 32,768 bytes: its largest cells become temp large values. */
static void spill(struct exec_batch *batch, int *failed)
{
    struct exec_col_def cols[40];
    for (uint32_t i = 0; i < 40; i++) cols[i] = (struct exec_col_def){EXEC_COL_CELL, 0, (uint16_t)i};
    CN_CHECK(exec_batch_init(batch, cols, 40, 0, 0) == CN_OK);
    const uint64_t before = tmp_test_stats(&fixture.base).extents_used;
    static uint8_t text[FMT_INLINE_VALUE_MAX];
    val_ref row[40];
    for (uint32_t i = 0; i < 40; i++) {
        memset(text, 'a', sizeof text);
        row[i] = (val_ref){.tag = FMT_TAG_STRING, .u.s = {text, sizeof text - i}};
    }
    CN_CHECK(exec_row_append(&fixture.ctx, batch, row, 40) == CN_OK);
    uint32_t lobs = 0;
    for (uint32_t i = 0; i < 40; i++) {
        val_ref value;
        exec_cell_get(batch, i, 0, &value);
        if (value.tag == FMT_TAG_LOB_REF) {
            lobs++;
            CN_CHECK(exec_lob_is_temp(&fixture.ctx.run, &value));
        } else {
            CN_CHECK(value.tag == FMT_TAG_STRING && value.u.s.len == sizeof text - i && value.u.s.ptr[0] == 'a');
        }
    }
    CN_CHECK(lobs > 0 && exec_row_fixed_bytes(batch) + batch->heap_used <= EXEC_ROW_BYTES_MAX);
    CN_CHECK(exec_batch_check(batch, exec_batch_bytes(batch), fixture.ctx.run.error) == CN_OK);
    const uint64_t spilled = tmp_test_stats(&fixture.base).extents_used;
    CN_CHECK(spilled > before);
    exec_batch_unref(fixture.ctx.lobs, batch); /* the values go; the count table keeps its pages until close */
    CN_CHECK(tmp_test_stats(&fixture.base).extents_used < spilled);
}

/* A full batch says so, and a row that does not fit what is left waits for the next batch. */
static void full(struct exec_batch *dest, int *failed)
{
    struct exec_col_def col = {EXEC_COL_CELL, 0, 0};
    CN_CHECK(exec_batch_init(dest, &col, 1, 0, 0) == CN_OK);
    static uint8_t text[FMT_INLINE_VALUE_MAX];
    memset(text, 'z', sizeof text);
    val_ref value = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    uint32_t n = 0;
    cn_status status = CN_OK;
    while ((status = exec_row_append(&fixture.ctx, dest, &value, 1)) == CN_OK) n++;
    CN_CHECK(status == CN_PENDING && n == dest->rows && n < dest->capacity);
    CN_CHECK(exec_batch_check(dest, exec_batch_bytes(dest), fixture.ctx.run.error) == CN_OK);
    exec_batch_clear(dest);
    struct exec_col_def fixed = {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0};
    CN_CHECK(exec_batch_init(dest, &fixed, 1, 0, 0) == CN_OK && dest->capacity == EXEC_BATCH_ROWS_MAX);
    val_ref one = {.tag = FMT_TAG_INTEGER, .u.i = 1};
    for (n = 0; exec_row_append(&fixture.ctx, dest, &one, 1) == CN_OK;) n++;
    CN_CHECK(n == EXEC_BATCH_ROWS_MAX);
}

/* A batch without columns carries only its rows: a full one says so, and it passes the spool's check. */
static void no_columns(struct exec_batch *dest, int *failed)
{
    CN_CHECK(exec_batch_init(dest, nullptr, 0, 0, 0) == CN_OK && dest->capacity == EXEC_BATCH_ROWS_MAX);
    uint32_t n = 0;
    while (exec_row_append(&fixture.ctx, dest, nullptr, 0) == CN_OK) n++;
    CN_CHECK(n == EXEC_BATCH_ROWS_MAX && dest->rows == n && dest->heap_used == 0);
    CN_CHECK(exec_row_append(&fixture.ctx, dest, nullptr, 0) == CN_PENDING);
    CN_CHECK(exec_batch_check(dest, exec_batch_bytes(dest), fixture.ctx.run.error) == CN_OK);
    exec_batch_clear(dest);
    CN_CHECK(dest->rows == 0 && exec_row_append(&fixture.ctx, dest, nullptr, 0) == CN_OK && dest->rows == 1);
}

static val_ref node_value(const struct exec_node *node)
{
    val_ref value = {.tag = FMT_TAG_NODE};
    memcpy(value.u.raw, node, sizeof *node);
    return value;
}

static val_ref rel_value(const struct exec_rel *rel)
{
    val_ref value = {.tag = FMT_TAG_RELATIONSHIP};
    memcpy(value.u.raw, rel, sizeof *rel);
    return value;
}

/* Node cells come back as their graph and id; a null and an unbound one are a bit each, as in the other kinds. */
static void node_column(struct exec_batch *dest, int *failed)
{
    const struct exec_col_def defs[] = {
        {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0},
        {EXEC_COL_NODE, 0, 1},
        {EXEC_COL_REL, 0, 2},
        {EXEC_COL_NODE, EXEC_COL_BOUND_BITMAP, 3},
    };
    const struct exec_node node_a = {3, 11}, node_b = {4, 5}, node_c = {5, 6};
    const struct exec_rel rel = {1, 2, 3, 4, 5};
    const val_ref none = {.tag = FMT_TAG_NULL};
    const val_ref rows[3][4] = {
        {{.tag = FMT_TAG_INTEGER, .u.i = 7}, node_value(&node_a), rel_value(&rel), node_value(&node_b)},
        {{.tag = FMT_TAG_INTEGER, .u.i = 8}, none, none, none},
        {{.tag = FMT_TAG_INTEGER, .u.i = 9}, node_value(&node_c), none, {.tag = FMT_TAG_UNBOUND}},
    };
    CN_CHECK(exec_batch_init(dest, defs, 4, 0, 0) == CN_OK);
    for (uint32_t row_i = 0; row_i < 3; row_i++) CN_CHECK(exec_row_append(&fixture.ctx, dest, rows[row_i], 4) == CN_OK);
    CN_CHECK(dest->rows == 3);
    for (uint32_t row_i = 0; row_i < 3; row_i++)
        for (uint32_t col_i = 0; col_i < 4; col_i++) {
            val_ref value = {.tag = FMT_TAG_NULL};
            exec_cell_get(dest, col_i, row_i, &value);
            CN_CHECK(same(&value, &rows[row_i][col_i]));
        }
    const struct exec_node *nodes = exec_col_node(dest, 1);
    CN_CHECK(nodes[0].graph == 3 && nodes[0].id == 11 && nodes[2].graph == 5 && nodes[2].id == 6);
    CN_CHECK(exec_col_node(dest, 3)[0].graph == 4 && exec_col_node(dest, 3)[0].id == 5);
    CN_CHECK(exec_batch_check(dest, exec_batch_bytes(dest), fixture.ctx.run.error) == CN_OK);
    /* An integer in a node column is the plan's fault, and leaves the batch as it was. */
    const val_ref bad[4] = {{.tag = FMT_TAG_INTEGER, .u.i = 1}, {.tag = FMT_TAG_INTEGER, .u.i = 5}, none, none};
    CN_CHECK(exec_row_append(&fixture.ctx, dest, bad, 4) == CN_ERR_INTERNAL && dest->rows == 3);
    CN_CHECK(exec_batch_check(dest, exec_batch_bytes(dest), fixture.ctx.run.error) == CN_OK);
}

static struct exec_rel fill_rel(uint64_t row, uint64_t k)
{
    return (struct exec_rel){row, k, row + 1, k + 2, row + k};
}

static struct exec_node fill_node(uint64_t row, uint64_t k)
{
    return (struct exec_node){row, k + 100};
}

/* Whether out's rows from first hold n copies of input row row in its first three columns, and the filled pair in the
 * last two when filled, nulls otherwise. */
static bool repeat_match(struct exec_batch *in, uint32_t row, struct exec_batch *out, uint32_t first, uint32_t n,
                         bool filled)
{
    for (uint32_t k = 0; k < n; k++)
        for (uint32_t col = 0; col < 5; col++) {
            val_ref want = {.tag = FMT_TAG_NULL};
            val_ref got = {.tag = FMT_TAG_NULL};
            if (col < 3) {
                exec_cell_get(in, col, row, &want);
            } else if (filled && col == 3) {
                const struct exec_rel rel = fill_rel(row, k);
                want = rel_value(&rel);
            } else if (filled) {
                const struct exec_node node = fill_node(row, k);
                want = node_value(&node);
            }
            exec_cell_get(out, col, first + k, &got);
            if (!same(&got, &want)) return false;
        }
    return true;
}

/* Layouts and the prefix test, then copies of rows: one, five and seventy each (across a bitmap word), the five-row
 * ones filling the last two columns. */
static void rows_repeat(struct exec_batch *in, struct exec_batch *out, int *failed)
{
    const struct exec_col_def in_defs[] = {
        {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT | EXEC_COL_BOUND_BITMAP, 0},
        {EXEC_COL_NODE, 0, 1},
        {EXEC_COL_REL, 0, 2},
    };
    const struct exec_col_def out_defs[] = {
        in_defs[0], in_defs[1], in_defs[2], {EXEC_COL_REL, 0, 3}, {EXEC_COL_NODE, 0, 4}};
    const struct exec_col_def cell_defs[] = {
        in_defs[0], in_defs[1], in_defs[2], {EXEC_COL_CELL, 0, 3}, {EXEC_COL_NODE, 0, 4}};
    const struct exec_col_def kind_defs[] = {in_defs[0], {EXEC_COL_REL, 0, 1}, in_defs[2]};
    const struct exec_node node_a = {1, 2}, node_b = {3, 4};
    const struct exec_rel rel_a = {1, 2, 3, 4, 5}, rel_b = {6, 7, 8, 9, 10}, rel_c = {11, 12, 13, 14, 15};
    const val_ref none = {.tag = FMT_TAG_NULL};
    const val_ref in_rows[3][3] = {
        {none, node_value(&node_a), rel_value(&rel_a)},
        {{.tag = FMT_TAG_UNBOUND}, node_value(&node_b), rel_value(&rel_b)},
        {{.tag = FMT_TAG_INTEGER, .u.i = 10}, none, rel_value(&rel_c)},
    };
    static const uint32_t counts[] = {1, 5, 70};
    CN_CHECK(exec_batch_init(in, in_defs, 3, 0, 0) == CN_OK);
    for (uint32_t row = 0; row < 3; row++) CN_CHECK(exec_row_append(&fixture.ctx, in, in_rows[row], 3) == CN_OK);
    CN_CHECK(exec_batch_init(out, in_defs, 3, 0, 0) == CN_OK && exec_batch_same_layout(in, out));
    CN_CHECK(exec_batch_init(out, kind_defs, 3, 0, 0) == CN_OK && !exec_batch_same_layout(in, out));
    CN_CHECK(exec_batch_init(out, out_defs, 5, 0, 0) == CN_OK && exec_batch_fixed_prefix(in, out));
    CN_CHECK(exec_batch_init(out, cell_defs, 5, 0, 0) == CN_OK && !exec_batch_fixed_prefix(in, out));
    CN_CHECK(exec_batch_init(out, kind_defs, 3, 0, 0) == CN_OK && !exec_batch_fixed_prefix(in, out));
    CN_CHECK(exec_batch_init(out, in_defs, 2, 0, 0) == CN_OK && !exec_batch_fixed_prefix(in, out));
    CN_CHECK(exec_batch_init(out, out_defs, 5, 0, 0) == CN_OK);
    uint32_t total = 0;
    for (uint32_t row = 0; row < 3; row++)
        for (uint32_t c = 0; c < 3; c++) {
            const uint32_t n = counts[c];
            const bool filled = n == 5;
            const uint32_t first = exec_rows_repeat(in, row, out, n);
            CN_CHECK(first == total && out->rows == total + n);
            if (filled) {
                struct exec_rel *rels = exec_col_rel(out, 3) + first;
                struct exec_node *nodes = exec_col_node(out, 4) + first;
                for (uint32_t k = 0; k < n; k++) {
                    rels[k] = fill_rel(row, k);
                    nodes[k] = fill_node(row, k);
                }
                exec_rows_valid(out, 3, first, n);
                exec_rows_valid(out, 4, first, n);
            }
            CN_CHECK(repeat_match(in, row, out, first, n, filled));
            total += n;
        }
    CN_CHECK(out->rows == 228 && total == 228);
    CN_CHECK(exec_batch_check(out, exec_batch_bytes(out), fixture.ctx.run.error) == CN_OK);
}

static void batch_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    mem_slab extra = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &extra) == CN_OK);
    struct exec_batch *batch = slab.ptr;
    round_trip(batch, failed);
    if (!*failed) refusals(batch, failed);
    if (!*failed) spill(batch, failed);
    if (!*failed) full(batch, failed);
    if (!*failed) no_columns(batch, failed);
    if (!*failed) node_column(batch, failed);
    if (!*failed) rows_repeat(batch, extra.ptr, failed);
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, extra);
    CN_CHECK(exec_test_close(&fixture));
}

/* Wide rows: 1,200 columns, the last 689 in the overflow column. */
enum : uint32_t { WIDE = 1200, WIDE_SHIFT = 5 };
static val_ref wide_cells[WIDE];
static struct exec_col_def wide_defs[EXEC_COLS_MAX];
static const uint8_t letters[] = "abcdefghijklmnopqrstuvwxyz";

/* Row 0 is sparse, so its body stays inline; row 1 is dense and holds a large value, so its body streams. */
static val_ref wide_value(uint32_t col, uint32_t row, const val_ref *lob)
{
    if (col == 700 && row == 1) return *lob;
    if (col % 7 == 3 || (row == 0 && col >= 520 && col != 1199)) return (val_ref){.tag = FMT_TAG_NULL};
    if (col == 600) return (val_ref){.tag = FMT_TAG_UNBOUND};
    if (col % 5 == 0) return (val_ref){.tag = FMT_TAG_STRING, .u.s = {letters, col % 26}};
    return (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)col * 1000 + row};
}

static bool wide_rows_match(struct exec_batch *batch, uint32_t first, const val_ref *lob)
{
    for (uint32_t row = 0; row < 2; row++)
        for (uint32_t col = 0; col < WIDE; col++) {
            uint8_t buf[FMT_INLINE_VALUE_MAX];
            val_ref value;
            val_ref want = wide_value(col, row, lob);
            if (exec_cell_read(&fixture.ctx, batch, first + col, row, buf, &value) != CN_OK || !same(&value, &want))
                return false;
        }
    return true;
}

/* Strings in CELL columns, integers in FIXED8 ones, shifted right by shift columns. */
static void wide_layout(uint32_t shift)
{
    for (uint32_t i = 0; i < EXEC_COLS_MAX; i++)
        wide_defs[i] = i < shift || (i - shift) % 5 == 0
                           ? (struct exec_col_def){EXEC_COL_CELL, 0, (uint16_t)i}
                           : (struct exec_col_def){EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, (uint16_t)i};
}

static cn_status wide_fill(struct exec_batch *batch, const val_ref *lob)
{
    for (uint32_t row = 0; row < 2; row++) {
        for (uint32_t col = 0; col < WIDE; col++) wide_cells[col] = wide_value(col, row, lob);
        CN_TRY(exec_row_append(&fixture.ctx, batch, wide_cells, WIDE));
    }
    return CN_OK;
}

static void wide_body(void *, uint32_t, int *failed)
{
    mem_slab slabs[3] = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    for (uint32_t i = 0; i < 3; i++)
        CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slabs[i]) == CN_OK);
    if (*failed) return;
    struct exec_batch *batch = slabs[0].ptr;
    struct exec_batch *copy = slabs[1].ptr;
    wide_layout(0);
    static uint8_t text[2000];
    memset(text, 'q', sizeof text);
    val_ref lob;
    CN_CHECK(exec_lob_spill(&fixture.ctx, &(val_ref){.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}}, &lob) ==
             CN_OK);

    CN_CHECK(exec_batch_init(batch, wide_defs, WIDE, 0, 0) == CN_OK && batch->n_cols == WIDE);
    CN_CHECK(wide_fill(batch, &lob) == CN_OK && batch->rows == 2);
    val_ref body[2];
    exec_cell_phys_get(batch, EXEC_COLS_MAX - 1, 0, &body[0]);
    exec_cell_phys_get(batch, EXEC_COLS_MAX - 1, 1, &body[1]);
    CN_CHECK(body[0].tag == FMT_TAG_BYTES && body[1].tag == FMT_TAG_LOB_REF);
    CN_CHECK(wide_rows_match(batch, 0, &lob));
    CN_CHECK(exec_batch_check(batch, exec_batch_bytes(batch), fixture.ctx.run.error) == CN_OK);

    /* An inline body whose first entry names a direct column is refused. */
    uint32_t len = exec_batch_bytes(batch);
    uint8_t *spare = slabs[2].ptr;
    memcpy(spare, batch, len);
    spare[body[0].u.s.ptr - (const uint8_t *)batch + 1] = 0;
    CN_CHECK(exec_batch_check((struct exec_batch *)(void *)spare, len, fixture.ctx.run.error) == CN_ERR_CORRUPT_TEMP);

    /* Overflow columns are set in order; a row that breaks it is left out with what it took. */
    const uint64_t live = exec_lobs_live(fixture.ctx.lobs);
    CN_CHECK(exec_batch_row_begin(batch) == CN_OK);
    CN_CHECK(exec_batch_cell_set(&fixture.ctx, batch, 900, &lob) == CN_OK);
    CN_CHECK(exec_batch_cell_set(&fixture.ctx, batch, 800, &wide_cells[1]) == CN_ERR_INTERNAL);
    exec_batch_row_abort(&fixture.ctx, batch);
    /* A streaming row dropped gives back its body and the values it names. */
    CN_CHECK(exec_batch_row_begin(batch) == CN_OK);
    for (uint32_t col = 511; col < WIDE; col++) {
        val_ref value = col == 1000 ? lob : (val_ref){.tag = FMT_TAG_INTEGER, .u.i = col};
        CN_CHECK(exec_batch_cell_set(&fixture.ctx, batch, col, &value) == CN_OK);
    }
    exec_batch_row_abort(&fixture.ctx, batch);
    CN_CHECK(batch->rows == 2 && exec_lobs_live(fixture.ctx.lobs) == live);

    /* Copies into the same schema and into one shifted by five columns. */
    CN_CHECK(exec_batch_init(copy, wide_defs, WIDE, 0, 0) == CN_OK);
    for (uint32_t row = 0; row < 2; row++)
        CN_CHECK(exec_batch_row_begin(copy) == CN_OK && exec_copy_cells(&fixture.ctx, batch, row, copy, 0) == CN_OK &&
                 exec_batch_row_end(&fixture.ctx, copy) == CN_OK);
    CN_CHECK(wide_rows_match(copy, 0, &lob));
    exec_batch_unref(fixture.ctx.lobs, copy);
    wide_layout(WIDE_SHIFT);
    CN_CHECK(exec_batch_init(copy, wide_defs, WIDE + WIDE_SHIFT, 0, 0) == CN_OK);
    for (uint32_t row = 0; row < 2; row++)
        CN_CHECK(exec_batch_row_begin(copy) == CN_OK &&
                 exec_copy_cells(&fixture.ctx, batch, row, copy, WIDE_SHIFT) == CN_OK &&
                 exec_batch_row_end(&fixture.ctx, copy) == CN_OK);
    CN_CHECK(wide_rows_match(copy, WIDE_SHIFT, &lob));
    exec_batch_unref(fixture.ctx.lobs, copy);

    /* A sorter record carries the body as one cell, and the spool keeps the rows' references until it closes. */
    wide_layout(0);
    CN_CHECK(exec_batch_init(copy, wide_defs, WIDE, 0, 0) == CN_OK);
    for (uint32_t row = 0; row < 2; row++) {
        uint32_t used = 0;
        CN_CHECK(exec_row_encode(batch, row, spare, MEM_SLAB_BYTES, &used) == CN_OK);
        CN_CHECK(exec_row_decode_append(&fixture.ctx, copy, (cn_slice){spare, used}) == CN_OK);
    }
    CN_CHECK(wide_rows_match(copy, 0, &lob));
    struct exec_spool spool;
    CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_REWINDABLE) == CN_OK);
    CN_CHECK(exec_spool_write(&spool, copy) == CN_OK && exec_spool_seal(&spool) == CN_OK);
    CN_CHECK(exec_spool_read(&spool, copy) == CN_OK && wide_rows_match(copy, 0, &lob));
    exec_spool_close(&spool);

    exec_batch_unref(fixture.ctx.lobs, batch);
    exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)lob.u.raw);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    for (uint32_t i = 0; i < 3; i++) mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slabs[i]);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_batch_overflow)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, wide_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

CN_TEST(u_op_flat_state)
{
    struct exec_batch batch = {0};
    for (uint32_t group = 0; group < EXEC_COLS_MAX; group++) {
        exec_batch_assert_flat(&batch, group);
        CN_CHECK(exec_batch_flat(&batch));
        batch.unflat[group / 64] = UINT64_C(1) << (group % 64);
        CN_CHECK(!exec_batch_flat(&batch));
        batch.unflat[group / 64] = 0;
    }
}

CN_TEST(u_exec_batch_format)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, batch_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
