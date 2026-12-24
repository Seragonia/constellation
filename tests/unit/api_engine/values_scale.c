/* Values past the memory limit and past one batch of credit: a string, a list and a path larger than the limit, read
 * with earlier batches held, a map key of 64 MiB, a list nested 1,000,000 deep, an Arrow stream at one batch of credit,
 * and the host-buffer export of a 100 MiB string and a 300 MiB bytes value. */
#include "engine_test.h"

#include "cn_arrow_abi.h"
#include "constellation_arrow.h"

#include <errno.h>
#include <stdlib.h>

enum : uint64_t {
    MIB = 1ull << 20,
    ERROR_LIMIT = 32 * MIB,
    STRING_BYTES = 64 * MIB,
    KEY_BYTES = 64 * MIB,
    BIG_STRING = 100 * MIB,
    BIG_BYTES = 300 * MIB,
    SLAB_VALUE = 70000,
    LIST_ITEMS = 8000000,
    PATH_STEPS = 500000,
    DEEP_LEVELS = 1000000,
    /* About 120 s on an idle machine at the smallest limit. A walk quadratic in depth would take hours. */
    DEEP_MS = 300000,
};

enum : uint32_t {
    TEXT_PERIOD = 26 * 2520, /* a multiple of 26: a block of it repeats the alphabet exactly */
    BYTES_PERIOD = 65536,    /* a multiple of 256, the period of the byte pattern */
    ONE_BATCH = 65536,
};

static uint8_t text_block[TEXT_PERIOD];
static uint8_t bytes_block[BYTES_PERIOD];
static const uint8_t x_block[1] = {'x'};
static const uint8_t pair_block[2] = {1, 2};
static uint8_t lob_buf[MIB];

static const char CHAIN_NODES[] = "UNWIND range(0, 500000) AS i CREATE (:C {i: i})";
static const char CHAIN_INDEX[] = "CREATE INDEX c_i FOR (n:C) ON (n.i)";
static const char CHAIN_LINKS[] =
    "UNWIND range(0, 499999) AS i MATCH (a:C {i: i}), (b:C {i: i + 1}) CREATE (a)-[:NEXT]->(b)";
static const char STRING_Q[] = "RETURN reduce(s = 'x', i IN range(1, 26) | s + s) AS s";
static const char LIST_Q[] = "RETURN range(1, 8000000) AS l";
static const char PATH_Q[] = "MATCH p = (a:C {i: 0})-[:NEXT*500000]->(b:C) RETURN p";
static const char READ_Q[] = "RETURN $m AS m";
static const char ROWS_Q[] = "UNWIND [1, 2, 3] AS i RETURN CASE WHEN i = 2 THEN $m ELSE {a: i} END AS m";
static const char SLAB_Q[] = "UNWIND [1, 2, 3] AS i RETURN CASE WHEN i = 2 THEN $big ELSE 'x' END AS s";
static const char MIXED_Q[] = "UNWIND [1, 2, 3, 4] AS i RETURN CASE WHEN i = 2 THEN $s ELSE 'x' END AS s, "
                              "CASE WHEN i = 3 THEN $b ELSE $small END AS b";
static const char REFUSE_Q[] = "UNWIND range(1, 6) AS i RETURN CASE WHEN i % 2 = 0 THEN $s ELSE 'x' END AS s";

static void fill_blocks(void)
{
    for (uint32_t i = 0; i < TEXT_PERIOD; i++) text_block[i] = (uint8_t)('a' + i % 26);
    for (uint32_t i = 0; i < BYTES_PERIOD; i++) bytes_block[i] = (uint8_t)(i * 7 + 3);
}

/* The n bytes, from offset off, of a value that repeats block, which has period bytes. */
static void copy_pattern(uint8_t *dst, uint64_t n, uint64_t off, const uint8_t *block, uint32_t period)
{
    for (uint64_t k = 0; k < n;) {
        uint64_t at = (off + k) % period;
        uint64_t run = period - at < n - k ? period - at : n - k;
        memcpy(dst + k, block + at, run);
        k += run;
    }
}

static bool same_pattern(const uint8_t *got, uint64_t n, uint64_t off, const uint8_t *block, uint32_t period)
{
    for (uint64_t k = 0; k < n;) {
        uint64_t at = (off + k) % period;
        uint64_t run = period - at < n - k ? period - at : n - k;
        if (memcmp(got + k, block + at, run) != 0) return false;
        k += run;
    }
    return true;
}

/* The smallest memory limit that the API accepts, read from the refusal of one below it. */
static uint64_t minimum_limit(void)
{
    static cn_error error;
    char path[CN_TEST_PATH];
    cn_db database;
    scratch_path(path, sizeof path, "values_scale_min");
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 1u << 20,
                               .threads = 2};
    if (cn_open(path, strlen(path), &options, &database, &error) != CN_ERR_LIMIT_TOO_SMALL) return 0;
    const char *digits = strpbrk(cn_error_message(&error), "0123456789");
    cn_test_remove(path);
    return digits == nullptr ? 0 : strtoull(digits, nullptr, 10);
}

