/* The temp space on the real OS: the free-extent stack and its trunks, the limit, temp pages, and tasks that share one
 * space. */
#include "tmp_test.h"

enum : uint32_t { SPACE_EXTENTS = 2000, SPACE_TASKS = 8, SPACE_HAMMER = 700 };

static bool space_take_all(struct tmp_test *test, uint64_t *extents, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (tmp_extent_take(test->space, &test->error, &extents[i]) != CN_OK) return false;
    return true;
}

static void free_list_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    struct tmp_space *space = test->space;
    static uint64_t extents[SPACE_EXTENTS];
    static bool seen[SPACE_EXTENTS];
    uint8_t *image = test->base.scratch;
    // Freed past what ram holds, the stack goes to trunks on disk and comes back whole.
    CN_CHECK(space_take_all(test, extents, SPACE_EXTENTS));
    for (uint32_t i = 0; i < SPACE_EXTENTS - 1; i++) tmp_extent_give(space, extents[i]);
    CN_CHECK(tmp_test_balanced(test, 1) && space->disk_free == (SPACE_EXTENTS - 1ull) / TMP_RAM_IDS * TMP_RAM_IDS);
    CN_CHECK(space_take_all(test, extents, SPACE_EXTENTS - 1));
    for (uint32_t i = 0; i < SPACE_EXTENTS; i++) {
        CN_CHECK(extents[i] < SPACE_EXTENTS && !seen[extents[i]]);
        seen[extents[i]] = true;
    }
    CN_CHECK(tmp_test_stats(test).file_extents == SPACE_EXTENTS && tmp_test_stats(test).extents_free == 0);
    // The first trunk spills when extent 510 is freed, and holds 1 to 509.
    for (uint32_t i = 0; i < SPACE_EXTENTS; i++) extents[i] = i;
    for (uint32_t i = 0; i <= TMP_RAM_IDS; i++) tmp_extent_give(space, extents[i]);
    CN_CHECK(space->disk_head == TMP_RAM_IDS && space->ram_count == 1);
    CN_CHECK(tmp_extent_io(space, nullptr, OS_IO_READ, TMP_RAM_IDS, image) == CN_OK);
    static uint64_t again[TMP_RAM_IDS + 1];
    CN_CHECK(space_take_all(test, again, TMP_RAM_IDS + 1));
    // The same extent becomes a trunk again over a different set, with 421 to 509 still in use.
    for (uint32_t i = TMP_RAM_IDS + 1; i < 600; i++) tmp_extent_give(space, extents[i]);
    for (uint32_t i = 0; i <= 420; i++) tmp_extent_give(space, extents[i]);
    tmp_extent_give(space, TMP_RAM_IDS);
    CN_CHECK(space->disk_head == TMP_RAM_IDS && space->disk_free == TMP_RAM_IDS);
    // The older trunk put back in its place is refused: its extents are lost, and none is handed out twice.
    CN_CHECK(tmp_extent_io(space, nullptr, OS_IO_WRITE, TMP_RAM_IDS, image) == CN_OK);
    uint64_t used = tmp_test_stats(test).extents_used;
    uint64_t taken = 0;
    CN_CHECK(tmp_extent_take(space, &test->error, &taken) == CN_OK && taken == TMP_RAM_IDS + 1);
    CN_CHECK(tmp_extent_take(space, &test->error, &taken) == CN_OK && taken == SPACE_EXTENTS);
    CN_CHECK(tmp_test_stats(test).extents_used == used + 2 + TMP_RAM_IDS && space->disk_head == TMP_NONE);
    CN_CHECK(tmp_test_balanced(test, used + 2 + TMP_RAM_IDS));
}

CN_TEST(u_tmp_free_list)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, free_list_body, &test));
    // The space closes with extents still taken, and only the file holds them.
    tmp_test_stop(&test);
}

/* Appends one payload at a time until an append fails, which adds no byte. Returns the length at that point. */
static uint64_t limit_fill(struct tmp_stream *stream, uint8_t *bytes, cn_status *status)
{
    do {
        *status = tmp_test_append(stream, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes);
    } while (*status == CN_OK);
    return stream->length;
}

