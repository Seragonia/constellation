/* Failed and damaged temp transfers on os_sim: stream extents, free-list trunks, and index and temp pages. */
#include "os_sim.h"
#include "tmp_test.h"

static struct tmp_test faults;
static uint8_t fault_bytes[TMP_EXTENT_BYTES];

/* Arms fault on the next call of the class. */
static void fault_next(uint32_t call_class, enum os_sim_fault fault)
{
    os_sim_fail_nth(call_class, os_sim_calls(call_class) + 1, fault, CN_ERR_IO, false);
}

static bool fault_start(uint64_t temp_max_bytes)
{
    os_sim_reset(1);
    return tmp_test_start(&faults, 1, temp_max_bytes) == CN_OK;
}

/* Reads cap bytes at offset of a key-1 stream, through the stream's window. */
static cn_status fault_read_at(struct tmp_stream *stream, uint64_t offset)
{
    uint32_t n = 0;
    cn_status status = tmp_stream_read_at(stream, offset, fault_bytes, 100, &n);
    return status == CN_OK && !tmp_test_holds(fault_bytes, 1, offset, n) ? CN_ERR_CORRUPT_TEMP : status;
}

static void extent_write_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    static const struct {
        uint32_t call_class;
        enum os_sim_fault fault;
    } cases[] = {{OS_SIM_CALL_WRITE, OS_SIM_FAIL},
                 {OS_SIM_CALL_WRITE, OS_SIM_SHORT},
                 {OS_SIM_CALL_WRITE, OS_SIM_ZERO},
                 {OS_SIM_CALL_PORT, OS_SIM_FAIL}};
    struct tmp_stream stream;
    struct tmp_reader reader;
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        // The write of a full tail fails the append, and every later call of the stream; the drop frees all.
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
        fault_next(cases[i].call_class, cases[i].fault);
        CN_CHECK(tmp_test_append(&stream, 1, 1, 1, fault_bytes) == CN_ERR_IO);
        CN_CHECK(tmp_test_append(&stream, 1, 1, 1, fault_bytes) == CN_ERR_IO);
        CN_CHECK(tmp_stream_seal(&stream) == CN_ERR_IO);
        CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
        CN_CHECK(tmp_stream_read(&reader, fault_bytes, 10, &n) == CN_ERR_IO && n == 0);
        CN_CHECK(tmp_stream_rewind(&reader) == CN_ERR_IO);
        tmp_reader_close(&reader);
        tmp_stream_drop(&stream);
        CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    }
    // A write that reports success but never lands, or lands one extent on, is caught by the read's checksum.
    static const enum os_sim_fault damaged[] = {OS_SIM_LOST, OS_SIM_MISDIRECT};
    for (uint32_t i = 0; i < 2; i++) {
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
        fault_next(OS_SIM_CALL_WRITE, damaged[i]);
        CN_CHECK(tmp_test_append(&stream, 1, 2ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
        CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
        CN_CHECK(fault_read_at(&stream, TMP_PAYLOAD_BYTES) == CN_OK);
        CN_CHECK(fault_read_at(&stream, 10) == CN_ERR_CORRUPT_TEMP);
        CN_CHECK(strcmp(test->error.message, "temp extent failed its checksum") == 0);
        tmp_stream_drop(&stream);
        CN_CHECK(tmp_test_balanced(test, 0));
    }
    // A lost write leaves a dropped stream's extent of the same ordinal in place: refused by its stream id.
    struct tmp_stream other;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &other) == CN_OK);
    CN_CHECK(tmp_test_append(&other, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&other) == CN_OK);
    tmp_stream_drop(&other);
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 2, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    CN_CHECK(tmp_stream_read_at(&stream, 0, fault_bytes, 100, &n) == CN_ERR_CORRUPT_TEMP);
    tmp_stream_drop(&stream);
    // Or the same stream's extent of an earlier ordinal, freed by a forward reader: refused by its ordinal.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 2ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK && stream.released == 1);
    tmp_reader_close(&reader);
    CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK && stream.completed == 4);
    CN_CHECK(tmp_stream_read_at(&stream, 3ull * TMP_PAYLOAD_BYTES, fault_bytes, 1, &n) == CN_ERR_CORRUPT_TEMP);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
}