static bool open_file(const char *path, uint64_t limit, cn_db *database, cn_conn *conn)
{
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = limit,
                               .threads = 2};
    return cn_open(path, strlen(path), &options, database, nullptr) == CN_OK &&
           cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool open_at(const char *name, uint64_t limit, char *path, size_t cap, cn_db *database, cn_conn *conn)
{
    scratch_path(path, cap, name);
    return open_file(path, limit, database, conn);
}

/* Closes all handles, closes the database, and removes its file. */
static bool close_at(const char *path, cn_db database, cn_conn conn)
{
    bool ok = cn_disconnect(conn) == CN_OK && all_closed(database);
    ok = cn_close(database) == CN_OK && ok;
    return cn_test_remove(path) != 0 && ok;
}

/* Takes and releases every batch of the result, then closes the result. */
static bool drain_close(cn_result result)
{
    cn_batch batch;
    cn_status status = CN_OK;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) cn_batch_release(batch);
    return status == CN_EOF && cn_result_close(result) == CN_OK;
}

static bool expect_event(cn_value_reader reader, cn_value_event want, cn_value *value)
{
    cn_value_event event = 0;
    return cn_value_reader_next(reader, &event, value, nullptr) == CN_OK && event == want;
}

/* Binds parameter name to n bytes that repeat block, streamed through a writer in 1 MiB pieces. */
static bool bind_pattern(cn_stmt stmt, const char *name, uint32_t type, uint64_t n, const uint8_t *block,
                         uint32_t period)
{
    static uint8_t piece[MIB];
    cn_value_writer w = {0};
    if (cn_bind_value_begin(stmt, name, strlen(name), &w) != CN_OK) return false;
    if (cn_value_writer_scalar(w, &(cn_value){.type = type, .flags = CN_VALUE_LARGE, .u.bytes.len = n}) != CN_OK)
        return false;
    for (uint64_t off = 0; off < n; off += MIB) {
        uint32_t k = n - off < MIB ? (uint32_t)(n - off) : (uint32_t)MIB;
        copy_pattern(piece, k, off, block, period);
        if (cn_value_writer_bytes(w, piece, k) != CN_OK) return false;
    }
    return cn_value_writer_end(w) == CN_OK;
}

/* Binds parameter m to the map {K: 1}, where K is KEY_BYTES long and is streamed as key pieces of 1 MiB. */
static bool bind_big_key(cn_stmt stmt)
{
    static uint8_t piece[MIB];
    cn_value_writer w = {0};
    const cn_value one = {.type = CN_TYPE_INT64, .u.i64 = 1};
    if (cn_bind_value_begin(stmt, "m", 1, &w) != CN_OK) return false;
    if (cn_value_writer_begin(w, CN_VE_MAP_BEGIN) != CN_OK || cn_value_writer_begin(w, CN_VE_MAP_KEY) != CN_OK)
        return false;
    for (uint64_t off = 0; off < KEY_BYTES; off += MIB) {
        copy_pattern(piece, MIB, off, text_block, TEXT_PERIOD);
        if (cn_value_writer_bytes(w, piece, (uint32_t)MIB) != CN_OK) return false;
    }
    return cn_value_writer_end(w) == CN_OK && cn_value_writer_scalar(w, &one) == CN_OK &&
           cn_value_writer_end(w) == CN_OK;
}

/* The n bytes of the lob, read in pieces, repeat block. */
static bool lob_is(cn_lob lob, uint64_t n, const uint8_t *block, uint32_t period)
{
    uint64_t size = 0;
    uint64_t off = 0;
    if (cn_lob_size(lob, &size) != CN_OK || size != n) return false;
    while (off < n) {
        uint32_t got = 0;
        if (cn_lob_read(lob, off, lob_buf, sizeof lob_buf, &got, nullptr) != CN_OK || got == 0) return false;
        if (!same_pattern(lob_buf, got, off, block, period)) return false;
        off += got;
    }
    return off == n;
}

/* The cell at (col, row) is a large string or bytes value of n bytes that repeat block. Its lob is closed again. */
static bool cell_large_is(cn_batch batch, uint32_t col, uint32_t row, uint32_t type, uint64_t n, const uint8_t *block,
                          uint32_t period)
{
    cn_value value = {0};
    cn_lob lob = {0};
    return cn_batch_value(batch, col, row, &value) == CN_OK && value.type == type &&
           (value.flags & CN_VALUE_LARGE) != 0 && value.u.bytes.len == n &&
           cn_lob_open(batch, col, row, &lob, nullptr) == CN_OK && lob_is(lob, n, block, period) &&
           cn_lob_close(lob) == CN_OK;
}

static bool small_cell_is(cn_batch batch, uint32_t col, uint32_t row, uint32_t type, const uint8_t *bytes, uint64_t len)
{
    cn_value value = {0};
    return cn_batch_value(batch, col, row, &value) == CN_OK && value.type == type &&
           (value.flags & CN_VALUE_LARGE) == 0 && value.u.bytes.len == len &&
           memcmp(value.u.bytes.ptr, bytes, len) == 0;
}

