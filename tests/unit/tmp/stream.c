/* Streams on the real OS: reads at any offset while appends go on, the two modes and what each frees, and the edges of
 * empty, exact and unsealed streams. */
#include "tmp_test.h"

#include <stdlib.h>

enum : uint32_t { STREAM_OFFSETS = 100000, STREAM_BATCH = 1000, STREAM_PIECE_MAX = 60, STREAM_READ_MAX = 200 };

/* Reads cap bytes at offset and checks them against the sequence of the key. */
static bool stream_read_at_holds(struct tmp_stream *stream, uint64_t key, uint64_t offset, uint32_t cap)
{
    static uint8_t got[STREAM_READ_MAX];
    uint32_t n = 0;
    uint64_t left = stream->length - offset;
    return tmp_stream_read_at(stream, offset, got, cap, &n) == CN_OK && n == (left < cap ? left : cap) &&
           tmp_test_holds(got, key, offset, n);
}

/* An offset below length in the tail of the writer, or just before it, so that reads cross into the tail. */
static uint64_t stream_pick(const struct tmp_stream *stream, uint64_t *rng)
{
    uint64_t pick = tmp_test_next(rng);
    uint64_t tail_start = stream->completed * TMP_PAYLOAD_BYTES;
    uint64_t in_tail = stream->length - tail_start;
    if (pick % 16 == 0 && stream->completed > 0) return tail_start - 1 - (pick >> 8) % STREAM_READ_MAX;
    return in_tail == 0 ? 0 : tail_start + (pick >> 8) % in_tail;
}

static int stream_order(const void *left, const void *right)
{
    uint64_t first = *(const uint64_t *)left, second = *(const uint64_t *)right;
    return (first > second) - (first < second);
}

static void read_while_append_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint64_t offsets[STREAM_OFFSETS], batch[STREAM_BATCH];
    static uint8_t piece[STREAM_PIECE_MAX];
    struct tmp_stream stream;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    uint64_t rng = 11;
    for (uint32_t i = 0; i < STREAM_OFFSETS; i++) {
        uint32_t size = 1 + (uint32_t)(tmp_test_next(&rng) % STREAM_PIECE_MAX);
        CN_CHECK(tmp_test_append(&stream, 1, size, size, piece) == CN_OK);
        offsets[i] = stream_pick(&stream, &rng);
        uint32_t cap = 1 + (uint32_t)(tmp_test_next(&rng) % STREAM_READ_MAX);
        CN_CHECK(stream_read_at_holds(&stream, 1, offsets[i], cap));
        if ((i + 1) % STREAM_BATCH != 0) continue;
        // The batch before this one, now old, reads the same bytes after later appends. It reads in order, so there are
        // few loads.
        uint32_t from = i + 1 < 2 * STREAM_BATCH ? 0 : i + 1 - 2 * STREAM_BATCH;
        memcpy(batch, &offsets[from], sizeof(batch));
        qsort(batch, STREAM_BATCH, sizeof(batch[0]), stream_order);
        for (uint32_t j = 0; j < STREAM_BATCH; j++)
            CN_CHECK(stream_read_at_holds(&stream, 1, batch[j], STREAM_READ_MAX));
    }
    CN_CHECK(stream.height == 1);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    memcpy(batch, &offsets[STREAM_OFFSETS - STREAM_BATCH], sizeof(batch));
    qsort(batch, STREAM_BATCH, sizeof(batch[0]), stream_order);
    for (uint32_t j = 0; j < STREAM_BATCH; j++) CN_CHECK(stream_read_at_holds(&stream, 1, batch[j], STREAM_READ_MAX));
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_tmp_read_while_append)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, read_while_append_body, &test));
    tmp_test_stop(&test);
}

/* The extent that the index names for ordinal, or TMP_NONE when there is none. */
static uint64_t stream_extent(struct tmp_stream *stream, uint64_t ordinal)
{
    uint64_t extent = TMP_NONE;
    return tmp_index_get(stream, ordinal, &extent) == CN_OK ? extent : UINT64_MAX - 1;
}