static void extent_read_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    static const struct {
        uint32_t call_class;
        enum os_sim_fault fault;
        cn_status status;
    } cases[] = {{OS_SIM_CALL_READ, OS_SIM_FAIL, CN_ERR_IO},
                 {OS_SIM_CALL_READ, OS_SIM_SHORT, CN_ERR_IO},
                 {OS_SIM_CALL_READ, OS_SIM_ZERO, CN_ERR_IO},
                 {OS_SIM_CALL_READ, OS_SIM_FLIP, CN_ERR_CORRUPT_TEMP},
                 {OS_SIM_CALL_PORT, OS_SIM_FAIL, CN_ERR_IO}};
    struct tmp_stream stream;
    // On a new file, an extent whose only write never landed lies past the end.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 100, 100, fault_bytes) == CN_OK);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    CN_CHECK(fault_read_at(&stream, 0) == CN_ERR_CORRUPT_TEMP);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 2ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        // A failed read leaves the stream readable: the same read then succeeds.
        CN_CHECK(fault_read_at(&stream, TMP_PAYLOAD_BYTES) == CN_OK);
        fault_next(cases[i].call_class, cases[i].fault);
        CN_CHECK(fault_read_at(&stream, 0) == cases[i].status);
        CN_CHECK(fault_read_at(&stream, 0) == CN_OK);
    }
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(f_tmp_extent_faults)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, extent_write_body, nullptr));
    tmp_test_stop(&faults);
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, extent_read_body, nullptr));
    tmp_test_stop(&faults);
}

/* Takes extents 0 to 599, then frees 0 to 509, which fills ram. */
static bool trunk_setup(struct tmp_test *test)
{
    for (uint64_t i = 0; i < 600; i++) {
        uint64_t extent = 0;
        if (tmp_extent_take(test->space, &test->error, &extent) != CN_OK || extent != i) return false;
    }
    for (uint64_t i = 0; i < TMP_RAM_IDS; i++) tmp_extent_give(test->space, i);
    return test->space->ram_count == TMP_RAM_IDS;
}

static void trunk_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    uint32_t round = (uint32_t)test->base.scratch[0];
    static const struct {
        uint32_t call_class;
        enum os_sim_fault fault;
        bool spill;
    } cases[] = {{OS_SIM_CALL_WRITE, OS_SIM_FAIL, true}, {OS_SIM_CALL_WRITE, OS_SIM_SHORT, true},
                 {OS_SIM_CALL_PORT, OS_SIM_FAIL, true},  {OS_SIM_CALL_WRITE, OS_SIM_LOST, false},
                 {OS_SIM_CALL_READ, OS_SIM_FAIL, false}, {OS_SIM_CALL_READ, OS_SIM_FLIP, false},
                 {OS_SIM_CALL_PORT, OS_SIM_FAIL, false}};
    CN_CHECK(round < sizeof(cases) / sizeof(cases[0]) && trunk_setup(test));
    uint64_t extent = 0;
    if (cases[round].call_class == OS_SIM_CALL_WRITE || cases[round].spill)
        fault_next(cases[round].call_class, cases[round].fault);
    tmp_extent_give(test->space, TMP_RAM_IDS);
    if (cases[round].spill) {
        // A spill that did not land loses its 510 extents and leaves the list as it was.
        CN_CHECK(test->space->disk_head == TMP_NONE && tmp_test_balanced(test, 600 - TMP_RAM_IDS - 1 + TMP_RAM_IDS));
        CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK && extent == 0);
        CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK && extent == 600);
        return;
    }
    CN_CHECK(test->space->disk_head == TMP_RAM_IDS && tmp_test_balanced(test, 600 - TMP_RAM_IDS - 1));
    CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK && extent == 0);
    if (cases[round].call_class != OS_SIM_CALL_WRITE) fault_next(cases[round].call_class, cases[round].fault);
    // A trunk that does not load abandons the list on disk: its extents stay counted as used, none is handed out.
    CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK && extent == 600);
    CN_CHECK(test->space->disk_head == TMP_NONE && tmp_test_balanced(test, 601));
}