struct held {
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
};

/* Runs text, and keeps its first batch (which must have one row). */
static bool run_first(cn_conn conn, const char *text, struct held *h)
{
    uint32_t rows = 0;
    return cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &h->stmt, nullptr) == CN_OK &&
           cn_execute(h->stmt, &h->result, nullptr) == CN_OK &&
           cn_result_next(h->result, &h->batch, nullptr) == CN_OK && cn_batch_rows(h->batch, &rows) == CN_OK &&
           rows == 1;
}

/* The list from 1 to items, where every item is an int64. */
static bool list_is_range(cn_batch batch, uint64_t items)
{
    cn_value_reader reader = {0};
    cn_value value = {0};
    bool ok =
        cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK && expect_event(reader, CN_VE_LIST_BEGIN, &value);
    for (uint64_t i = 1; ok && i <= items; i++)
        ok = expect_event(reader, CN_VE_SCALAR, &value) && value.type == CN_TYPE_INT64 && value.u.i64 == (int64_t)i;
    ok = ok && expect_event(reader, CN_VE_LIST_END, &value) && expect_event(reader, CN_VE_END, &value);
    return cn_value_reader_close(reader) == CN_OK && ok;
}

static bool path_is(cn_batch batch, uint64_t steps)
{
    cn_value_reader reader = {0};
    cn_value value = {0};
    cn_value_event event = 0;
    uint64_t nodes = 0;
    uint64_t rels = 0;
    bool ok =
        cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK && expect_event(reader, CN_VE_PATH_BEGIN, &value);
    while (ok) {
        ok = cn_value_reader_next(reader, &event, &value, nullptr) == CN_OK;
        if (!ok || event == CN_VE_PATH_END) break;
        nodes += event == CN_VE_PATH_NODE;
        rels += event == CN_VE_PATH_REL;
    }
    ok = ok && event == CN_VE_PATH_END && nodes == steps + 1 && rels == steps;
    return cn_value_reader_close(reader) == CN_OK && ok;
}

/* The map {K: 1} of row, where K is KEY_BYTES long and is read through its lob. */
static bool big_key_map_is(cn_batch batch, uint32_t row)
{
    cn_value_reader reader = {0};
    cn_value value = {0};
    cn_lob lob = {0};
    bool ok =
        cn_value_reader_open(batch, 0, row, &reader, nullptr) == CN_OK && expect_event(reader, CN_VE_MAP_BEGIN, &value);
    ok = ok && expect_event(reader, CN_VE_MAP_KEY, &value) && value.type == CN_TYPE_STRING &&
         (value.flags & CN_VALUE_LARGE) != 0;
    ok = ok && cn_value_reader_lob(reader, &lob) == CN_OK && lob_is(lob, KEY_BYTES, text_block, TEXT_PERIOD) &&
         cn_lob_close(lob) == CN_OK;
    ok = ok && expect_event(reader, CN_VE_SCALAR, &value) && value.type == CN_TYPE_INT64 && value.u.i64 == 1;
    ok = ok && expect_event(reader, CN_VE_MAP_END, &value) && expect_event(reader, CN_VE_END, &value);
    return cn_value_reader_close(reader) == CN_OK && ok;
}

/* The map {a: want} of row. */
static bool small_map_is(cn_batch batch, uint32_t row, int64_t want)
{
    cn_value_reader reader = {0};
    cn_value value = {0};
    bool ok = cn_value_reader_open(batch, 0, row, &reader, nullptr) == CN_OK &&
              expect_event(reader, CN_VE_MAP_BEGIN, &value) && expect_event(reader, CN_VE_MAP_KEY, &value) &&
              value.type == CN_TYPE_STRING && value.u.bytes.len == 1 && value.u.bytes.ptr[0] == 'a';
    ok = ok && expect_event(reader, CN_VE_SCALAR, &value) && value.type == CN_TYPE_INT64 && value.u.i64 == want;
    ok = ok && expect_event(reader, CN_VE_MAP_END, &value) && expect_event(reader, CN_VE_END, &value);
    return cn_value_reader_close(reader) == CN_OK && ok;
}

/* Whether row i of an Arrow array is not null. */
static bool is_valid(const struct ArrowArray *a, int64_t i)
{
    const uint8_t *bits = a->buffers[0];
    return bits == nullptr || (bits[(a->offset + i) >> 3] >> ((a->offset + i) & 7) & 1);
}

static int64_t i64_at(const struct ArrowArray *a, int64_t i)
{
    return ((const int64_t *)a->buffers[1])[a->offset + i];
}

/* Entry i of a large_utf8 or large_binary array holds len bytes that repeat block from offset 0. */
static bool large_entry_is(const struct ArrowArray *a, int64_t i, uint64_t len, const uint8_t *block, uint32_t period)
{
    const int64_t *offsets = a->buffers[1];
    const uint8_t *data = a->buffers[2];
    const int64_t from = offsets[a->offset + i];
    const int64_t to = offsets[a->offset + i + 1];
    return (uint64_t)(to - from) == len && same_pattern(data + from, len, 0, block, period);
}

