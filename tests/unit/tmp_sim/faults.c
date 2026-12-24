/* Failed and damaged temp transfers on os_sim: stream extents, free-list trunks, and index and temp pages. */
#include "os_sim.h"
#include "tmp_test.h"

static struct tmp_test faults;
static uint8_t fault_bytes[TMP_EXTENT_BYTES];

/* arm fault on next call of class. */
static void fault_next(uint32_t call_class, enum os_sim_fault fault)
{
    os_sim_fail_nth(call_class, os_sim_calls(call_class) + 1, fault, CN_ERR_IO, false);
}

static bool fault_start(uint64_t temp_max_bytes)
{
    os_sim_reset(1);
    return tmp_test_start(&faults, 1, temp_max_bytes) == CN_OK;
}

/* Reads cap bytes at offset of a key-1 stream, through the window of the stream. */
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
        // When the write of a full tail fails, the append fails, and so does every later call of the stream. The drop
        // frees everything.
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
        fault_next(cases[i].call_class, cases[i].fault);
        CN_CHECK(tmp_test_append(&stream, 1, 1, 1, fault_bytes) == CN_ERR_IO);
        CN_CHECK(strcmp(test->error.message, "temp write failed") == 0);
        CN_CHECK(tmp_test_append(&stream, 1, 1, 1, fault_bytes) == CN_ERR_IO);
        CN_CHECK(tmp_stream_seal(&stream) == CN_ERR_IO);
        CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
        CN_CHECK(tmp_stream_read(&reader, fault_bytes, 10, &n) == CN_ERR_IO && n == 0);
        CN_CHECK(tmp_stream_rewind(&reader) == CN_ERR_IO);
        tmp_reader_close(&reader);
        tmp_stream_drop(&stream);
        CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    }
    // A write that reports success but never lands, or lands one extent further on, is caught by the checksum of the
    // read.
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
    // A lost write leaves in place an extent of a dropped stream with the same ordinal, which is refused by its stream
    // id.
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
    // Or an extent of the same stream with an earlier ordinal, freed by a forward reader, which is refused by its
    // ordinal.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 2ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, 1, &n) == CN_OK && stream.released == 1);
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
        CN_CHECK(cases[i].status != CN_ERR_IO || strcmp(faults.error.message, "temp read failed") == 0);
        CN_CHECK(fault_read_at(&stream, 0) == CN_OK);
    }
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
}

static void batch_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    for (uint32_t trial = 0; trial < 3; trial++) {
        struct tmp_stream stream;
        uint64_t gaps[TMP_DEPTH];
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
        tmp_stream_buffer(&stream);
        CN_CHECK(stream.writer != nullptr);
        uint32_t count = trial == 2 ? TMP_DEPTH / 2 + 1 : TMP_DEPTH;
        uint64_t writes = os_sim_calls(OS_SIM_CALL_WRITE);
        if (trial == 0) os_sim_fail_nth(OS_SIM_CALL_WRITE, writes + 2, OS_SIM_FAIL, CN_ERR_IO, false);
        // Interleave another allocation so that the port sees a batch of separate requests.
        for (uint32_t i = 0; i < count; i++) {
            CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
            CN_CHECK(tmp_extent_take(test->space, &test->error, &gaps[i]) == CN_OK);
        }
        CN_CHECK(os_sim_calls(OS_SIM_CALL_WRITE) == writes + TMP_DEPTH / 2);
        if (trial == 0) {
            CN_CHECK(tmp_stream_seal(&stream) == CN_ERR_IO);
            CN_CHECK(stream.status == CN_ERR_IO && !strcmp(test->error.message, "temp write failed"));
        } else if (trial == 1) {
            CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
            struct tmp_reader reader;
            CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
            tmp_reader_buffer(&reader, TMP_DEPTH);
            CN_CHECK(reader.ahead != nullptr);
            os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 2, OS_SIM_FAIL, CN_ERR_IO, false);
            uint32_t n = 0;
            CN_CHECK(tmp_stream_read(&reader, fault_bytes, 100, &n) == CN_ERR_IO && !n && !reader.pos);
            CN_CHECK(tmp_stream_read(&reader, fault_bytes, 100, &n) == CN_OK && n == 100);
            CN_CHECK(tmp_test_holds(fault_bytes, 1, 0, n));
            tmp_reader_close(&reader);
        }
        tmp_stream_drop(&stream);
        for (uint32_t i = 0; i < count; i++) tmp_extent_give(test->space, gaps[i]);
        CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    }
}