CN_TEST(f_tmp_trunk_faults)
{
    for (uint8_t round = 0; round < 7; round++) {
        CN_CHECK(fault_start(0));
        faults.base.scratch[0] = round;
        CN_CHECK(buf_test_run(&faults.base, 1, trunk_body, nullptr));
        tmp_test_stop(&faults);
    }
}

/* Writes the pool's dirty pages and waits for the writes. */
static void page_clean(struct tmp_test *test)
{
    while (buf_test_stats(&test->base).frames_dirty > 0) (void)buf_clean_and_wait(test->base.pool);
}

/* A stream of nine extents and the index page the ninth needs. */
static bool page_stream(struct tmp_test *test, struct tmp_stream *stream, enum tmp_mode mode)
{
    return tmp_stream_create(&test->ctx, mode, stream) == CN_OK &&
           tmp_test_append(stream, 1, 9ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK &&
           stream->height == 1;
}

/* A new stream's index page takes extent page, freed last; the page's write is lost and its frame dropped, so the read
 * finds what the disk held there and refuses it. What the page names stays counted as used. */
static bool index_stale(struct tmp_test *test, uint64_t page)
{
    struct tmp_stream other;
    uint64_t freed = 0, spare = 0;
    bool ok = tmp_extent_take(test->space, &test->error, &freed) == CN_OK && freed == page &&
              tmp_stream_create(&test->ctx, TMP_REWINDABLE, &other) == CN_OK &&
              tmp_test_append(&other, 1, 9ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK &&
              tmp_extent_take(test->space, &test->error, &spare) == CN_OK;
    if (!ok) return false;
    tmp_extent_give(test->space, freed);
    tmp_extent_give(test->space, spare);
    ok = tmp_test_append(&other, 1, 1, 1, fault_bytes) == CN_OK && other.root[0] - 1 == page;
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    page_clean(test);
    uint64_t used = tmp_test_stats(test).extents_used;
    ok = ok && buf_pages_detach(test->base.pool, test->space->slot, page * TMP_EXTENT_PAGES, 1) &&
         fault_read_at(&other, 0) == CN_ERR_CORRUPT_TEMP &&
         strcmp(test->error.message, "temp index page of another stream") == 0;
    tmp_stream_drop(&other);
    return ok && tmp_test_balanced(test, used - 1);
}

static void index_read_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    buf_pool *pool = test->base.pool;
    struct tmp_stream stream;
    CN_CHECK(page_stream(test, &stream, TMP_REWINDABLE));
    page_clean(test);
    uint64_t page = stream.root[0] - 1;
    // Read from disk again: a damaged index page fails the read, and the next one reads it whole.
    CN_CHECK(buf_pages_detach(pool, test->space->slot, page * TMP_EXTENT_PAGES, 1));
    fault_next(OS_SIM_CALL_READ, OS_SIM_FLIP);
    CN_CHECK(fault_read_at(&stream, 0) == CN_ERR_CORRUPT_TEMP);
    CN_CHECK(fault_read_at(&stream, 0) == CN_OK);
    // A reader going forward follows each extent's link, so the index is not read again.
    struct tmp_reader reader;
    uint32_t n = 0;
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, page * TMP_EXTENT_PAGES, 1));
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK && n == TMP_PAYLOAD_BYTES);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) == reads + 1 && tmp_test_holds(fault_bytes, 1, TMP_PAYLOAD_BYTES, n));
    tmp_reader_close(&reader);
    tmp_stream_drop(&stream);
    // The disk holds the dropped stream's index page: another tree.
    CN_CHECK(index_stale(test, page));
    // The disk holds a temp page of the next stream's tree: another type.
    uint64_t first = 0;
    buf_frame *frame = nullptr;
    CN_CHECK(tmp_pages_alloc(&test->ctx, 1, &first) == CN_OK);
    uint32_t tree = (uint32_t)atomic_load(&test->space->next_stream);
    CN_CHECK(buf_new(pool, test->space->slot, first, FMT_PAGE_TEMP_DATA, tree, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    page_clean(test);
    tmp_pages_free(&test->ctx, first, 1);
    CN_CHECK(index_stale(test, first / TMP_EXTENT_PAGES));
    // A forward stream past five extents whose index page loses its write: the disk shows the five freed entries
    // again, and the drop frees only the four the stream still owns, its page and its tail.
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    page_clean(test);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    while (reader.pos < 5ull * TMP_PAYLOAD_BYTES)
        CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    tmp_reader_close(&reader);
    CN_CHECK(stream.released == 5);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    uint64_t used = tmp_test_stats(test).extents_used;
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, used - 6));
    // An index page whose last entry was lost with its write: reads and releases of that extent fail, never free it.
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    page_clean(test);
    CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    CN_CHECK(fault_read_at(&stream, 9ull * TMP_PAYLOAD_BYTES) == CN_ERR_CORRUPT_TEMP);
    CN_CHECK(strcmp(test->error.message, "temp index entry missing") == 0);
    tmp_stream_release_below(&stream, 10ull * TMP_PAYLOAD_BYTES);
    CN_CHECK(stream.released == 9 && stream.status == CN_ERR_CORRUPT_TEMP);
    CN_CHECK(strcmp(test->error.message, "temp index entry missing") == 0);
    used = tmp_test_stats(test).extents_used;
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, used - 2));
}

