#include "cn_test.h"
#include "exec_test.h"
#include "refused.h"

static struct exec_test fixture;

static const struct exec_col_def int_col = {EXEC_COL_FIXED8, FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT, 0};

/* Batch k holds k * 100 + 0 .. k * 100 + k. */
static cn_status fill(struct exec_batch *batch, uint32_t number)
{
    CN_TRY(exec_batch_init(batch, &int_col, 1, number, 0));
    for (uint32_t i = 0; i <= number; i++) {
        val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = number * 100 + i};
        CN_TRY(exec_row_append(&fixture.ctx, batch, &value, 1));
    }
    return CN_OK;
}

static bool holds(const struct exec_batch *batch, uint32_t number)
{
    if (batch->rows != number + 1 || batch->morsel != number) return false;
    for (uint32_t i = 0; i <= number; i++) {
        val_ref value;
        exec_cell_get(batch, 0, i, &value);
        if (value.tag != FMT_TAG_INTEGER || value.u.i != number * 100 + i) return false;
    }
    return true;
}

/* Batches first .. last - 1 into s, then a seal. */
static cn_status segment(struct exec_spool *spool, struct exec_batch *batch, uint32_t first, uint32_t last)
{
    for (uint32_t k = first; k < last; k++) {
        CN_TRY(fill(batch, k));
        CN_TRY(exec_spool_write(spool, batch));
    }
    return exec_spool_seal(spool);
}

static void reads(struct exec_spool *spool, struct exec_batch *batch, uint32_t first, uint32_t last, int *failed)
{
    for (uint32_t k = first; k < last; k++) {
        CN_CHECK(exec_spool_read(spool, batch) == CN_OK);
        CN_CHECK(holds(batch, k));
    }
}

static void spool_body(void *, uint32_t, int *failed)
{
    mem_slab slab = {0};
    struct exec_spool spool;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    struct exec_batch *batch = slab.ptr;

    /* Rewindable: two segments, read whole, rewound, parked mid-segment and resumed. */
    CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_REWINDABLE) == CN_OK);
    CN_CHECK(segment(&spool, batch, 0, 3) == CN_OK && segment(&spool, batch, 3, 5) == CN_OK);
    CN_CHECK(exec_spool_seal(&spool) == CN_OK); /* idempotent */
    reads(&spool, batch, 0, 5, failed);
    CN_CHECK(exec_spool_read(&spool, batch) == CN_EOF);
    CN_CHECK(exec_spool_rewind(&spool) == CN_OK);
    reads(&spool, batch, 0, 2, failed);
    exec_spool_park(&spool);
    reads(&spool, batch, 2, 5, failed);
    CN_CHECK(exec_spool_read(&spool, batch) == CN_EOF);
    exec_spool_park(&spool);
    CN_CHECK(exec_spool_first(&spool, batch) == CN_OK && holds(batch, 0));
    exec_spool_close(&spool);
    CN_CHECK(tmp_test_balanced(&fixture.base, 0));

    /* A batch of one row takes its row's bytes, not its capacity's: 2,000 of them stay within 64 extents where whole
     * batches would take 300. */
    CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_FORWARD) == CN_OK);
    for (uint32_t k = 0; k < 2000; k++) {
        CN_CHECK(fill(batch, 0) == CN_OK && exec_spool_write(&spool, batch) == CN_OK);
    }
    CN_CHECK(exec_batch_bytes(batch) > 8192);
    CN_CHECK(exec_spool_seal(&spool) == CN_OK && tmp_test_stats(&fixture.base).extents_used <= 64);
    for (uint32_t k = 0; k < 2000; k++) {
        CN_CHECK(exec_spool_read(&spool, batch) == CN_OK && holds(batch, 0));
    }
    CN_CHECK(exec_spool_read(&spool, batch) == CN_EOF);
    exec_spool_close(&spool);
    CN_CHECK(tmp_test_balanced(&fixture.base, 0));

    /* Forward: closed after a partial read, and closed while still writing. */
    CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_FORWARD) == CN_OK);
    CN_CHECK(segment(&spool, batch, 0, 4) == CN_OK && segment(&spool, batch, 4, 6) == CN_OK);
    reads(&spool, batch, 0, 3, failed);
    exec_spool_close(&spool);
    CN_CHECK(tmp_test_balanced(&fixture.base, 0));
    CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_FORWARD) == CN_OK);
    CN_CHECK(segment(&spool, batch, 0, 2) == CN_OK && fill(batch, 9) == CN_OK &&
             exec_spool_write(&spool, batch) == CN_OK);
    exec_spool_close(&spool);
    exec_spool_close(&spool); /* safe zeroed */
    CN_CHECK(tmp_test_balanced(&fixture.base, 0));

    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_spool_segments)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, spool_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Three columns of 600 rows of the value number, so that a record goes on after a piece that crossed an extent. */