static void forward_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    struct tmp_stream forward, other;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &forward) == CN_OK);
    if (strcmp(buf_test_mode(), "close_after_drop") == 0) {
        struct tmp_reader late;
        CN_CHECK(tmp_reader_open(&forward, &late) == CN_OK);
        tmp_stream_drop(&forward);
        tmp_reader_close(&late);
        tmp_test_no_trap();
    }
    CN_CHECK(tmp_test_append(&forward, 1, 4ull * TMP_PAYLOAD_BYTES + 100, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    uint64_t freed[3];
    for (uint32_t i = 0; i < 3; i++) freed[i] = stream_extent(&forward, i);
    struct tmp_reader reader;
    CN_CHECK(tmp_reader_open(&forward, &reader) == CN_OK);
    uint64_t want = 3ull * TMP_PAYLOAD_BYTES + 10;
    for (uint32_t got = 0; reader.pos < want;) {
        uint32_t cap = (uint32_t)(want - reader.pos < 5000 ? want - reader.pos : 5000);
        CN_CHECK(tmp_stream_read(&reader, bytes, cap, &got) == CN_OK);
        CN_CHECK(got > 0 && tmp_test_holds(bytes, 1, reader.pos - got, got));
    }
    // A read frees the extents that the reads before it passed. Each left the index before it went back to the free
    // list.
    CN_CHECK(forward.released == 2);
    uint32_t got = 0;
    CN_CHECK(tmp_stream_read(&reader, bytes, 1, &got) == CN_OK && got == 1);
    CN_CHECK(forward.released == 3 && tmp_test_balanced(test, 2));
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(stream_extent(&forward, i) == TMP_NONE);
    uint32_t n = 0;
    if (strcmp(buf_test_mode(), "read_at") == 0) {
        (void)tmp_stream_read_at(&forward, 3ull * TMP_PAYLOAD_BYTES - 1, bytes, 1, &n);
        tmp_test_no_trap();
    }
    if (strcmp(buf_test_mode(), "rewind") == 0) {
        (void)tmp_stream_rewind(&reader);
        tmp_test_no_trap();
    }
    // Another stream takes the freed extents, and the index of the first one still names none of them.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &other) == CN_OK);
    CN_CHECK(tmp_test_append(&other, 2, 3ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(stream_extent(&other, i) == freed[2 - i]);
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(stream_extent(&forward, i) == TMP_NONE);
    CN_CHECK(tmp_stream_read_at(&forward, 3ull * TMP_PAYLOAD_BYTES, bytes, 100, &n) == CN_OK && n == 100);
    CN_CHECK(tmp_test_holds(bytes, 1, 3ull * TMP_PAYLOAD_BYTES, n));
    // The window of the writer: whole extents below the offset only.
    tmp_stream_release_below(&forward, 4ull * TMP_PAYLOAD_BYTES - 1);
    CN_CHECK(forward.released == 3);
    tmp_stream_release_below(&forward, 4ull * TMP_PAYLOAD_BYTES);
    CN_CHECK(forward.released == 4 && reader.pos < forward.released * TMP_PAYLOAD_BYTES);
    tmp_reader_close(&reader);
    CN_CHECK(tmp_test_append(&forward, 1, TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&forward) == CN_OK);
    // A new reader starts at the oldest readable byte, and the read to the end frees every extent.
    CN_CHECK(tmp_test_read_all(&forward, 1, 7000, bytes));
    CN_CHECK(forward.released == forward.completed && forward.completed == 6);
    // All extents are freed, even the partial last one, and the end stays readable as the end.
    CN_CHECK(tmp_reader_open(&forward, &reader) == CN_OK && reader.pos == forward.length);
    CN_CHECK(tmp_stream_read(&reader, bytes, 10, &n) == CN_EOF && n == 0);
    CN_CHECK(tmp_stream_read_at(&forward, forward.length, bytes, 10, &n) == CN_OK && n == 0);
    tmp_reader_close(&reader);
    CN_CHECK(tmp_stream_seal(&other) == CN_OK && tmp_test_read_all(&other, 2, 7000, bytes));
    tmp_stream_drop(&other);
    CN_CHECK(tmp_test_balanced(test, 0));
    tmp_stream_drop(&forward);
    CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    // An index page goes back with the last entry that it holds: past 509 of 600 extents, one of the two is left.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &forward) == CN_OK);
    CN_CHECK(tmp_test_append(&forward, 1, 600ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    CN_CHECK(forward.height == 1 && tmp_test_balanced(test, 602));
    CN_CHECK(tmp_reader_open(&forward, &reader) == CN_OK);
    while (reader.pos <= 509ull * TMP_PAYLOAD_BYTES)
        CN_CHECK(tmp_stream_read(&reader, bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK && n == TMP_PAYLOAD_BYTES);
    CN_CHECK(forward.released == 509 && tmp_test_balanced(test, 600 - 509 + 1));
    tmp_reader_close(&reader);
    tmp_stream_drop(&forward);
    CN_CHECK(tmp_test_balanced(test, 0));
}

static void rewindable_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    struct tmp_stream stream;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 3, 2ull * TMP_PAYLOAD_BYTES, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    memset(bytes, 0x5A, sizeof(bytes));
    while (stream.length < (1ull << 30))
        CN_CHECK(tmp_stream_append(&stream, (cn_slice){bytes, sizeof(bytes)}) == CN_OK);
    CN_CHECK(stream.height == 2 && stream.released == 0);
    uint32_t n = 0;
    CN_CHECK(tmp_stream_read_at(&stream, 0, bytes, 4096, &n) == CN_OK && n == 4096 && tmp_test_holds(bytes, 3, 0, n));
    CN_CHECK(tmp_stream_read_at(&stream, stream.length - 10, bytes, 4096, &n) == CN_OK && n == 10 && bytes[0] == 0x5A);
    struct tmp_reader reader;
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, bytes, TMP_EXTENT_BYTES, &n) == CN_OK && n == TMP_EXTENT_BYTES);
    CN_CHECK(tmp_stream_rewind(&reader) == CN_OK && reader.pos == 0);
    CN_CHECK(tmp_stream_read(&reader, bytes, 3000, &n) == CN_OK && n == 3000 && tmp_test_holds(bytes, 3, 0, n));
    tmp_reader_close(&reader);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
}

CN_TEST(u_tmp_stream_modes)
{
    static struct tmp_test test;
    if (strcmp(buf_test_mode(), "") == 0) {
        CN_CHECK(buf_test_child("u_tmp_stream_modes", "read_at") != 0);
        CN_CHECK(buf_test_child("u_tmp_stream_modes", "rewind") != 0);
        CN_CHECK(buf_test_child("u_tmp_stream_modes", "close_after_drop") != 0);
    }
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, forward_body, &test));
    if (strcmp(buf_test_mode(), "") == 0) CN_CHECK(buf_test_run(&test.base, 1, rewindable_body, &test));
    tmp_test_stop(&test);
}

/* Reads once through the reader. Returns the status, and n is checked against the key at the position of the reader. */
static cn_status stream_read_once(struct tmp_reader *reader, uint64_t key, uint32_t cap, uint32_t *n)
{
    static uint8_t got[TMP_EXTENT_BYTES];
    uint64_t pos = reader->pos;
    cn_status status = tmp_stream_read(reader, got, cap, n);
    return status == CN_OK && !tmp_test_holds(got, key, pos, *n) ? CN_ERR_CORRUPT_TEMP : status;
}

static void edges_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    struct tmp_stream stream, zeroed = {0};
    struct tmp_reader reader;
    uint32_t n = 1;
    tmp_stream_drop(&zeroed);
    // Temp page ids and stream ids come from one counter.
    uint64_t id = tmp_space_new_id(test->space);
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK && stream.id == id + 1);
    CN_CHECK(tmp_space_new_id(test->space) == id + 2);
    tmp_stream_drop(&stream);
    // Empty: there is nothing to read before the seal, the end comes after it, and there is no tail slab or extent
    // either way.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_stream_append(&stream, (cn_slice){bytes, 0}) == CN_OK);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, bytes, 10, &n) == CN_OK && n == 0);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    CN_CHECK(tmp_stream_read(&reader, bytes, 10, &n) == CN_EOF && n == 0);
    CN_CHECK(tmp_test_slabs(test) == 2 && tmp_test_balanced(test, 0));
    tmp_reader_close(&reader);
    tmp_stream_drop(&stream);
    // Exactly two extents of payload: the seal writes the full tail and leaves no tail extent.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 4, 2ull * TMP_PAYLOAD_BYTES, 4096, bytes) == CN_OK);
    CN_CHECK(stream.completed == 1 && tmp_test_balanced(test, 2));
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    CN_CHECK(stream.completed == 2 && stream.tail_extent == TMP_NONE && tmp_test_balanced(test, 2));
    CN_CHECK(tmp_test_slabs(test) == 1);
    CN_CHECK(tmp_stream_read_at(&stream, stream.length, bytes, 10, &n) == CN_OK && n == 0);
    CN_CHECK(tmp_stream_read_at(&stream, stream.length - 1, bytes, 10, &n) == CN_OK && n == 1);
    CN_CHECK(tmp_test_holds(bytes, 4, stream.length - 1, 1));
    CN_CHECK(tmp_test_read_all(&stream, 4, TMP_EXTENT_BYTES, bytes));
    CN_CHECK(tmp_test_slabs(test) == 2);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    // A reader follows a writer that is still appending: it reads the tail, then the same bytes once they are written.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
    for (uint32_t round = 0; round < 9; round++) {
        CN_CHECK(tmp_test_append(&stream, 5, 30000, 30000, bytes) == CN_OK);
        CN_CHECK(stream_read_once(&reader, 5, 20000, &n) == CN_OK && n == 20000);
        CN_CHECK(stream_read_once(&reader, 5, 0, &n) == CN_OK && n == 0);
    }
    uint64_t rest = 0;
    do {
        CN_CHECK(stream_read_once(&reader, 5, TMP_EXTENT_BYTES, &n) == CN_OK);
        rest += n;
    } while (n > 0);
    CN_CHECK(rest == 90000);
    CN_CHECK(stream.released == stream.length / TMP_PAYLOAD_BYTES && tmp_test_balanced(test, 1));
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    CN_CHECK(stream_read_once(&reader, 5, 10, &n) == CN_EOF && n == 0);
    CN_CHECK(stream.released == stream.completed && tmp_test_balanced(test, 0));
    tmp_reader_close(&reader);
    tmp_stream_drop(&stream);
    // Dropped unsealed, with its tail, window and index pages: every extent and slab comes back.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 6, 20ull * TMP_PAYLOAD_BYTES + 7, TMP_EXTENT_BYTES, bytes) == CN_OK);
    CN_CHECK(tmp_stream_read_at(&stream, 5, bytes, 10, &n) == CN_OK && tmp_test_holds(bytes, 6, 5, n));
    CN_CHECK(stream.height == 1 && tmp_test_slabs(test) == 3 && tmp_test_balanced(test, 22));
    uint64_t first_id = stream.id;
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    // The seal writes zeros after the last byte, not what the reused tail slab held before.
    uint64_t extent = TMP_NONE;
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK && stream.id != first_id);
    CN_CHECK(tmp_test_append(&stream, 7, 100, 100, bytes) == CN_OK && tmp_stream_seal(&stream) == CN_OK);
    CN_CHECK(tmp_index_get(&stream, 0, &extent) == CN_OK && extent != TMP_NONE);
    uint8_t *disk = test->base.scratch;
    CN_CHECK(tmp_extent_io(test->space, nullptr, OS_IO_READ, extent, disk) == CN_OK &&
             tmp_test_holds(disk + 16, 7, 0, 100));
    for (uint32_t i = 16 + 100; i < TMP_EXTENT_BYTES; i++) CN_CHECK(disk[i] == 0);
    tmp_stream_drop(&stream);
}