CN_TEST(f_tmp_batch)
{
    CN_CHECK(fault_start(64ull * TMP_EXTENT_BYTES));
    CN_CHECK(buf_test_run(&faults.base, 1, batch_body, nullptr));
    tmp_test_stop(&faults);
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

/* Takes extents 0 through 599, then frees 0 through 509, which fills ram. */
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
    if (cases[round].fault == OS_SIM_FAIL) {
        // A failed read fails that take alone, and the next take reads the trunk.
        CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_ERR_IO && extent == TMP_NONE);
        CN_CHECK(strcmp(test->error.message, "temp read failed") == 0 && test->space->disk_head == TMP_RAM_IDS);
        CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK && extent == TMP_RAM_IDS);
        CN_CHECK(test->space->disk_head == TMP_NONE && tmp_test_balanced(test, 600 - TMP_RAM_IDS + 1));
        return;
    }
    // A trunk with bad bytes makes the space abandon the list on disk: its extents stay counted as used, and none is
    // handed out.
    CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK && extent == 600);
    CN_CHECK(test->space->disk_head == TMP_NONE && tmp_test_balanced(test, 601));
}

/* An append completed an extent before a take failed to read the trunk: that error stays. */
static void append_take_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    struct tmp_stream stream;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    // Ram keeps one extent, and a trunk on disk keeps the rest.
    uint64_t extent = 0;
    for (uint64_t i = 0; i < TMP_RAM_IDS + 1; i++)
        CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK);
    for (uint64_t i = 1; i <= TMP_RAM_IDS + 1; i++) tmp_extent_give(test->space, i);
    CN_CHECK(test->space->ram_count == 1 && test->space->disk_head != TMP_NONE);
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES + 1, fault_bytes) == CN_ERR_IO);
    CN_CHECK(stream.completed == 1 && stream.status == CN_ERR_IO);
    CN_CHECK(tmp_stream_seal(&stream) == CN_ERR_IO);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(f_tmp_trunk_faults)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, append_take_body, nullptr));
    tmp_test_stop(&faults);
    for (uint8_t round = 0; round < 7; round++) {
        CN_CHECK(fault_start(0));
        faults.base.scratch[0] = round;
        CN_CHECK(buf_test_run(&faults.base, 1, trunk_body, nullptr));
        tmp_test_stop(&faults);
    }
}

/* Writes the dirty pages of the pool and waits for the writes. */
static void page_clean(struct tmp_test *test)
{
    while (buf_test_stats(&test->base).frames_dirty > 0) (void)buf_clean_and_wait(test->base.pool);
}