static cn_status wide_fill(struct exec_batch *batch, uint32_t number)
{
    const struct exec_col_def cols[] = {int_col, int_col, int_col};
    const val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = number};
    const val_ref row[] = {value, value, value};
    CN_TRY(exec_batch_init(batch, cols, 3, number, 0));
    for (uint32_t i = 0; i < 600; i++) CN_TRY(exec_row_append(&fixture.ctx, batch, row, 3));
    return CN_OK;
}

static bool wide_holds(const struct exec_batch *batch, uint32_t number)
{
    bool same = batch->rows == 600 && batch->morsel == number;
    for (uint32_t i = 0; i < 1800 && same; i++) {
        val_ref value;
        exec_cell_get(batch, i % 3, i / 3, &value);
        same = value.tag == FMT_TAG_INTEGER && value.u.i == number;
    }
    return same;
}

/* A read refused anywhere is made again: the same batches, or the end when the record's start was given back; a cursor
 * parked on a row comes back on it. */
static void spool_refused_body(void *, uint32_t, int *failed)
{
    enum : uint32_t { N = 24, ROW = 120 };
    mem_slab slab = {0};
    struct exec_spool spool;
    uint32_t ended = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    struct exec_batch *batch = slab.ptr;
    for (uint32_t mode = TMP_REWINDABLE; mode <= TMP_FORWARD; mode++)
        for (uint32_t at = 0; exec_refuse_next(REFUSE_SPOOL, &at, UINT32_MAX);) {
            CN_CHECK(exec_spool_open(&spool, &fixture.ctx, (enum tmp_mode)mode) == CN_OK);
            for (uint32_t k = 0; k < N; k++)
                CN_CHECK(wide_fill(batch, k) == CN_OK && exec_spool_write(&spool, batch) == CN_OK);
            CN_CHECK(exec_spool_seal(&spool) == CN_OK);
            cn_status status = CN_OK;
            for (uint32_t k = 0; k <= N && status == CN_OK; k++) {
                status = exec_spool_read(&spool, batch);
                if (status == CN_ERR_NO_FRAME) status = exec_spool_read(&spool, batch);
                CN_CHECK(status != CN_OK || (k < N && wide_holds(batch, k)));
            }
            CN_CHECK(status == CN_EOF || (mode == TMP_FORWARD && status == CN_ERR_MEMORY_LIMIT));
            ended += status != CN_EOF;
            exec_spool_close(&spool);
        }
    CN_CHECK(ended > 0);

    for (uint32_t at = 0; exec_refuse_next(REFUSE_SPOOL, &at, UINT32_MAX);) {
        uint32_t row = 0;
        val_ref value;
        CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_REWINDABLE) == CN_OK);
        CN_CHECK(segment(&spool, batch, 0, 3) == CN_OK && segment(&spool, batch, 3, 20) == CN_OK);
        exec_spool_park(&spool);
        struct exec_cursor cur = {.spool = &spool, .batch = batch, .ord = ROW, .stale = 1};
        cn_status status = exec_cursor_get(&cur, &row);
        if (status == CN_ERR_NO_FRAME) status = exec_cursor_get(&cur, &row);
        CN_CHECK(status == CN_OK && cur.ord == ROW);
        exec_cell_get(batch, 0, row, &value);
        CN_CHECK(value.u.i == 1500); /* 1 + 2 + .. + 15 rows come before batch 15 */
        exec_spool_close(&spool);
    }
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(tmp_test_balanced(&fixture.base, 0));
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_spool_refused)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, spool_refused_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* Counts per first temp page: a value is dropped when its last reference goes, and close drops the rest. */
static void lobs_body(void *, uint32_t, int *failed)
{
    static uint8_t text[FMT_INLINE_VALUE_MAX];
    memset(text, 'q', sizeof text);
    const val_ref big = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    val_ref value_a;
    val_ref input_value;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(exec_lob_spill(&fixture.ctx, &big, &value_a) == CN_OK &&
             exec_lob_spill(&fixture.ctx, &big, &input_value) == CN_OK);
    CN_CHECK(value_a.tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&fixture.ctx.run, &value_a) &&
             exec_lob_is_temp(&fixture.ctx.run, &input_value));
    CN_CHECK(memcmp(value_a.u.raw, input_value.u.raw, sizeof value_a.u.raw) != 0);
    const lob_loc *loc_a = (const lob_loc *)(const void *)value_a.u.raw;
    const lob_loc *loc_b = (const lob_loc *)(const void *)input_value.u.raw;
    uint64_t both = tmp_test_stats(&fixture.base).extents_used;
    CN_CHECK(exec_lob_ref(fixture.ctx.lobs, loc_a) == CN_OK && exec_lob_ref(fixture.ctx.lobs, loc_a) == CN_OK);
    exec_lob_unref(fixture.ctx.lobs, loc_a);
    exec_lob_unref(fixture.ctx.lobs, loc_a);
    CN_CHECK(tmp_test_stats(&fixture.base).extents_used == both);
    exec_lob_unref(fixture.ctx.lobs, loc_a);
    uint64_t one = tmp_test_stats(&fixture.base).extents_used;
    CN_CHECK(one < both && one > 0);
    val_ref src_value = input_value;
    ((lob_loc *)(void *)src_value.u.raw)->file = (uint8_t)(loc_b->file + 1); /* a database file's value */
    CN_CHECK(!exec_lob_is_temp(&fixture.ctx.run, &src_value));
    CN_CHECK(exec_test_close(&fixture)); /* b is still counted: close drops it */
}