/* A statement of SLAB_Q with its parameter bound and a credit of one batch. */
static bool slab_statement(cn_conn conn, cn_stmt *stmt)
{
    return cn_prepare(conn, CN_LANG_OPENCYPHER, SLAB_Q, strlen(SLAB_Q), 0, stmt, nullptr) == CN_OK &&
           bind_pattern(*stmt, "big", CN_TYPE_STRING, SLAB_VALUE, text_block, TEXT_PERIOD) &&
           cn_stmt_set_u64(*stmt, CN_STMT_RESULT_CREDIT_BYTES, ONE_BATCH) == CN_OK;
}

/* REFERENCE: each array is held until the next call answers EAGAIN, then released. The value above a slab is read
 * through its lob handle while its array is held. */
static bool credit_reference(cn_conn conn)
{
    cn_stmt stmt;
    cn_result result;
    struct ArrowArrayStream stream;
    struct ArrowArray held = {0};
    struct ArrowArray array = {0};
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_REFERENCE};
    bool have = false;
    uint32_t waits = 0;
    int64_t rows = 0;
    if (!slab_statement(conn, &stmt) || cn_execute(stmt, &result, nullptr) != CN_OK) return false;
    if (cn_result_arrow_stream(result, &options, &stream, nullptr) != CN_OK) return false;
    for (;;) {
        int rc = stream.get_next(&stream, &array);
        if (rc == EAGAIN) {
            if (!have) return false;
            held.release(&held);
            have = false;
            waits++;
            continue;
        }
        if (rc != 0) return false;
        if (array.release == nullptr) break;
        held = array;
        have = true;
        const struct ArrowArray *cell = array.children[0];
        for (int64_t i = 0; i < cell->length; i++, rows++) {
            if (rows == 1) {
                if (is_valid(cell->children[0], i) || i64_at(cell->children[2], i) != (int64_t)SLAB_VALUE) return false;
                cn_lob lob = {(uint64_t)i64_at(cell->children[1], i)};
                if (!lob_is(lob, SLAB_VALUE, text_block, TEXT_PERIOD)) return false;
            } else if (is_valid(cell->children[1], i) || !large_entry_is(cell->children[0], i, 1, x_block, 1)) {
                return false;
            }
        }
    }
    if (have) held.release(&held);
    stream.release(&stream);
    return rows == 3 && waits >= 1 && cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK;
}

/* ERROR: the array held at one batch of credit makes the next call EAGAIN. Once it is released, the value above a slab
 * ends the stream, and cn_result_next continues from its row. */
static bool credit_error(cn_conn conn)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    struct ArrowArrayStream stream;
    struct ArrowArray array = {0};
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    uint32_t rows = 0;
    if (!slab_statement(conn, &stmt) || cn_execute(stmt, &result, nullptr) != CN_OK) return false;
    if (cn_result_arrow_stream(result, &options, &stream, nullptr) != CN_OK) return false;
    if (stream.get_next(&stream, &array) != 0 || array.length != 1 ||
        !large_entry_is(array.children[0], 0, 1, x_block, 1))
        return false;
    struct ArrowArray waiting = {0};
    if (stream.get_next(&stream, &waiting) != EAGAIN || waiting.release != nullptr) return false;
    array.release(&array);
    if (stream.get_next(&stream, &array) != EINVAL || array.release != nullptr) return false;
    if (strstr(stream.get_last_error(&stream), "column 0, row 1") == nullptr) return false;
    if (cn_result_next(result, &batch, nullptr) != CN_OK || cn_batch_rows(batch, &rows) != CN_OK || rows != 2)
        return false;
    if (!cell_large_is(batch, 0, 0, CN_TYPE_STRING, SLAB_VALUE, text_block, TEXT_PERIOD) ||
        !small_cell_is(batch, 0, 1, CN_TYPE_STRING, x_block, 1))
        return false;
    if (cn_batch_release(batch) != CN_OK || cn_result_next(result, &batch, nullptr) != CN_EOF) return false;
    stream.release(&stream);
    return cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK;
}

/* Reads the whole value above a slab, in the given row of the held batch, through a value reader. */
static bool read_large_row(cn_batch batch, uint32_t row)
{
    cn_value_reader reader = {0};
    cn_value value = {0};
    cn_lob lob = {0};
    bool ok = cn_value_reader_open(batch, 0, row, &reader, nullptr) == CN_OK &&
              expect_event(reader, CN_VE_LARGE_SCALAR, &value) && value.type == CN_TYPE_STRING &&
              (value.flags & CN_VALUE_LARGE) != 0;
    ok = ok && cn_value_reader_lob(reader, &lob) == CN_OK && lob_is(lob, SLAB_VALUE, text_block, TEXT_PERIOD) &&
         cn_lob_close(lob) == CN_OK && expect_event(reader, CN_VE_END, &value);
    return cn_value_reader_close(reader) == CN_OK && ok;
}