static void limit_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    uint64_t extents[10];
    struct tmp_stream stream;
    uint32_t n = 0;
    cn_status status = CN_OK;
    CN_CHECK(test->space->limit == 10);
    CN_CHECK(space_take_all(test, extents, 10));
    CN_CHECK(tmp_extent_take(test->space, &test->error, &extents[0]) == CN_ERR_TEMP_FULL);
    CN_CHECK(strcmp(test->error.message, "temp space limit reached") == 0 && test->error.code == CN_ERR_TEMP_FULL);
    CN_CHECK(tmp_test_stats(test).extents_peak == 10 && tmp_test_stats(test).file_extents == 10);
    // At every count of free extents, the append that needs one more fails, and every later call fails with it.
    for (uint32_t free = 1; free <= 9; free++) {
        tmp_extent_give(test->space, free - 1);
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
        CN_CHECK(limit_fill(&stream, bytes, &status) == (uint64_t)free * TMP_PAYLOAD_BYTES &&
                 status == CN_ERR_TEMP_FULL);
        CN_CHECK(tmp_stream_append(&stream, (cn_slice){bytes, 1}) == CN_ERR_TEMP_FULL);
        CN_CHECK(tmp_stream_seal(&stream) == CN_ERR_TEMP_FULL);
        CN_CHECK(tmp_stream_read_at(&stream, 0, bytes, 1, &n) == CN_ERR_TEMP_FULL);
        tmp_stream_drop(&stream);
        CN_CHECK(tmp_test_balanced(test, 10 - free));
    }
    for (uint64_t extent = 9; extent < 10; extent++) tmp_extent_give(test->space, extent);
    // Ten free: the index page of the ninth extent is the one over the limit.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(limit_fill(&stream, bytes, &status) == 9ull * TMP_PAYLOAD_BYTES && status == CN_ERR_TEMP_FULL);
    CN_CHECK(stream.height == 0 && tmp_test_balanced(test, 9));
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
    uint64_t first = 0;
    for (uint32_t i = 0; i < 10; i++) CN_CHECK(tmp_pages_alloc(&test->ctx, TMP_EXTENT_PAGES, &extents[i]) == CN_OK);
    CN_CHECK(tmp_pages_alloc(&test->ctx, 1, &first) == CN_ERR_TEMP_FULL);
    for (uint32_t i = 0; i < 10; i++) tmp_pages_free(&test->ctx, extents[i], TMP_EXTENT_PAGES);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_tmp_limit)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 10ull * TMP_EXTENT_BYTES + TMP_EXTENT_BYTES - 1) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, limit_body, &test));
    tmp_test_stop(&test);
    // Below one extent nothing fits. 0 and anything past the largest file both mean the largest file.
    static const struct {
        uint64_t bytes;
        uint64_t limit;
    } cases[] = {{TMP_EXTENT_BYTES - 1, 0}, {0, TMP_FILE_EXTENTS_MAX}, {UINT64_MAX, TMP_FILE_EXTENTS_MAX}};
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CN_CHECK(tmp_test_start(&test, 1, cases[i].bytes) == CN_OK);
        CN_CHECK(test.space->limit == cases[i].limit);
        tmp_test_stop(&test);
    }
}

static void pages_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    buf_pool *pool = test->base.pool;
    uint8_t slot = tmp_space_slot(test->space);
    uint64_t first = 0;
    if (strcmp(buf_test_mode(), "none") == 0) {
        (void)tmp_pages_alloc(&test->ctx, 0, &first);
        tmp_test_no_trap();
    }
    if (strcmp(buf_test_mode(), "many") == 0) {
        (void)tmp_pages_alloc(&test->ctx, TMP_EXTENT_PAGES + 1, &first);
        tmp_test_no_trap();
    }
    for (uint32_t count = 1; count <= TMP_EXTENT_PAGES; count++) {
        CN_CHECK(tmp_pages_alloc(&test->ctx, count, &first) == CN_OK && first % TMP_EXTENT_PAGES == 0);
        if (strcmp(buf_test_mode(), "inside") == 0) {
            tmp_pages_free(&test->ctx, first + 1, count);
            tmp_test_no_trap();
        }
        // Dirty pages, some written and read again, some never written.
        for (uint32_t i = 0; i < count; i++) {
            buf_frame *frame = nullptr;
            CN_CHECK(buf_new(pool, slot, first + i, FMT_PAGE_TEMP_DATA, 0, &frame) == CN_OK);
            memset(buf_data(frame) + FMT_PAGE_HDR_BYTES, (int)i + 1, FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES);
            buf_unfix(pool, frame, BUF_EXCLUSIVE);
        }
        if (count % 2 == 0) buf_clean_step(pool, TMP_EXTENT_PAGES);
        tmp_pages_free(&test->ctx, first, count);
        for (uint32_t i = 0; i < count; i++) CN_CHECK(buf_test_lookup(pool, slot, first + i) == nullptr);
        // A stream reuses the extent. If a stale frame of the pages were written now, the checksum of the stream would
        // fail.
        struct tmp_stream stream;
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, count, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
        CN_CHECK(stream.tail_extent == first / TMP_EXTENT_PAGES && tmp_stream_seal(&stream) == CN_OK);
        buf_clean_step(pool, TMP_EXTENT_PAGES);
        CN_CHECK(tmp_test_read_all(&stream, count, TMP_EXTENT_BYTES, bytes));
        tmp_stream_drop(&stream);
    }
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_tmp_pages)
{
    static struct tmp_test test;
    if (strcmp(buf_test_mode(), "") == 0) {
        CN_CHECK(buf_test_child("u_tmp_pages", "none") != 0);
        CN_CHECK(buf_test_child("u_tmp_pages", "many") != 0);
        CN_CHECK(buf_test_child("u_tmp_pages", "inside") != 0);
    }
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, pages_body, &test));
    tmp_test_stop(&test);
}