static void page_write_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    struct tmp_stream stream, other;
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    // The index page's write fails: the stream's reads through it fail, and its drop gives the pool the page back.
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_FAIL);
    page_clean(test);
    CN_CHECK(fault_read_at(&stream, 0) == CN_ERR_IO);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 9));
    // The slot stays usable: a new stream makes and reads its own index page, and temp pages work.
    CN_CHECK(page_stream(test, &other, TMP_FORWARD));
    CN_CHECK(tmp_stream_seal(&other) == CN_OK && tmp_test_read_all(&other, 1, TMP_EXTENT_BYTES, fault_bytes));
    tmp_stream_drop(&other);
    CN_CHECK(tmp_test_balanced(test, 9));
    // A temp page whose write failed: freeing its pages drops it, and the next pages are made again.
    uint64_t first = 0;
    buf_frame *frame = nullptr;
    uint8_t slot = tmp_space_slot(test->space);
    CN_CHECK(tmp_pages_alloc(&test->ctx, 2, &first) == CN_OK);
    CN_CHECK(buf_new(test->base.pool, slot, first + 1, FMT_PAGE_TEMP_DATA, 0, &frame) == CN_OK);
    buf_unfix(test->base.pool, frame, BUF_EXCLUSIVE);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_FAIL);
    page_clean(test);
    CN_CHECK(buf_fix(test->base.pool, slot, (fmt_pref){first + 1, 0}, FMT_PAGE_TEMP_DATA, 0, BUF_SHARED, &frame) ==
             CN_ERR_IO);
    tmp_pages_free(&test->ctx, first, 2);
    CN_CHECK(tmp_pages_alloc(&test->ctx, 2, &first) == CN_OK);
    CN_CHECK(buf_new(test->base.pool, slot, first + 1, FMT_PAGE_TEMP_DATA, 0, &frame) == CN_OK);
    buf_unfix(test->base.pool, frame, BUF_EXCLUSIVE);
    tmp_pages_free(&test->ctx, first, 2);
    CN_CHECK(tmp_test_balanced(test, 9));
}

CN_TEST(f_tmp_index_faults)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, index_read_body, nullptr));
    tmp_test_stop(&faults);
}

CN_TEST(f_tmp_page_write_fail)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, page_write_body, nullptr));
    tmp_test_stop(&faults);
}