/* At one batch of credit, the batch that holds the value above a slab stays held while its value reader reads the whole
 * value. */
static bool credit_batch(cn_conn conn)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch = {0};
    uint32_t rows = 0;
    bool found = false;
    uint32_t big_row = 0;
    if (!slab_statement(conn, &stmt) || cn_execute(stmt, &result, nullptr) != CN_OK) return false;
    while (!found && cn_result_next(result, &batch, nullptr) == CN_OK) {
        if (cn_batch_rows(batch, &rows) != CN_OK) return false;
        for (uint32_t row = 0; row < rows && !found; row++) {
            cn_value probe = {0};
            if (cn_batch_value(batch, 0, row, &probe) != CN_OK) return false;
            if ((probe.flags & CN_VALUE_LARGE) != 0) {
                found = true;
                big_row = row;
            }
        }
        if (!found && cn_batch_release(batch) != CN_OK) return false;
    }
    if (!found || !read_large_row(batch, big_row)) return false;
    if (cn_batch_release(batch) != CN_OK) return false;
    return drain_close(result) && cn_stmt_close(stmt) == CN_OK;
}

/* Row global of the two columns of an exported array: the big string, the big bytes or the small values. */
static bool mixed_entry_is(const struct ArrowArray *s, const struct ArrowArray *b, int64_t i, int64_t global)
{
    bool ok =
        global == 1 ? large_entry_is(s, i, BIG_STRING, text_block, TEXT_PERIOD) : large_entry_is(s, i, 1, x_block, 1);
    return ok && (global == 2 ? large_entry_is(b, i, BIG_BYTES, bytes_block, BYTES_PERIOD)
                              : large_entry_is(b, i, 2, pair_block, 2));
}

static bool mixed_row_is(cn_batch batch, uint32_t row, int64_t global)
{
    bool ok = global == 1 ? cell_large_is(batch, 0, row, CN_TYPE_STRING, BIG_STRING, text_block, TEXT_PERIOD)
                          : small_cell_is(batch, 0, row, CN_TYPE_STRING, x_block, 1);
    return ok && (global == 2 ? cell_large_is(batch, 1, row, CN_TYPE_BYTES, BIG_BYTES, bytes_block, BYTES_PERIOD)
                              : small_cell_is(batch, 1, row, CN_TYPE_BYTES, pair_block, 2));
}

struct counting_host {
    uint64_t live;
    uint64_t allocs;
    uint64_t frees;
    uint64_t calls;
    uint64_t refuse_call;
};

static void *counting_alloc(void *ctx, uint64_t bytes)
{
    struct counting_host *host = ctx;
    host->calls++;
    if (host->calls == host->refuse_call) return nullptr;
    void *out = malloc(bytes);
    if (out != nullptr) {
        host->live += bytes;
        host->allocs++;
    }
    return out;
}

static void counting_free(void *ctx, void *ptr, uint64_t bytes)
{
    struct counting_host *host = ctx;
    host->live -= bytes;
    host->frees++;
    free(ptr);
}

CN_TEST(s_api_value_over_limit)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    struct held s = {0};
    struct held l = {0};
    struct held p = {0};
    fill_blocks();
    scratch_path(path, sizeof path, "values_over_limit");
    CN_CHECK(open_file(path, 256ull << 20, &database, &conn));
    CN_CHECK(exec_text(conn, CHAIN_NODES) == CN_OK && exec_text(conn, CHAIN_INDEX) == CN_OK &&
             exec_text(conn, CHAIN_LINKS) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK);
    // A batch held past its statement keeps its share of the one-statement floor, so the next one needs room of its
    // own.
    const uint64_t limit = minimum_limit() / 4 * 5;
    CN_CHECK(limit != 0 && limit < STRING_BYTES && limit < PATH_STEPS * 40ull);
    CN_CHECK(open_file(path, limit, &database, &conn));
    // Each statement is closed before the next, while its batch is still held.
    CN_CHECK(run_first(conn, STRING_Q, &s) && cell_large_is(s.batch, 0, 0, CN_TYPE_STRING, STRING_BYTES, x_block, 1));
    CN_CHECK(cn_result_close(s.result) == CN_OK && cn_stmt_close(s.stmt) == CN_OK);
    CN_CHECK(run_first(conn, LIST_Q, &l) && list_is_range(l.batch, LIST_ITEMS));
    CN_CHECK(cn_result_close(l.result) == CN_OK && cn_stmt_close(l.stmt) == CN_OK);
    CN_CHECK(run_first(conn, PATH_Q, &p) && path_is(p.batch, PATH_STEPS));
    CN_CHECK(cn_result_close(p.result) == CN_OK && cn_stmt_close(p.stmt) == CN_OK);
    CN_CHECK(cell_large_is(s.batch, 0, 0, CN_TYPE_STRING, STRING_BYTES, x_block, 1));
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.result_bytes > 0);
    CN_CHECK(cn_batch_release(s.batch) == CN_OK && cn_batch_release(l.batch) == CN_OK);
    CN_CHECK(cn_batch_release(p.batch) == CN_OK);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.result_bytes == 0);
    CN_CHECK(close_at(path, database, conn));
}