CN_TEST(u_exec_lobs_table)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, lobs_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A value that the statement keeps (foreign) survives its references and the close of the table. A counted one drops at
 * its unref. */
static void lobs_foreign_body(void *, uint32_t, int *failed)
{
    static uint8_t text[FMT_INLINE_VALUE_MAX];
    memset(text, 'r', sizeof text);
    const val_ref big = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    val_ref counted;
    lob_loc kept;
    struct lob_writer writer;
    struct lob_target target;
    uint8_t got[4];
    uint32_t n = 0;
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    target = (struct lob_target){.ctx = &fixture.ctx.run};
    CN_CHECK(lob_write_begin(&writer, &target, FMT_TAG_BYTES) == CN_OK);
    CN_CHECK(lob_write(&writer, (cn_slice){text, sizeof text}) == CN_OK);
    CN_CHECK(lob_write_end(&writer, &kept) == CN_OK);
    CN_CHECK(exec_lob_foreign(fixture.ctx.lobs, &kept) == CN_OK && exec_lob_foreign(fixture.ctx.lobs, &kept) == CN_OK);
    CN_CHECK(exec_lob_spill(&fixture.ctx, &big, &counted) == CN_OK);
    const lob_loc *loc_c = (const lob_loc *)(const void *)counted.u.raw;
    CN_CHECK(exec_lob_foreign(fixture.ctx.lobs, loc_c) == CN_ERR_INTERNAL);
    CN_CHECK(exec_lob_ref(fixture.ctx.lobs, &kept) == CN_OK);
    exec_lob_unref(fixture.ctx.lobs, &kept);
    exec_lob_unref(fixture.ctx.lobs, &kept);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 1);
    exec_lob_unref(fixture.ctx.lobs, loc_c);
    CN_CHECK(exec_lobs_live(fixture.ctx.lobs) == 0);
    CN_CHECK(lob_read(fixture.ctx.run.pool, nullptr, &kept, 0, got, sizeof got, &n) == CN_OK && n == sizeof got);
    CN_CHECK(got[0] == 'r' && got[3] == 'r');
    exec_lobs_close(fixture.ctx.lobs);
    fixture.ctx.lobs = nullptr;
    CN_CHECK(lob_read(fixture.ctx.run.pool, nullptr, &kept, 0, got, sizeof got, &n) == CN_OK && n == sizeof got);
    CN_CHECK(got[0] == 'r' && got[3] == 'r');
    lob_drop_temp(&fixture.ctx.run, &kept);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_lobs_foreign)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, lobs_foreign_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}