/* A stream of nine extents and the index page that the ninth needs. */
static bool page_stream(struct tmp_test *test, struct tmp_stream *stream, enum tmp_mode mode)
{
    return tmp_stream_create(&test->ctx, mode, stream) == CN_OK &&
           tmp_test_append(stream, 1, 9ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK &&
           stream->height == 1;
}

/* The index page of a new stream takes extent page, freed last. The write of the page is lost and its frame dropped, so
 * the read finds what the disk held there and refuses it. The drop gives the page back, and what it names stays counted
 * as used. */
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
    return ok && tmp_test_balanced(test, used - 2);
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
    // A reader going forward follows the link of each extent, so the index is not read again.
    struct tmp_reader reader;
    uint32_t n = 0;
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, page * TMP_EXTENT_PAGES, 1));
    uint64_t reads = os_sim_calls(OS_SIM_CALL_READ);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK && n == TMP_PAYLOAD_BYTES);
    CN_CHECK(os_sim_calls(OS_SIM_CALL_READ) == reads + 1 && tmp_test_holds(fault_bytes, 1, TMP_PAYLOAD_BYTES, n));
    tmp_reader_close(&reader);
    // Keep the file live while testing the reuse of stale pages.
    uint64_t anchor;
    CN_CHECK(tmp_extent_take(test->space, &test->error, &anchor) == CN_OK);
    tmp_stream_drop(&stream);
    // The disk holds the index page of the dropped stream: another tree.
    CN_CHECK(index_stale(test, page));
    // The disk holds a temp page of the tree of the next stream: another type.
    uint64_t first = 0;
    buf_frame *frame = nullptr;
    CN_CHECK(tmp_pages_alloc(&test->ctx, 1, &first) == CN_OK);
    uint32_t tree = (uint32_t)atomic_load(&test->space->next_stream);
    CN_CHECK(buf_new(pool, test->space->slot, first, FMT_PAGE_TEMP_DATA, tree, &frame) == CN_OK);
    buf_unfix(pool, frame, BUF_EXCLUSIVE);
    page_clean(test);
    tmp_pages_free(&test->ctx, first, 1);
    CN_CHECK(index_stale(test, first / TMP_EXTENT_PAGES));
    tmp_extent_give(test->space, anchor);
    // A forward stream past five extents whose index page loses its write: the disk shows the five freed entries again,
    // and the drop frees only the four that the stream still owns, its page and its tail.
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    page_clean(test);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    while (reader.pos <= 5ull * TMP_PAYLOAD_BYTES)
        CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    tmp_reader_close(&reader);
    CN_CHECK(stream.released == 5);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    uint64_t used = tmp_test_stats(test).extents_used;
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, used - 6));
    // An index page whose last entry was lost with its write: reads and releases of that extent fail, and never free
    // it.
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    page_clean(test);
    CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_LOST);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    CN_CHECK(fault_read_at(&stream, 9ull * TMP_PAYLOAD_BYTES) == CN_ERR_CORRUPT_TEMP);
    CN_CHECK(strcmp(test->error.message, "temp index entry missing") == 0);
    // A release that returns nothing leaves the error of the statement alone.
    test->error = (struct base_error){0};
    tmp_stream_release_below(&stream, 10ull * TMP_PAYLOAD_BYTES);
    CN_CHECK(stream.released == 9 && stream.status == CN_OK && test->error.code == CN_OK &&
             test->error.message[0] == 0);
    CN_CHECK(fault_read_at(&stream, 9ull * TMP_PAYLOAD_BYTES) == CN_ERR_CORRUPT_TEMP);
    CN_CHECK(strcmp(test->error.message, "temp index entry missing") == 0);
    used = tmp_test_stats(test).extents_used;
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, used - 2));
    // A forward read whose release fails to read the index page fails alone: it returns nothing, and the next read gets
    // the same bytes and frees the extents.
    used = tmp_test_stats(test).extents_used;
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    page_clean(test);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_ERR_IO && n == 0);
    CN_CHECK(reader.pos == TMP_PAYLOAD_BYTES && stream.status == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK && n == TMP_PAYLOAD_BYTES);
    CN_CHECK(tmp_test_holds(fault_bytes, 1, TMP_PAYLOAD_BYTES, n) && stream.released == 1);
    tmp_reader_close(&reader);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, used));
    // Height 2: the same at the release that empties a level-1 page, whose level-2 page fails to read. That release
    // then frees the page with its last entry.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, (8ull * TMP_FANOUT + 1) * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) ==
             CN_OK);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK && stream.height == 2);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    while (reader.pos < (uint64_t)TMP_FANOUT * TMP_PAYLOAD_BYTES)
        CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    uint64_t held = tmp_test_stats(test).extents_used;
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_ERR_IO && n == 0);
    CN_CHECK(stream.released == TMP_FANOUT - 1 && tmp_test_balanced(test, held));
    CN_CHECK(tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK && n == TMP_PAYLOAD_BYTES);
    CN_CHECK(stream.released == TMP_FANOUT && tmp_test_balanced(test, held - 2));
    tmp_reader_close(&reader);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, used));
    // An append whose index add fails to read the index page fails alone and leaves the stream as it was, including the
    // byte that it had copied into the tail.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 10ull * TMP_PAYLOAD_BYTES - 1, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    CN_CHECK(tmp_test_append(&stream, 1, 2, 2, fault_bytes) == CN_ERR_IO);
    CN_CHECK(stream.length == 10ull * TMP_PAYLOAD_BYTES - 1 && stream.status == CN_OK);
    CN_CHECK(strcmp(test->error.message, "temp read failed") == 0);
    CN_CHECK(tmp_test_append(&stream, 1, 2, 2, fault_bytes) == CN_OK && fault_read_at(&stream, 0) == CN_OK);
    // A drop after the statement failed keeps its error. An index page that it cannot read twice goes back alone.
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, test->space->slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 1, OS_SIM_FAIL, CN_ERR_IO, false);
    os_sim_fail_nth(OS_SIM_CALL_READ, os_sim_calls(OS_SIM_CALL_READ) + 2, OS_SIM_FAIL, CN_ERR_IO, false);
    (void)base_error_set(&test->error, CN_ERR_IO, 0, "the statement's error");
    tmp_stream_drop(&stream);
    CN_CHECK(strcmp(test->error.message, "the statement's error") == 0 && tmp_test_balanced(test, used + 10));
}