/* A batch held after its result and statement are closed keeps only its own slabs. At 5/4 of the smallest limit the
 * next statement runs. At the smallest limit it runs or fails at once, and never waits on the host that holds the
 * batch. */
CN_TEST(u_api_engine_held_batch)
{
    static const char next[] = "RETURN range(1, 200000) AS l";
    const uint64_t minimum = minimum_limit();
    CN_CHECK(minimum != 0);
    for (uint32_t round = 0; round < 2; round++) {
        char path[CN_TEST_PATH];
        cn_db database;
        cn_conn conn;
        struct held s = {0};
        struct held l = {0};
        CN_CHECK(open_at("held_batch", round == 0 ? minimum / 4 * 5 : minimum, path, sizeof path, &database, &conn));
        CN_CHECK(run_first(conn, "RETURN reduce(s = 'x', i IN range(1, 20) | s + s) AS s", &s));
        CN_CHECK(cn_result_close(s.result) == CN_OK && cn_stmt_close(s.stmt) == CN_OK);
        cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, next, strlen(next), 0, &l.stmt, nullptr);
        if (status == CN_OK) status = cn_execute(l.stmt, &l.result, nullptr);
        if (status == CN_OK) status = cn_result_next(l.result, &l.batch, nullptr);
        CN_CHECK(round == 0 ? status == CN_OK && list_is_range(l.batch, 200000)
                            : status == CN_OK || status == CN_ERR_MEMORY_LIMIT);
        if (l.batch.v != 0) CN_CHECK(cn_batch_release(l.batch) == CN_OK);
        if (l.result.v != 0) CN_CHECK(cn_result_close(l.result) == CN_OK);
        if (l.stmt.v != 0) CN_CHECK(cn_stmt_close(l.stmt) == CN_OK);
        CN_CHECK(cell_large_is(s.batch, 0, 0, CN_TYPE_STRING, 1u << 20, x_block, 1));
        CN_CHECK(cn_batch_release(s.batch) == CN_OK && close_at(path, database, conn));
    }
}

/* At the smallest limit, a string and an RDF literal longer than an inline value bind through the value writer and read
 * back. */