/* A rewindable spool keeps the references of its rows, which can be read any number of times, and gives them back when
 * it is closed. A statement that drops spool after spool holds no more large values than those of one spool. */
static void spool_lobs_body(void *, uint32_t, int *failed)
{
    static uint8_t text[2 * FMT_INLINE_VALUE_MAX];
    memset(text, 'q', sizeof text);
    const val_ref big = {.tag = FMT_TAG_STRING, .u.s = {text, sizeof text}};
    const struct exec_col_def cell_col = {EXEC_COL_CELL, 0, 0};
    mem_slab slab = {0};
    CN_CHECK(exec_test_open(&fixture) == CN_OK);
    CN_CHECK(mem_slab_get(fixture.ctx.run.runtime, fixture.ctx.run.account, &slab) == CN_OK);
    struct exec_batch *batch = slab.ptr;
    uint64_t base = tmp_test_stats(&fixture.base).extents_used;
    uint64_t steady = 0;
    for (uint32_t round = 0; round < 20; round++) {
        struct exec_spool spool;
        CN_CHECK(exec_spool_open(&spool, &fixture.ctx, TMP_REWINDABLE) == CN_OK);
        CN_CHECK(exec_batch_init(batch, &cell_col, 1, 0, 0) == CN_OK);
        for (uint32_t row = 0; row < 3; row++) {
            val_ref spilled;
            CN_CHECK(exec_lob_spill(&fixture.ctx, &big, &spilled) == CN_OK);
            CN_CHECK(exec_row_append(&fixture.ctx, batch, &spilled, 1) == CN_OK);
            exec_lob_unref(fixture.ctx.lobs, (const lob_loc *)(const void *)spilled.u.raw); /* the batch holds one */
        }
        val_ref cell;
        exec_cell_get(batch, 0, 0, &cell);
        CN_CHECK(cell.tag == FMT_TAG_LOB_REF);
        CN_CHECK(exec_spool_write(&spool, batch) == CN_OK && exec_spool_seal(&spool) == CN_OK);
        exec_batch_clear(batch); /* its references moved into the spool */
        for (uint32_t pass = 0; pass < 2; pass++) {
            CN_CHECK(exec_spool_rewind(&spool) == CN_OK);
            CN_CHECK(exec_spool_read(&spool, batch) == CN_OK && batch->rows == 3);
            CN_CHECK(exec_spool_read(&spool, batch) == CN_EOF);
        }
        CN_CHECK(tmp_test_stats(&fixture.base).extents_used > base);
        uint64_t held = tmp_test_stats(&fixture.base).extents_used;
        exec_spool_close(&spool);
        uint64_t after = tmp_test_stats(&fixture.base).extents_used;
        if (round == 0) steady = after; /* the lobs table's own pages stay */
        CN_CHECK(after == steady && held >= after + 3);
    }
    mem_slab_put(fixture.ctx.run.runtime, fixture.ctx.run.account, slab);
    CN_CHECK(exec_test_close(&fixture));
}

CN_TEST(u_exec_spool_lob_release)
{
    CN_CHECK(exec_test_start(&fixture, 0) == CN_OK);
    bool ok = exec_test_run(&fixture, spool_lobs_body);
    exec_test_stop(&fixture);
    CN_CHECK(ok);
}