static void page_write_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    struct tmp_stream stream, other;
    CN_CHECK(page_stream(test, &stream, TMP_FORWARD));
    // The write of the index page fails. The reads of the stream through it fail, and its drop reads the page from its
    // frame, frees every extent and gives the page back to the pool.
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_FAIL);
    page_clean(test);
    CN_CHECK(fault_read_at(&stream, 0) == CN_ERR_IO);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
    // The slot stays usable: a new stream makes and reads its own index page, and temp pages work.
    CN_CHECK(page_stream(test, &other, TMP_FORWARD));
    CN_CHECK(tmp_stream_seal(&other) == CN_OK && tmp_test_read_all(&other, 1, TMP_EXTENT_BYTES, fault_bytes));
    tmp_stream_drop(&other);
    CN_CHECK(tmp_test_balanced(test, 0));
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
    CN_CHECK(tmp_test_balanced(test, 0));
}

/* Drops beside lost pages and failed reads give back every extent that their stream owns. */
static void drop_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    buf_pool *pool = test->base.pool;
    uint8_t slot = tmp_space_slot(test->space);
    struct tmp_stream stream, other;
    // Another stream's lost index page: this stream's evicted index page is still read from disk.
    CN_CHECK(page_stream(test, &stream, TMP_REWINDABLE));
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    CN_CHECK(page_stream(test, &other, TMP_FORWARD));
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_FAIL);
    page_clean(test);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 11));
    tmp_stream_drop(&other);
    CN_CHECK(tmp_test_balanced(test, 0));
    // Failed read of index page try again.
    CN_CHECK(page_stream(test, &stream, TMP_REWINDABLE));
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    fault_next(OS_SIM_CALL_READ, OS_SIM_FAIL);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
    // Height 2: the level-1 page that the next extent goes in loses its write under an evicted level-2 page. The drop
    // reads it from its frame, and the file then makes and reads pages again.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, (8ull * TMP_FANOUT + 2) * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) ==
             CN_OK);
    CN_CHECK(stream.height == 2);
    page_clean(test);
    CN_CHECK(tmp_test_append(&stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, fault_bytes) == CN_OK);
    fault_next(OS_SIM_CALL_WRITE, OS_SIM_FAIL);
    page_clean(test);
    CN_CHECK(buf_pages_detach(pool, slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
    CN_CHECK(page_stream(test, &other, TMP_REWINDABLE));
    CN_CHECK(tmp_stream_seal(&other) == CN_OK && tmp_test_read_all(&other, 1, TMP_EXTENT_BYTES, fault_bytes));
    tmp_stream_drop(&other);
    uint64_t first = 0;
    buf_frame *frame = nullptr;
    CN_CHECK(tmp_pages_alloc(&test->ctx, 1, &first) == CN_OK);
    CN_CHECK(buf_new(pool, slot, first, FMT_PAGE_TEMP_DATA, 0, &frame) == CN_OK);
    if (frame != nullptr) buf_unfix(pool, frame, BUF_EXCLUSIVE);
    tmp_pages_free(&test->ctx, first, 1);
    CN_CHECK(tmp_test_balanced(test, 0));
}

static uint64_t sweep_k;
static bool sweep_fired;

/* Appends length bytes in extents, and repeats a failed call once. Each failure is alone and changes nothing. */
static bool sweep_append(struct tmp_test *test, struct tmp_stream *stream, uint64_t length)
{
    uint8_t slot = tmp_space_slot(test->space);
    for (uint64_t end = stream->length + length; stream->length < end;) {
        if (stream->height > 0) {
            page_clean(test);
            if (!buf_pages_detach(test->base.pool, slot, (stream->root[0] - 1) * TMP_EXTENT_PAGES, 1)) return false;
        }
        uint64_t before = stream->length;
        uint32_t piece = (uint32_t)(end - before < TMP_PAYLOAD_BYTES ? end - before : TMP_PAYLOAD_BYTES);
        cn_status status = tmp_test_append(stream, 1, piece, piece, fault_bytes);
        if (status != CN_OK && (status != CN_ERR_IO || stream->length != before || stream->status != CN_OK))
            return false;
    }
    return true;
}

/* The read numbered sweep_k from the start fails once, past a free list with a trunk on disk. Takes, appends, seals,
 * forward reads with their releases, and drops each fail alone or not at all, and every extent comes back. */
static void sweep_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    uint8_t slot = tmp_space_slot(test->space);
    uint64_t extent = 0;
    for (uint64_t i = 0; i < TMP_RAM_IDS + 11; i++)
        CN_CHECK(tmp_extent_take(test->space, &test->error, &extent) == CN_OK);
    for (uint64_t i = 0; i < TMP_RAM_IDS + 10; i++) tmp_extent_give(test->space, i);
    uint64_t armed = os_sim_calls(OS_SIM_CALL_READ) + sweep_k;
    os_sim_fail_nth(OS_SIM_CALL_READ, armed, OS_SIM_FAIL, CN_ERR_IO, false);
    struct tmp_stream stream, other;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(sweep_append(test, &stream, 12ull * TMP_PAYLOAD_BYTES));
    cn_status sealed = tmp_stream_seal(&stream);
    CN_CHECK(sealed == CN_OK || (sealed == CN_ERR_IO && tmp_stream_seal(&stream) == CN_OK));
    // The rest goes through a saved and loaded copy.
    uint8_t saved[TMP_SAVED_BYTES];
    tmp_stream_save(&stream, saved);
    CN_CHECK(tmp_stream_load(&test->ctx, saved, &stream) == CN_OK);
    struct tmp_reader reader;
    uint32_t n = 0;
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    for (cn_status status = CN_OK; status != CN_EOF;) {
        page_clean(test);
        CN_CHECK(buf_pages_detach(test->base.pool, slot, (stream.root[0] - 1) * TMP_EXTENT_PAGES, 1));
        uint64_t pos = reader.pos;
        status = tmp_stream_read(&reader, fault_bytes, TMP_PAYLOAD_BYTES, &n);
        CN_CHECK(status == CN_OK || status == CN_EOF || (status == CN_ERR_IO && n == 0 && reader.pos == pos));
        CN_CHECK(status != CN_OK || tmp_test_holds(fault_bytes, 1, pos, n));
    }
    tmp_reader_close(&reader);
    CN_CHECK(stream.released == stream.completed && stream.status == CN_OK);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &other) == CN_OK);
    CN_CHECK(sweep_append(test, &other, 9ull * TMP_PAYLOAD_BYTES + 1));
    page_clean(test);
    CN_CHECK(buf_pages_detach(test->base.pool, slot, (other.root[0] - 1) * TMP_EXTENT_PAGES, 1));
    tmp_stream_drop(&other);
    tmp_extent_give(test->space, extent);
    CN_CHECK(tmp_test_balanced(test, 0));
    sweep_fired = os_sim_calls(OS_SIM_CALL_READ) >= armed;
}