CN_TEST(s_api_bind_at_min_limit)
{
    enum { LEN = 3000 };
    static uint8_t big[LEN];
    static const char text[] = "RETURN $p AS v, $l AS l";
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    memset(big, 'x', sizeof big);
    const uint64_t limit = minimum_limit();
    CN_CHECK(limit != 0 && open_at("bind_at_min_limit", limit, path, sizeof path, &database, &conn));
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    const cn_value value = {.type = CN_TYPE_STRING, .u.bytes = {big, LEN}};
    cn_value literal = {.type = CN_TYPE_RDF_TERM};
    literal.u.term.kind = CN_RDF_LITERAL;
    literal.u.term.lexical = big;
    literal.u.term.lexical_len = LEN;
    literal.u.term.datatype = (const uint8_t *)"http://example.org/t";
    literal.u.term.datatype_len = 20;
    CN_CHECK(cn_bind_value(stmt, "p", 1, &value) == CN_OK && cn_bind_value(stmt, "l", 1, &literal) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cell_large_is(batch, 0, 0, CN_TYPE_STRING, LEN, x_block, 1));
    cn_value cell = {0};
    cn_lob lob = {0};
    CN_CHECK(cn_batch_value(batch, 1, 0, &cell) == CN_OK && cell.type == CN_TYPE_RDF_TERM &&
             (cell.flags & CN_VALUE_LARGE) != 0);
    CN_CHECK(cn_lob_open(batch, 1, 0, &lob, nullptr) == CN_OK && lob_is(lob, LEN, x_block, 1));
    CN_CHECK(cn_lob_close(lob) == CN_OK);
    CN_CHECK(cn_batch_release(batch) == CN_OK && drain_close(result) && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(close_at(path, database, conn));
}

/* A list 1,000,000 deep, written and read back level by level at the smallest limit, under b_api_engine within
 * DEEP_MS. */
CN_TEST(s_api_deep_value)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_value_reader reader;
    cn_value value = {0};
    cn_value_event event = 0;
    static cn_error error;
    static const char text[] = "RETURN $p AS v";
    const uint64_t limit = minimum_limit();
    CN_CHECK(limit != 0 && open_at("deep_value", limit, path, sizeof path, &database, &conn));
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, nullptr) == CN_OK);
    cn_value_writer w = {0};
    CN_CHECK(cn_bind_value_begin(stmt, "p", 1, &w) == CN_OK);
    const uint64_t start = cn_test_ms();
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < DEEP_LEVELS && status == CN_OK; i++) status = cn_value_writer_begin(w, CN_VE_LIST_BEGIN);
    CN_CHECK(status == CN_OK);
    CN_CHECK(cn_value_writer_scalar(w, &(cn_value){.type = CN_TYPE_INT64, .u.i64 = 7}) == CN_OK);
    for (uint64_t i = 0; i < DEEP_LEVELS && status == CN_OK; i++) status = cn_value_writer_end(w);
    CN_CHECK(status == CN_OK && (!cn_test_timed() || cn_test_ms() - start < DEEP_MS));
    CN_CHECK(cn_execute(stmt, &result, &error) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_value_reader_open(batch, 0, 0, &reader, nullptr) == CN_OK);
    uint64_t begins = 0;
    uint64_t ends = 0;
    int64_t leaf = 0;
    for (;;) {
        CN_CHECK(cn_value_reader_next(reader, &event, &value, &error) == CN_OK);
        if (event == CN_VE_END) break;
        begins += event == CN_VE_LIST_BEGIN;
        ends += event == CN_VE_LIST_END;
        if (event == CN_VE_SCALAR) leaf = value.u.i64;
    }
    CN_CHECK(begins == DEEP_LEVELS && ends == DEEP_LEVELS && leaf == 7 &&
             (!cn_test_timed() || cn_test_ms() - start < DEEP_MS));
    CN_CHECK(cn_value_reader_close(reader) == CN_OK && cn_batch_release(batch) == CN_OK);
    CN_CHECK(drain_close(result) && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(u_api_engine_limit_returns)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    CN_CHECK(open_at("limit_returns", minimum_limit(), path, sizeof path, &database, &conn));
    CN_CHECK(maint_ended(database) && cn_memory_stats(database, &stats) == CN_OK);
    uint64_t base = stats.statement_bytes;
    for (uint32_t i = 0; i < 120; i++) {
        if (i < 20) {
            cn_status status = exec_text(conn, "RETURN range(1, 2000000) AS l");
            CN_CHECK(status == CN_OK || status == CN_ERR_MEMORY_LIMIT);
        } else {
            CN_CHECK(cn_begin(conn, 0, nullptr) == CN_OK);
            CN_CHECK(exec_text(conn, "CREATE (:P {i: 1})") == CN_OK);
            CN_CHECK(cn_rollback(conn) == CN_OK);
        }
        CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.statement_bytes == base && !stats.result_bytes);
    }
    CN_CHECK(exec_text(conn, "RETURN 1") == CN_OK);
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(s_api_large_map_key)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    struct held m = {0};
    fill_blocks();
    CN_CHECK(open_at("large_map_key", ERROR_LIMIT, path, sizeof path, &database, &conn));
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, READ_Q, strlen(READ_Q), 0, &m.stmt, nullptr) == CN_OK);
    CN_CHECK(bind_big_key(m.stmt));
    CN_CHECK(cn_execute(m.stmt, &m.result, nullptr) == CN_OK && cn_result_next(m.result, &m.batch, nullptr) == CN_OK);
    CN_CHECK(big_key_map_is(m.batch, 0));
    CN_CHECK(cn_result_close(m.result) == CN_OK && cn_stmt_close(m.stmt) == CN_OK);
    CN_CHECK(cn_batch_release(m.batch) == CN_OK);

    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_ERROR};
    struct ArrowArrayStream stream;
    struct ArrowArray array = {0};
    uint32_t rows = 0;
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, ROWS_Q, strlen(ROWS_Q), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(bind_big_key(stmt));
    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_arrow_stream(result, &options, &stream, nullptr) == CN_OK);
    CN_CHECK(stream.get_next(&stream, &array) == 0 && array.length == 1);
    array.release(&array);
    CN_CHECK(stream.get_next(&stream, &array) == EINVAL && array.release == nullptr);
    CN_CHECK(strstr(stream.get_last_error(&stream), "column 0, row 1") != nullptr);
    CN_CHECK(cn_result_next(result, &batch, nullptr) == CN_OK && cn_batch_rows(batch, &rows) == CN_OK && rows == 2);
    CN_CHECK(big_key_map_is(batch, 0) && small_map_is(batch, 1, 3));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_next(result, &batch, nullptr) == CN_EOF);
    stream.release(&stream);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(close_at(path, database, conn));
}

CN_TEST(s_api_arrow_credit)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    fill_blocks();
    CN_CHECK(open_at("arrow_credit", 256ull << 20, path, sizeof path, &database, &conn));
    CN_CHECK(credit_reference(conn));
    CN_CHECK(credit_error(conn));
    CN_CHECK(credit_batch(conn));
    CN_CHECK(close_at(path, database, conn));
}

/* HOST: 100 MiB string and 300 MiB bytes are in host blocks; all arrays are released once and an array past the stream
 * is included. A refused second allocation terminates the stream at its row. */