/* A reader reads ahead in the slabs it asks for, 2, 4, 8 or TMP_DEPTH, and reads the stream back whole. */
static void reader_depth_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t piece[TMP_PAYLOAD_BYTES];
    enum : uint64_t { LENGTH = 21 * TMP_PAYLOAD_BYTES + 77 };
    mem_runtime *runtime = test->base.runtime;
    for (uint32_t slabs = 2; slabs <= TMP_DEPTH; slabs *= 2) {
        struct tmp_stream stream;
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
        CN_CHECK(tmp_test_append(&stream, slabs, LENGTH, 1000, piece) == CN_OK && tmp_stream_seal(&stream) == CN_OK);
        struct tmp_reader reader;
        CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK);
        const uint32_t used = mem_used_of(runtime, test->account);
        tmp_reader_buffer(&reader, slabs);
        CN_CHECK(reader.ahead != nullptr && mem_used_of(runtime, test->account) == used + slabs);
        for (uint64_t at = 0; at < LENGTH;) {
            uint32_t n = 0;
            CN_CHECK(tmp_stream_read(&reader, piece, 999, &n) == CN_OK && n && tmp_test_holds(piece, slabs, at, n));
            at += n;
        }
        uint32_t n = 0;
        CN_CHECK(tmp_stream_read(&reader, piece, 999, &n) == CN_EOF);
        tmp_reader_close(&reader);
        tmp_stream_drop(&stream);
        CN_CHECK(tmp_test_balanced(test, 0) && tmp_test_slabs(test) == 1);
    }
}