CN_TEST(f_tmp_error_sweep)
{
    sweep_fired = true;
    for (sweep_k = 1; sweep_fired; sweep_k++) {
        sweep_fired = false;
        CN_CHECK(fault_start(0));
        CN_CHECK(buf_test_run(&faults.base, 1, sweep_body, nullptr));
        tmp_test_stop(&faults);
    }
    CN_CHECK(sweep_k > 20);
}

CN_TEST(f_tmp_drop_errors)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, drop_body, nullptr));
    tmp_test_stop(&faults);
}

CN_TEST(f_tmp_index_faults)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, index_read_body, nullptr));
    tmp_test_stop(&faults);
}

/* Stream ids pass 2^32: the stream that shares the low 32 bits of the dropped one still refuses its index page. */
static void index_wrap_body(void *, uint32_t, int *failed)
{
    struct tmp_test *test = &faults;
    struct tmp_stream stream;
    atomic_store(&test->space->next_stream, (1ull << 32) - 2);
    CN_CHECK(page_stream(test, &stream, TMP_REWINDABLE));
    page_clean(test);
    uint64_t page = stream.root[0] - 1, id = stream.id, anchor;
    CN_CHECK(tmp_extent_take(test->space, &test->error, &anchor) == CN_OK);
    tmp_stream_drop(&stream);
    atomic_store(&test->space->next_stream, id + (1ull << 32));
    CN_CHECK(index_stale(test, page));
    tmp_extent_give(test->space, anchor);
}

CN_TEST(f_tmp_index_wrap)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, index_wrap_body, nullptr));
    tmp_test_stop(&faults);
}

CN_TEST(f_tmp_page_write_fail)
{
    CN_CHECK(fault_start(0));
    CN_CHECK(buf_test_run(&faults.base, 1, page_write_body, nullptr));
    tmp_test_stop(&faults);
}