CN_TEST(s_api_arrow_host_alloc)
{
    char path[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    struct cn_memory_stats stats = {.struct_size = sizeof stats};
    struct counting_host host = {0};
    cn_arrow_allocator allocator = {.alloc = counting_alloc, .free = counting_free, .ctx = &host};
    cn_value small = {.type = CN_TYPE_BYTES, .u.bytes = {.ptr = pair_block, .len = 2}};
    cn_arrow_options options = {.struct_size = sizeof options, .large_values = CN_ARROW_HOST, .allocator = &allocator};
    struct ArrowArrayStream stream;
    // The default credit is two arrays: one is kept past the stream, and the next ones are read with the other.
    struct ArrowArray kept = {0};
    int64_t global = 0;
    fill_blocks();
    CN_CHECK(open_at("arrow_host_alloc", ERROR_LIMIT, path, sizeof path, &database, &conn));
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, MIXED_Q, strlen(MIXED_Q), 0, &stmt, nullptr) == CN_OK);
    CN_CHECK(bind_pattern(stmt, "s", CN_TYPE_STRING, BIG_STRING, text_block, TEXT_PERIOD));
    CN_CHECK(bind_pattern(stmt, "b", CN_TYPE_BYTES, BIG_BYTES, bytes_block, BYTES_PERIOD));
    CN_CHECK(cn_bind_value(stmt, "small", 5, &small) == CN_OK);

    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    uint32_t n = 0;
    global = 0;
    cn_status status;
    while ((status = cn_result_next(result, &batch, nullptr)) == CN_OK) {
        CN_CHECK(cn_batch_rows(batch, &n) == CN_OK);
        for (uint32_t r = 0; r < n; r++, global++) CN_CHECK(mixed_row_is(batch, r, global));
        CN_CHECK(cn_batch_release(batch) == CN_OK);
    }
    CN_CHECK(status == CN_EOF && global == 4);
    CN_CHECK(cn_result_close(result) == CN_OK);

    CN_CHECK(cn_execute(stmt, &result, nullptr) == CN_OK);
    CN_CHECK(cn_result_arrow_stream(result, &options, &stream, nullptr) == CN_OK);
    global = 0;
    for (;;) {
        struct ArrowArray array = {0};
        CN_CHECK(stream.get_next(&stream, &array) == 0);
        if (array.release == nullptr) break;
        const struct ArrowArray *s = array.children[0];
        const struct ArrowArray *b = array.children[1];
        bool big = false;
        for (int64_t i = 0; i < array.length; i++, global++) {
            big = big || global == 1 || global == 2;
            CN_CHECK(mixed_entry_is(s, b, i, global));
        }
        if (big && kept.release == nullptr)
            kept = array;
        else
            array.release(&array);
    }
    CN_CHECK(global == 4 && host.allocs >= 2);
    stream.release(&stream);
    CN_CHECK(cn_memory_stats(database, &stats) == CN_OK && stats.engine_peak <= ERROR_LIMIT);
    CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(kept.release != nullptr);
    kept.release(&kept);
    CN_CHECK(host.live == 0 && host.frees == host.allocs);

    cn_stmt refuse;
    cn_result refuse_result;
    struct ArrowArrayStream refuse_stream;
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, REFUSE_Q, strlen(REFUSE_Q), 0, &refuse, nullptr) == CN_OK);
    CN_CHECK(bind_pattern(refuse, "s", CN_TYPE_STRING, BIG_STRING, text_block, TEXT_PERIOD));
    host.calls = 0;
    host.refuse_call = 2;
    CN_CHECK(cn_execute(refuse, &refuse_result, nullptr) == CN_OK);
    CN_CHECK(cn_result_arrow_stream(refuse_result, &options, &refuse_stream, nullptr) == CN_OK);
    int rc = 0;
    for (;;) {
        struct ArrowArray array = {0};
        rc = refuse_stream.get_next(&refuse_stream, &array);
        if (rc != 0 || array.release == nullptr) break;
        array.release(&array);
    }
    CN_CHECK(rc == ENOMEM);
    // The refused row is a large one. It and the rows after it come back through cn_result_next.
    const char *row = strstr(refuse_stream.get_last_error(&refuse_stream), "row ");
    int64_t at = row != nullptr ? strtoll(row + 4, nullptr, 10) : -1;
    CN_CHECK(at > 0 && at < 6 && at % 2 == 1);
    while ((status = cn_result_next(refuse_result, &batch, nullptr)) == CN_OK) {
        CN_CHECK(cn_batch_rows(batch, &n) == CN_OK);
        for (uint32_t r = 0; r < n; r++, at++)
            if (at % 2 == 1) CN_CHECK(cell_large_is(batch, 0, r, CN_TYPE_STRING, BIG_STRING, text_block, TEXT_PERIOD));
        CN_CHECK(cn_batch_release(batch) == CN_OK);
    }
    CN_CHECK(status == CN_EOF && at == 6);
    refuse_stream.release(&refuse_stream);
    CN_CHECK(cn_result_close(refuse_result) == CN_OK && cn_stmt_close(refuse) == CN_OK);
    CN_CHECK(host.live == 0 && host.frees == host.allocs);
    CN_CHECK(close_at(path, database, conn));
}