struct space_run {
    struct tmp_test test;
    _Atomic uint8_t owner[1u << 16];
};

/* Takes and frees extents in bulk, each claimed in owner while held, so that trunks spill and load under other
 * tasks. */
static void space_hammer(struct space_run *run, uint32_t index, int *failed)
{
    static uint64_t held[SPACE_TASKS][SPACE_HAMMER];
    uint64_t *extents = held[index];
    uint64_t rng = index;
    for (uint32_t round = 0; round < 30; round++) {
        uint32_t count = 1 + (uint32_t)(tmp_test_next(&rng) % SPACE_HAMMER);
        for (uint32_t i = 0; i < count; i++) {
            CN_CHECK(tmp_extent_take(run->test.space, &run->test.error, &extents[i]) == CN_OK);
            uint8_t none = 0;
            CN_CHECK(extents[i] < (1u << 16) && atomic_compare_exchange_strong(&run->owner[extents[i]], &none, 1));
        }
        for (uint32_t i = 0; i < count; i++) {
            uint32_t pick = i + (uint32_t)(tmp_test_next(&rng) % (count - i));
            uint64_t extent = extents[pick];
            extents[pick] = extents[i];
            atomic_store(&run->owner[extent], 0);
            tmp_extent_give(run->test.space, extent);
        }
    }
}

/* Streams of both modes and sizes, read back whole and at offsets, and temp pages, beside the other tasks. */
static void space_streams(struct space_run *run, uint32_t index, int *failed)
{
    static uint8_t bytes[SPACE_TASKS][TMP_EXTENT_BYTES];
    struct run_ctx ctx = run->test.ctx;
    struct base_error error = {0};
    ctx.error = &error;
    uint64_t rng = index;
    for (uint32_t round = 0; round < 8; round++) {
        struct tmp_stream stream;
        uint64_t key = index * 100 + round, first = 0;
        CN_CHECK(tmp_stream_create(&ctx, round % 2 == 0 ? TMP_FORWARD : TMP_REWINDABLE, &stream) == CN_OK);
        uint64_t length = tmp_test_next(&rng) % (12ull * TMP_PAYLOAD_BYTES);
        uint32_t piece = 1 + (uint32_t)(tmp_test_next(&rng) % TMP_EXTENT_BYTES);
        CN_CHECK(tmp_test_append(&stream, key, length, piece, bytes[index]) == CN_OK);
        CN_CHECK(tmp_pages_alloc(&ctx, 1 + round, &first) == CN_OK);
        if (length > 0) {
            uint64_t offset = tmp_test_next(&rng) % length;
            uint32_t n = 0;
            CN_CHECK(tmp_stream_read_at(&stream, offset, bytes[index], 1000, &n) == CN_OK);
            CN_CHECK(tmp_test_holds(bytes[index], key, offset, n));
        }
        CN_CHECK(tmp_stream_seal(&stream) == CN_OK && tmp_test_read_all(&stream, key, piece, bytes[index]));
        tmp_pages_free(&ctx, first, 1 + round);
        tmp_stream_drop(&stream);
    }
}

static void concurrent_body(void *arg, uint32_t index, int *failed)
{
    if (index % 2 == 0)
        space_hammer(arg, index, failed);
    else
        space_streams(arg, index, failed);
}

CN_TEST(u_tmp_concurrent)
{
    static struct space_run run;
    CN_CHECK(tmp_test_start(&run.test, 4, 0) == CN_OK);
    CN_CHECK(buf_test_run(&run.test.base, SPACE_TASKS, concurrent_body, &run));
    CN_CHECK(tmp_test_balanced(&run.test, 0) && run.test.space->trunk_seq > 0);
    for (uint32_t i = 0; i < (1u << 16); i++) CN_CHECK(atomic_load(&run.owner[i]) == 0);
    tmp_test_stop(&run.test);
}

static void shrink_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t buf[TMP_EXTENT_BYTES];
    const uint32_t sizes[] = {200, TMP_RAM_IDS + 100, 2};
    for (uint32_t i = 0; i < 3; i++) {
        struct tmp_stream stream;
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, 1, (uint64_t)sizes[i] * TMP_PAYLOAD_BYTES, sizeof buf, buf) == CN_OK);
        CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
        if (i == 2) CN_CHECK(tmp_test_read_all(&stream, 1, sizeof buf, buf));
        tmp_stream_drop(&stream);
        uint64_t bytes;
        CN_CHECK(tmp_test_stats(test).file_extents == 0 && os_file_size(test->file, &bytes) == CN_OK && bytes == 0);
    }
}

CN_TEST(u_tmp_shrink_idle)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, shrink_body, &test));
    tmp_test_stop(&test);
}