CN_TEST(u_tmp_reader_depth)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, reader_depth_body, &test));
    tmp_test_stop(&test);
}

CN_TEST(u_tmp_stream_edges)
{
    static struct tmp_test test;
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, edges_body, &test));
    tmp_test_stop(&test);
}

enum {
    SAVED_ID = 0,
    SAVED_LENGTH = 8,
    SAVED_RELEASED = 16,
    SAVED_COMPLETED = 24,
    SAVED_ROOT = 32,
    SAVED_HEIGHT = 96,
    SAVED_MODE = 97,
    SAVED_SEALED = 98,
    SAVED_PAD = 103
};

static void saved_put(uint8_t *saved, uint32_t offset, uint64_t value)
{
    base_wcursor cur = {saved + offset, saved + TMP_SAVED_BYTES};
    bool written = base_wr_u64le(&cur, value);
    CN_ASSERT(written);
}

/* A copy of good with one u64 (or, for bytes, one byte) changed is refused with message, and the stream is left
 * zeroed. */
static bool saved_refused(struct tmp_test *test, const uint8_t *good, uint32_t offset, uint64_t value, bool byte,
                          const char *message)
{
    uint8_t saved[TMP_SAVED_BYTES];
    memcpy(saved, good, TMP_SAVED_BYTES);
    if (byte)
        saved[offset] = (uint8_t)value;
    else
        saved_put(saved, offset, value);
    struct tmp_stream stream;
    return tmp_stream_load(&test->ctx, saved, &stream) == CN_ERR_CORRUPT_TEMP && stream.id == 0 &&
           stream.ctx.temp == nullptr && strcmp(test->error.message, message) == 0;
}

static void save_body(void *arg, uint32_t, int *failed)
{
    struct tmp_test *test = arg;
    static uint8_t bytes[TMP_EXTENT_BYTES];
    uint8_t rewindable[TMP_SAVED_BYTES], forward[TMP_SAVED_BYTES], empty[TMP_SAVED_BYTES];
    struct tmp_stream stream;
    struct tmp_reader reader;
    uint32_t n = 0;
    if (strcmp(buf_test_mode(), "save_unsealed") == 0) {
        CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
        tmp_stream_save(&stream, rewindable);
        tmp_test_no_trap();
    }
    // A rewindable stream with an index page: once saved, the stream owns nothing. Once loaded, it reads and drops
    // whole.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 9ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK && stream.height == 1);
    CN_CHECK(tmp_stream_read_at(&stream, 0, bytes, 1, &n) == CN_OK && tmp_test_slabs(test) == 2);
    tmp_stream_save(&stream, rewindable);
    CN_CHECK(stream.id == 0 && stream.ctx.temp == nullptr && tmp_test_slabs(test) == 1);
    CN_CHECK(tmp_test_balanced(test, 11));
    CN_CHECK(tmp_stream_load(&test->ctx, rewindable, &stream) == CN_OK && stream.sealed);
    CN_CHECK(tmp_test_read_all(&stream, 1, 7000, bytes) && tmp_test_read_all(&stream, 1, TMP_PAYLOAD_BYTES, bytes));
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
    // A forward stream read past the extents of its first index page goes on from retained.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 2, 600ull * TMP_PAYLOAD_BYTES + 5, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK && tmp_reader_open(&stream, &reader) == CN_OK);
    while (reader.pos <= 509ull * TMP_PAYLOAD_BYTES)
        CN_CHECK(tmp_stream_read(&reader, bytes, TMP_PAYLOAD_BYTES, &n) == CN_OK);
    tmp_reader_close(&reader);
    CN_CHECK(stream.released == 509 && stream.root[0] == 0);
    tmp_stream_save(&stream, forward);
    CN_CHECK(tmp_stream_load(&test->ctx, forward, &stream) == CN_OK && stream.released == 509);
    CN_CHECK(tmp_reader_open(&stream, &reader) == CN_OK && reader.pos == 509ull * TMP_PAYLOAD_BYTES);
    tmp_reader_close(&reader);
    tmp_stream_save(&stream, forward);
    CN_CHECK(tmp_stream_load(&test->ctx, forward, &stream) == CN_OK && tmp_test_read_all(&stream, 2, 9000, bytes));
    CN_CHECK(stream.released == stream.completed);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
    // An empty stream.
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_FORWARD, &stream) == CN_OK && tmp_stream_seal(&stream) == CN_OK);
    tmp_stream_save(&stream, empty);
    CN_CHECK(tmp_stream_load(&test->ctx, empty, &stream) == CN_OK && tmp_test_read_all(&stream, 3, 10, bytes));
    tmp_stream_drop(&stream);
    // Every field that the saver would not write is refused alone.
    uint8_t live[TMP_SAVED_BYTES];
    CN_CHECK(tmp_stream_create(&test->ctx, TMP_REWINDABLE, &stream) == CN_OK);
    CN_CHECK(tmp_test_append(&stream, 1, 9ull * TMP_PAYLOAD_BYTES + 1, TMP_PAYLOAD_BYTES, bytes) == CN_OK);
    CN_CHECK(tmp_stream_seal(&stream) == CN_OK);
    uint64_t id = stream.id, page = stream.root[0];
    tmp_stream_save(&stream, live);
    CN_CHECK(saved_refused(test, live, SAVED_SEALED, 0, true, "saved temp stream not sealed"));
    CN_CHECK(saved_refused(test, live, SAVED_PAD, 1, true, "saved temp stream with a nonzero pad"));
    CN_CHECK(saved_refused(test, live, SAVED_ID, 0, false, "saved temp stream of an unknown id"));
    uint64_t next = tmp_space_new_id(test->space) + 1;
    CN_CHECK(saved_refused(test, live, SAVED_ID, next, false, "saved temp stream of an unknown id"));
    CN_CHECK(saved_refused(test, live, SAVED_MODE, 2, true, "saved temp stream with a bad mode"));
    CN_CHECK(saved_refused(test, live, SAVED_COMPLETED, 9, false,
                           "saved temp stream whose extents disagree with its length"));
    CN_CHECK(saved_refused(test, live, SAVED_LENGTH, 9ull * TMP_PAYLOAD_BYTES, false,
                           "saved temp stream whose extents disagree with its length"));
    CN_CHECK(
        saved_refused(test, live, SAVED_RELEASED, 1, false, "saved temp stream released past what its mode allows"));
    CN_CHECK(saved_refused(test, live, SAVED_HEIGHT, 0, true, "saved temp stream with a bad height"));
    CN_CHECK(saved_refused(test, live, SAVED_HEIGHT, 2, true, "saved temp stream with a bad height"));
    CN_CHECK(saved_refused(test, live, SAVED_HEIGHT, 4, true, "saved temp stream with a bad height"));
    CN_CHECK(saved_refused(test, live, SAVED_HEIGHT, 255, true, "saved temp stream with a bad height"));
    CN_CHECK(saved_refused(test, live, SAVED_ROOT, 0, false, "saved temp stream with a bad root entry"));
    CN_CHECK(saved_refused(test, live, SAVED_ROOT, tmp_test_stats(test).file_extents + 1, false,
                           "saved temp stream with a bad root entry"));
    CN_CHECK(saved_refused(test, live, SAVED_ROOT + 8, page, false, "saved temp stream with a bad root entry"));
    // A forward stream that still names a subtree that it released, or is released past its extents.
    CN_CHECK(saved_refused(test, forward, SAVED_ROOT, 5, false, "saved temp stream with a bad root entry"));
    CN_CHECK(saved_refused(test, forward, SAVED_RELEASED, 602, false,
                           "saved temp stream released past what its mode allows"));
    CN_CHECK(tmp_stream_load(&test->ctx, live, &stream) == CN_OK && stream.id == id);
    tmp_stream_drop(&stream);
    CN_CHECK(tmp_test_balanced(test, 0));
}

CN_TEST(u_tmp_stream_save)
{
    static struct tmp_test test;
    if (strcmp(buf_test_mode(), "") == 0) CN_CHECK(buf_test_child("u_tmp_stream_save", "save_unsealed") != 0);
    CN_CHECK(tmp_test_start(&test, 1, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base, 1, save_body, &test));
    tmp_test_stop(&test);
}
