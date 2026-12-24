/* Parquet reader: the accepted types at each codec, page version, and encoding, as read by pyarrow,
 * the peak of slab used in a zstd file, the VARIANT columns decoded and raw, features refused, and the
 * broken files. */
#include "io_read.h"
#include "io_test.h"
#include "io_thrift.h"
#include "os.h"
#include "wide_check.h"

enum : uint32_t { FILE_MAX = 1u << 20, LINE_MAX = 4096, SOURCE_ORDINAL = 3 };
static uint8_t g_file[FILE_MAX];
static uint8_t g_expect[FILE_MAX];
static uint8_t g_lob[65536];

struct memory_source {
    const uint8_t *bytes;
    uint64_t len;
    const struct io_test *test;
    uint32_t base;
    uint32_t peak;
    uint64_t read_bytes;
};

static cn_status memory_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct memory_source *src = ctx;
    uint32_t slabs = tmp_test_slabs(&src->test->base) - src->base;
    if (slabs > src->peak) src->peak = slabs;
    *n = 0;
    if (off >= src->len) return CN_EOF;
    uint32_t give = cap < 5000 ? cap : 5000;
    *n = src->len - off < give ? (uint32_t)(src->len - off) : give;
    memcpy(dst, src->bytes + off, *n);
    src->read_bytes += *n;
    return CN_OK;
}

static cn_status memory_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct memory_source *)ctx)->len;
    return CN_OK;
}

struct fixture {
    struct io_test *test;
    struct exec_ctx ctx;
    mem_slab batch;
};

static uint64_t read_u64(const uint8_t *bytes, uint32_t n)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < n; i++) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

static void put(char *line, size_t *len, const char *text)
{
    size_t n = strlen(text);
    if (*len + n < LINE_MAX) memcpy(line + *len, text, n + 1);
    *len += n;
}

static void put_hex(char *line, size_t *len, const uint8_t *bytes, uint64_t n)
{
    char pair[3];
    for (uint64_t i = 0; i < n; i++) {
        snprintf(pair, sizeof(pair), "%02x", bytes[i]);
        put(line, len, pair);
    }
}

/* The FNV-1a hash and the length of a large value, over the content of a string or bytes, and over the encoding after
 * the tag for any other value. The hash is 0 on a read error. */
static uint64_t lob_hash(struct fixture *fix, const val_ref *value, uint64_t *len)
{
    lob_loc loc;
    memcpy(&loc, value->u.raw, sizeof(loc));
    uint64_t hash = 0xCBF29CE484222325ull;
    uint32_t got = 0;
    *len = 0;
    if (loc.lob.inner_tag == FMT_TAG_STRING || loc.lob.inner_tag == FMT_TAG_BYTES) {
        struct val_reader reader;
        if (val_reader_open(&reader, value, &fix->ctx.run) != CN_OK) return 0;
        cn_status status = CN_OK;
        while ((status = val_reader_read(&reader, g_lob, sizeof(g_lob), &got)) == CN_OK && got > 0) {
            for (uint32_t i = 0; i < got; i++) hash = (hash ^ g_lob[i]) * 0x100000001B3ull;
            *len += got;
        }
        return status == CN_EOF ? hash : 0;
    }
    for (uint64_t off = 0; off < loc.lob.len; off += got) {
        uint64_t want = loc.lob.len - off < sizeof(g_lob) ? loc.lob.len - off : sizeof(g_lob);
        if (lob_read(fix->ctx.run.pool, nullptr, &loc, off, g_lob, (uint32_t)want, &got) != CN_OK || got != want)
            return 0;
        for (uint32_t i = 0; i < got; i++) hash = (hash ^ g_lob[i]) * 0x100000001B3ull;
    }
    *len = loc.lob.len;
    return hash;
}

/* One cell as gen_vectors.py renders pyarrow's value. */
static void render(struct fixture *fix, const val_ref *value, char *line, size_t *len)
{
    char text[64];
    const uint8_t *raw = value->u.raw;
    switch (value->tag) {
    case FMT_TAG_NULL: put(line, len, "-"); return;
    case FMT_TAG_TRUE: put(line, len, "t"); return;
    case FMT_TAG_FALSE: put(line, len, "f"); return;
    case FMT_TAG_INTEGER: snprintf(text, sizeof(text), "%lld", (long long)value->u.i); break;
    case FMT_TAG_FLOAT: {
        uint64_t bits = 0;
        memcpy(&bits, &value->u.f, sizeof(bits));
        snprintf(text, sizeof(text), "f%016llx", (unsigned long long)bits);
        break;
    }
    case FMT_TAG_STRING:
        put(line, len, "s");
        if (*len + value->u.s.len < LINE_MAX) {
            memcpy(line + *len, value->u.s.ptr, value->u.s.len);
            line[*len + value->u.s.len] = '\0';
        }
        *len += value->u.s.len;
        return;
    case FMT_TAG_BYTES:
        put(line, len, "b");
        put_hex(line, len, value->u.s.ptr, value->u.s.len);
        return;
    case FMT_TAG_UUID:
        put(line, len, "u");
        put_hex(line, len, raw, 16);
        return;
    case FMT_TAG_DATE: snprintf(text, sizeof(text), "d%lld", (long long)read_u64(raw, 8)); break;
    case FMT_TAG_LOCAL_TIME: snprintf(text, sizeof(text), "t%lld", (long long)read_u64(raw, 8)); break;
    case FMT_TAG_TIME: snprintf(text, sizeof(text), "T%lld", (long long)read_u64(raw, 8)); break;
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
        snprintf(text, sizeof(text), "%c%lld.%u", value->tag == FMT_TAG_DATETIME ? 'Z' : 'L',
                 (long long)read_u64(raw, 8), (unsigned)read_u64(raw + 8, 4));
        break;
    case FMT_TAG_DECIMAL: {
        const uint8_t *body = value->u.s.ptr;
        uint64_t count = 0;
        uint32_t where = 9;
        for (uint32_t shift = 0;; shift += 7) {
            count |= (uint64_t)(body[where] & 0x7F) << shift;
            if ((body[where++] & 0x80) == 0) break;
        }
        snprintf(text, sizeof(text), "D%c%lld:", body[0] != 0 ? '-' : '+', (long long)read_u64(body + 1, 8));
        put(line, len, text);
        for (uint64_t i = 0; i < count; i++) {
            snprintf(text, sizeof(text), i + 1 < count ? "%u," : "%u", (unsigned)read_u64(body + where + 4 * i, 4));
            put(line, len, text);
        }
        return;
    }
    case FMT_TAG_LOB_REF: {
        uint64_t size = 0;
        uint64_t hash = lob_hash(fix, value, &size);
        snprintf(text, sizeof(text), "x%llu:%016llx", (unsigned long long)size, (unsigned long long)hash);
        break;
    }
    default: snprintf(text, sizeof(text), "?%u", value->tag);
    }
    put(line, len, text);
}

/* name's whole read compared to pq.expect for each row. */
static bool read_parquet(struct fixture *fix, const char *name, uint32_t *peak)
{
    uint32_t expect_len = io_test_file("pq.expect", g_expect, FILE_MAX);
    uint32_t len = io_test_file(name, g_file, FILE_MAX);
    if (len == UINT32_MAX || expect_len == UINT32_MAX) return false;
    struct memory_source memory = {
        .bytes = g_file, .len = len, .test = fix->test, .base = tmp_test_slabs(&fix->test->base)};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct io_reader reader;
    static char line[LINE_MAX];
    uint64_t where = 0;
    uint64_t rows = 0;
    bool same = true;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && same) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows && same; row++, rows++) {
            size_t n = 0;
            line[0] = '\0';
            val_ref sequence;
            exec_cell_get(batch, 0, row, &sequence);
            same = sequence.u.i == (int64_t)rows + 1;
            for (uint32_t col = 1; col < batch->n_cols; col++) {
                val_ref value;
                exec_cell_get(batch, col, row, &value);
                if (col > 1) put(line, &n, "|");
                render(fix, &value, line, &n);
            }
            const uint8_t *end = memchr(g_expect + where, '\n', expect_len - where);
            uint64_t want = end == nullptr ? 0 : (uint64_t)(end - (g_expect + where));
            if (end == nullptr || want != n || memcmp(line, g_expect + where, n) != 0) {
                size_t from = 0;
                while (from < n && from < want && (uint8_t)line[from] == g_expect[where + from]) from++;
                from = from > 40 ? from - 40 : 0;
                printf("  %s row %llu at %zu:\n  got  %.160s\n  want %.160s\n", name, (unsigned long long)rows, from,
                       line + from, (const char *)g_expect + where + from);
                same = false;
            }
            where += want + 1;
        }
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  %s: status %d %s\n", name, status, fix->test->base.error.message);
    *peak = memory.peak;
    return same && status == CN_EOF && where == expect_len;
}

/* pq_uuid.parquet: the UUID logical type, which pyarrow does not write, gives two UUID values. */
static bool read_uuid(struct fixture *fix)
{
    uint32_t len = io_test_file("pq_uuid.parquet", g_file, FILE_MAX);
    if (len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct io_reader reader;
    uint32_t rows = 0;
    bool same = true;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            val_ref value;
            exec_cell_get(batch, 1, row, &value);
            uint8_t want[16];
            for (uint32_t i = 0; i < 16; i++) want[i] = (uint8_t)(rows == 0 ? i : 255 - i);
            same &= value.tag == FMT_TAG_UUID && memcmp(value.u.raw, want, 16) == 0;
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    return same && status == CN_EOF && rows == 2;
}

/* The one column of name, rendered as render does, line for line against the file expect. */
static bool read_lines(struct fixture *fix, const char *name, const char *expect)
{
    uint32_t expect_len = io_test_file(expect, g_expect, FILE_MAX);
    uint32_t len = io_test_file(name, g_file, FILE_MAX);
    if (len == UINT32_MAX || expect_len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct io_reader reader;
    static char line[LINE_MAX];
    uint64_t where = 0;
    bool same = true;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++) {
            size_t n = 0;
            val_ref value;
            exec_cell_get(batch, 1, row, &value);
            render(fix, &value, line, &n);
            const uint8_t *end = where < expect_len ? memchr(g_expect + where, '\n', expect_len - where) : nullptr;
            uint64_t want = end == nullptr ? 0 : (uint64_t)(end - (g_expect + where));
            if (end == nullptr || want != n || memcmp(line, g_expect + where, n) != 0) {
                printf("  %s: got %.120s\n", name, line);
                same = false;
            }
            where += want + 1;
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  %s: status %d %s\n", name, status, fix->test->base.error.message);
    return same && status == CN_EOF && where == expect_len;
}

static void fixture_open(struct fixture *fix, struct io_test *test)
{
    *fix = (struct fixture){.test = test, .ctx = {.run = test->base.ctx}};
    CN_ASSERT(exec_lobs_open(&fix->ctx.lobs, &fix->ctx.run) == CN_OK);
    CN_ASSERT(mem_slab_get(test->base.ctx.runtime, test->base.ctx.account, &fix->batch) == CN_OK);
}

static void fixture_close(struct fixture *fix)
{
    mem_slab_put(fix->test->base.ctx.runtime, fix->test->base.ctx.account, fix->batch);
    exec_lobs_close(fix->ctx.lobs);
}

static void read_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    static const char *const files[] = {"pq_none.parquet", "pq_snappy.parquet", "pq_gzip.parquet", "pq_zstd.parquet",
                                        "pq_lz4.parquet",  "pq_enc1.parquet",   "pq_enc2.parquet"};
    for (uint32_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        uint32_t peak = 0;
        CN_CHECK(read_parquet(&fix, files[i], &peak));
        // With the batch that the caller holds, the reader stays within 6 slabs.
        if (peak + 1 > 6) printf("  %s: %u slabs above the batch\n", files[i], peak);
        CN_CHECK(peak + 1 <= 6);
    }
    CN_CHECK(read_uuid(&fix));
    // GEOMETRY and a logical type newer than the reader are read as their bytes. INT96 keeps its nanoseconds before
    // 1677. TIMESTAMP(MILLIS) is read at both ends of int64.
    CN_CHECK(read_lines(&fix, "pq_geometry.parquet", "pq_geometry.expect"));
    CN_CHECK(read_lines(&fix, "pq_logical_new.parquet", "pq_logical_new.expect"));
    CN_CHECK(read_lines(&fix, "pq_int96.parquet", "pq_int96.expect"));
    CN_CHECK(read_lines(&fix, "pq_ts_edge.parquet", "pq_ts_edge.expect"));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_read)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, read_body, &test));
    io_test_stop(&test);
}

/* Whether the one INT32 column of name equals the values that the generator wrote. */
static bool read_lz4(struct fixture *fix, const char *name)
{
    static const int64_t want[] = {513, 2048, 3, 4, 5, 6, 7, 8, 9, 10};
    uint32_t len = io_test_file(name, g_file, FILE_MAX);
    if (len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct io_reader reader;
    uint32_t rows = 0;
    bool same = true;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            val_ref value;
            exec_cell_get(batch, 1, row, &value);
            same &= rows < sizeof(want) / sizeof(want[0]) && value.u.i == want[rows];
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  %s: status %d %s\n", name, status, fix->test->base.error.message);
    return same && status == CN_EOF && rows == sizeof(want) / sizeof(want[0]);
}

static void lz4_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    // Raw LZ4 whose first 8 bytes read as a Hadoop header: the frames do not cover the page, so it is raw.
    CN_CHECK(read_lz4(&fix, "pq_lz4_ambiguous.parquet"));
    CN_CHECK(read_lz4(&fix, "pq_lz4_hadoop.parquet"));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_lz4_frames)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, lz4_body, &test));
    io_test_stop(&test);
}

/* Reads bytes to the end and checks that want is the status that stopped it and that the message holds part. */
static bool refused(struct fixture *fix, const struct io_schema *declared, const uint8_t *bytes, uint64_t len,
                    bool seekable, cn_status want, const char *part)
{
    struct memory_source memory = {.bytes = bytes, .len = len, .test = fix->test};
    struct io_source src = {.read_at = seekable ? memory_read_at : nullptr,
                            .size = seekable ? memory_size : nullptr,
                            .ctx = &memory,
                            .ordinal = SOURCE_ORDINAL};
    struct io_options options = {.schema = declared};
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status == CN_OK) exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    bool named = strstr(fix->test->base.error.message, part) != nullptr;
    if (status != want || !named) printf("  got %d \"%s\"\n", status, fix->test->base.error.message);
    return status == want && named;
}

static void refuse_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    uint32_t len = io_test_file("pq_brotli.parquet", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_UNSUPPORTED, "BROTLI"));
    len = io_test_file("pq_file_path.parquet", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_UNSUPPORTED, "file_path"));
    len = io_test_file("pq_zstd.parquet", g_file, FILE_MAX);
    CN_ASSERT(len < FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, false, CN_ERR_ARGUMENT, "seekable"));
    uint8_t length[4];
    memcpy(length, g_file + len - 8, 4);
    memset(g_file + len - 8, 0xff, 4);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "footer length"));
    memcpy(g_file + len - 8, length, 4);
    g_file[0] ^= 1;
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "not a Parquet file"));
    g_file[0] ^= 1;
    // A cut file has no footer magic, and a damaged page body fails its checksum.
    CN_CHECK(refused(&fix, nullptr, g_file, len - 1, true, CN_ERR_IMPORT_CORRUPT, "not a Parquet file"));
    g_file[len / 3 % FILE_MAX] ^= 0x55;
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "byte"));
    memcpy(g_file + len - 4, (const uint8_t[]){0x50, 0x41, 0x52, 0x45}, 4); // PARE
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_UNSUPPORTED, "encrypted"));
    len = io_test_file("pq_two_schemas.parquet", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "repeats a field"));
    len = io_test_file("pq_decimal_scale.parquet", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "DECIMAL precision or scale"));
    // A TIME(MICROS) value that wraps once scaled to nanoseconds.
    len = io_test_file("pq_time_wrap.parquet", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "time outside the day"));
    len = io_test_file("pq_int96_bad.parquet", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "INT96 time outside the day"));
    static const uint8_t text[] = "a,b\n1,2\n3,4\n";
    CN_CHECK(refused(&fix, nullptr, text, sizeof(text) - 1, true, CN_ERR_IMPORT_CORRUPT, "not a Parquet file"));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_refuse)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, refuse_body, &test));
    io_test_stop(&test);
}

struct hex_sink {
    struct val_sink sink;
    char *line;
    size_t *len;
};

static cn_status hex_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct hex_sink *hex = (struct hex_sink *)sink;
    put_hex(hex->line, hex->len, bytes, n);
    return CN_OK;
}

/* A VARIANT cell as gen_variant.py renders it: its encoding in hex or, for a large value, its inner tag, length and
 * hash. */
static void render_variant(struct fixture *fix, const val_ref *value, char *line, size_t *len)
{
    char text[64];
    if (value->tag == FMT_TAG_NULL) {
        put(line, len, "-");
        return;
    }
    if (value->tag != FMT_TAG_LOB_REF) {
        struct hex_sink hex = {{hex_write}, line, len};
        put(line, len, "h");
        if (val_encode(value, &hex.sink) != CN_OK) put(line, len, "?");
        return;
    }
    lob_loc loc;
    memcpy(&loc, value->u.raw, sizeof(loc));
    uint64_t size = 0;
    uint64_t hash = lob_hash(fix, value, &size);
    snprintf(text, sizeof(text), "L%u:%llu:%016llx", loc.lob.inner_tag, (unsigned long long)size,
             (unsigned long long)hash);
    put(line, len, text);
}

static cn_status raw_column(void *ctx, uint64_t index, struct io_column *out)
{
    (void)ctx;
    *out = (struct io_column){.tag = index == 0 ? FMT_TAG_INTEGER : FMT_TAG_BYTES};
    return CN_OK;
}

static cn_status bytes_column(void *ctx, uint64_t index, struct io_column *out)
{
    (void)ctx;
    (void)index;
    *out = (struct io_column){.tag = FMT_TAG_BYTES};
    return CN_OK;
}

/* Every column declared as bytes. */
static const struct io_schema g_all_bytes = {.n_columns = 64, .column = bytes_column};

/* The VARIANT column v of name, row by row against expect. With raw it is declared as bytes. */
static bool read_variant(struct fixture *fix, const char *name, const char *expect, bool raw)
{
    uint32_t expect_len = io_test_file(expect, g_expect, FILE_MAX);
    uint32_t len = io_test_file(name, g_file, FILE_MAX);
    if (len == UINT32_MAX || expect_len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_schema declared = {.n_columns = 2, .column = raw_column};
    struct io_options options = {.schema = raw ? &declared : nullptr};
    struct io_reader reader;
    static char line[LINE_MAX];
    uint64_t where = 0;
    uint64_t rows = 0;
    bool same = true;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && same && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows && same; row++, rows++) {
            size_t n = 0;
            line[0] = '\0';
            val_ref value;
            exec_cell_get(batch, 2, row, &value);
            render_variant(fix, &value, line, &n);
            const uint8_t *end = memchr(g_expect + where, '\n', expect_len - where);
            uint64_t want = end == nullptr ? 0 : (uint64_t)(end - (g_expect + where));
            if (end == nullptr || want != n || memcmp(line, g_expect + where, n) != 0) {
                printf("  %s row %llu:\n  got  %.200s\n  want %.200s\n", name, (unsigned long long)rows, line,
                       (const char *)g_expect + where);
                same = false;
            }
            where += want + 1;
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  %s: status %d %s\n", name, status, fix->test->base.error.message);
    return same && status == CN_EOF && where == expect_len;
}

static void variant_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    CN_CHECK(read_variant(&fix, "pq_variant.parquet", "pq_variant.expect", false));
    CN_CHECK(read_variant(&fix, "pq_variant_swapped.parquet", "pq_variant.expect", false));
    CN_CHECK(read_variant(&fix, "pq_variant.parquet", "pq_variant_raw.expect", true));
    // A later metadata version or primitive type is a feature we lack; the rest are broken values.
    static const char *const bad[][2] = {
        {"pq_variant_bad_dupkey.parquet", "repeat or are out of order"},
        {"pq_variant_bad_order.parquet", "repeat or are out of order"},
        {"pq_variant_bad_utf8.parquet", "not UTF-8"},
        {"pq_variant_bad_shared.parquet", "share bytes"},
        {"pq_variant_bad_version.parquet", "version other than 1"},
        {"pq_variant_bad_type.parquet", "primitive type above 20"},
        {"pq_variant_bad_trailing.parquet", "bytes after its element"},
        {"pq_variant_bad_time.parquet", "time outside a day"},
        {"pq_variant_bad_offset.parquet", "ends inside an element"},
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint32_t len = io_test_file(bad[i][0], g_file, FILE_MAX);
        CN_ASSERT(len < FILE_MAX);
        bool later = strstr(bad[i][0], "version") != nullptr || strstr(bad[i][0], "type") != nullptr;
        cn_status want = later ? CN_ERR_UNSUPPORTED : CN_ERR_IMPORT_CORRUPT;
        bool ok = refused(&fix, nullptr, g_file, len, true, want, bad[i][1]);
        if (!ok) printf("  in %s\n", bad[i][0]);
        CN_CHECK(ok);
    }
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_variant)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, variant_body, &test));
    io_test_stop(&test);
}

/* name's columns after the sequence, rendered as render_variant does and joined by |, against expect; with
 * declared, as it declares them. *read_bytes counts the bytes read from the source. */
static bool read_nested(struct fixture *fix, const char *name, const char *expect, const struct io_schema *declared,
                        uint64_t *rows, uint64_t *read_bytes)
{
    uint32_t expect_len = expect == nullptr ? 0 : io_test_file(expect, g_expect, FILE_MAX);
    uint32_t len = io_test_file(name, g_file, FILE_MAX);
    if (len == UINT32_MAX || expect_len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {.schema = declared};
    struct io_reader reader;
    static char line[LINE_MAX];
    uint64_t where = 0;
    bool same = true;
    *rows = 0;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && same) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows && same && expect != nullptr; row++) {
            size_t n = 0;
            line[0] = '\0';
            for (uint32_t col = 1; col < batch->n_cols; col++) {
                val_ref value;
                exec_cell_get(batch, col, row, &value);
                if (col > 1) put(line, &n, "|");
                render_variant(fix, &value, line, &n);
            }
            const uint8_t *stop = memchr(g_expect + where, '\n', expect_len - where);
            uint64_t want = stop == nullptr ? 0 : (uint64_t)(stop - (g_expect + where));
            if (stop == nullptr || want != n || memcmp(line, g_expect + where, n) != 0) {
                size_t from = 0;
                while (from < n && from < want && (uint8_t)line[from] == g_expect[where + from]) from++;
                from = from > 40 ? from - 40 : 0;
                printf("  %s row %llu at %zu:\n  got  %.200s\n  want %.200s\n", name, (unsigned long long)(*rows + row),
                       from, line + from, (const char *)g_expect + where + from);
                same = false;
            }
            where += want + 1;
        }
        *rows += batch->rows;
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    *read_bytes = memory.read_bytes;
    if (status != CN_EOF) printf("  %s: status %d %s\n", name, status, fix->test->base.error.message);
    return same && status == CN_EOF && where == expect_len;
}

static void nested_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    // Read raw, a shredded file gives binaries which, unshredded in its plain file, read as the shredded file does.
    static const struct {
        const char *name;
        const char *expect;
        bool raw;
    } good[] = {
        {"pq_nested.parquet", "pq_nested.expect", false},
        {"pq_nested_v2.parquet", "pq_nested.expect", false},
        {"pq_nested_legacy.parquet", "pq_nested_legacy.expect", false},
        {"pq_nested_deep.parquet", "pq_nested_deep.expect", false},
        {"pq_nested_mapsort.parquet", "pq_nested_mapsort.expect", false},
        {"pq_nested_very_deep.parquet", "pq_nested_very_deep.expect", false},
        {"pq_variant_shred.parquet", "pq_variant_shred.expect", false},
        {"pq_variant_shred.parquet", "pq_variant_shred_raw.expect", true},
        {"pq_variant_shred_plain.parquet", "pq_variant_shred.expect", false},
        {"pq_variant_typed.parquet", "pq_variant_typed.expect", false},
        {"pq_variant_typed.parquet", "pq_variant_typed_raw.expect", true},
        {"pq_variant_typed_plain.parquet", "pq_variant_typed.expect", false},
    };
    for (uint32_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        uint64_t rows = 0, read_bytes = 0;
        CN_CHECK(
            read_nested(&fix, good[i].name, good[i].expect, good[i].raw ? &g_all_bytes : nullptr, &rows, &read_bytes));
    }
    static const char *const bad[][2] = {
        {"pq_nested_bad_field.parquet", "struct repeats a field name"},
        {"pq_nested_bad_dupkey.parquet", "2:1: Parquet MAP repeats a key"},
        {"pq_nested_bad_disagree.parquet", "2:1: Parquet nested leaves disagree"},
        {"pq_nested_bad_rep.parquet", "repetition level without its list"},
        {"pq_variant_bad_both.parquet", "1:1: Parquet VARIANT value set beside a typed_value that is not an object"},
        {"pq_variant_bad_dup.parquet", "1:1: Parquet VARIANT value repeats a shredded field"},
        {"pq_variant_bad_unsorted.parquet", "1:1: Parquet VARIANT value repeats a shredded field"},
        {"pq_variant_bad_name.parquet", "1:1: Parquet VARIANT metadata lacks a shredded field name"},
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint32_t len = io_test_file(bad[i][0], g_file, FILE_MAX);
        CN_ASSERT(len < FILE_MAX);
        const struct io_schema *declared = strstr(bad[i][0], "_name") != nullptr ? &g_all_bytes : nullptr;
        bool ok = refused(&fix, declared, g_file, len, true, CN_ERR_IMPORT_CORRUPT, bad[i][1]);
        if (!ok) printf("  in %s\n", bad[i][0]);
        CN_CHECK(ok);
    }
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_nested)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, nested_body, &test));
    io_test_stop(&test);
}

/* The reader's window, the cells stream, the sorter's 4 slabs, the nested stream and a cache slab, whatever the leaves.
 */
enum : uint32_t { NESTED_SMALL_SLABS = 9, NESTED_READ_FACTOR = 4 };

static void wide_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    uint64_t rows = 0, nested = 0, flat = 0;
    CN_CHECK(read_nested(&fix, "pq_nested_wide.parquet", "pq_nested_wide.expect", nullptr, &rows, &nested));
    CN_CHECK(rows == 48);
    CN_CHECK(read_nested(&fix, "pq_flat_equal.parquet", nullptr, nullptr, &rows, &flat));
    printf("  1,000 leaves nested %llu bytes read, 1 leaf flat of equal bytes %llu\n", (unsigned long long)nested,
           (unsigned long long)flat);
    // Sorting and assembling read the file about three times, never once per value.
    CN_CHECK(nested <= NESTED_READ_FACTOR * flat);
    // The same file read under a small grant: memory does not grow with the leaves.
    mem_account small = 0;
    CN_ASSERT(mem_account_open(test->base.ctx.runtime, NESTED_SMALL_SLABS, NESTED_SMALL_SLABS, &small) == CN_OK);
    fix.ctx.run.account = small;
    CN_CHECK(read_nested(&fix, "pq_nested_wide.parquet", "pq_nested_wide.expect", nullptr, &rows, &nested));
    CN_CHECK(rows == 48);
    fix.ctx.run.account = test->base.ctx.account;
    mem_account_close(test->base.ctx.runtime, small);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_nested_wide)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, wide_body, &test));
    io_test_stop(&test);
}

static uint8_t g_flat[4u << 20];

struct flat_case {
    const char *name;
    struct wide_shape shape;
};

static const struct flat_case flat_cases[] = {
    {"pq_flat_2.parquet", {2, false}},
    {"pq_flat_wide.parquet", {2000, false}},
    {"pq_flat_10k.parquet", {10000, true}},
};

/* 5 slabs: the window, the codec, the dictionary and the cells. The batch is the caller's sixth. */
enum : uint32_t { FLAT_MIN_SLABS = 5, FLAT_ROWS = 10 };

static bool read_flat(struct fixture *fix, struct flat_case flat)
{
    uint32_t len = io_test_file(flat.name, g_flat, sizeof(g_flat));
    if (len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_flat, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    mem_account small = 0;
    if (mem_account_open(fix->test->base.ctx.runtime, FLAT_MIN_SLABS, FLAT_MIN_SLABS, &small) != CN_OK) return false;
    fix->ctx.run.account = small;
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    uint64_t seen = 0;
    bool same = true;
    while (same && status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        same = wide_batch_is(&fix->ctx, fix->batch.ptr, &seen, 1, flat.shape);
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    struct io_schema schema;
    bool counted =
        status == CN_EOF && io_reader_schema(&reader, &schema) == CN_OK && schema.n_columns == flat.shape.cols;
    bool no_sorter = ((const struct io_reader_state *)reader.state)->u.parquet.sorts_opened == 0;
    io_reader_close(&reader);
    fix->ctx.run.account = fix->test->base.ctx.account;
    mem_account_close(fix->test->base.ctx.runtime, small);
    if (status != CN_EOF) printf("  %s: status %d %s\n", flat.name, status, fix->test->base.error.message);
    return same && counted && no_sorter && seen == FLAT_ROWS;
}

static bool sorter_counted(struct fixture *fix)
{
    uint32_t len = io_test_file("pq_nested.parquet", g_file, FILE_MAX);
    if (len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status == CN_OK) exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    bool sorted = ((const struct io_reader_state *)reader.state)->u.parquet.sorts_opened > 0;
    io_reader_close(&reader);
    return status == CN_EOF && sorted;
}

enum : uint32_t { CALL_SUBMIT = 3 }; /* OS_CALL_SUBMIT */

/* A dictionary looked up out of order is read from temp a slab at a time, not once per value: 40,000 values, the sum
 * of both halves, with far fewer temp reads than values. */
static bool dict_shuffled(struct fixture *fix)
{
    uint32_t len = io_test_file("pq_dict_shuffled.parquet", g_file, FILE_MAX);
    if (len == UINT32_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct os_counters before, after;
    os_counters_read(&before);
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    uint64_t rows = 0;
    int64_t sum = 0;
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            val_ref value;
            exec_cell_get(batch, 1, row, &value);
            sum += value.tag == FMT_TAG_INTEGER ? value.u.i : 0;
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    os_counters_read(&after);
    const uint64_t submits = after.calls[CALL_SUBMIT] - before.calls[CALL_SUBMIT];
    if (status != CN_EOF || rows != 40000 || sum != 2 * 7919ll * (19999ll * 20000 / 2) || submits >= 6000)
        printf("  dictionary: status %d, %llu rows, sum %lld, %llu submits\n", status, (unsigned long long)rows,
               (long long)sum, (unsigned long long)submits);
    return status == CN_EOF && rows == 40000 && sum == 2 * 7919ll * (19999ll * 20000 / 2) && submits < 6000;
}

static void flat_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    fixture_open(&fix, test);
    for (uint32_t i = 0; i < sizeof(flat_cases) / sizeof(flat_cases[0]); i++) CN_CHECK(read_flat(&fix, flat_cases[i]));
    CN_CHECK(sorter_counted(&fix));
    CN_CHECK(dict_shuffled(&fix));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_flat_zip)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, flat_body, &test));
    io_test_stop(&test);
}

/* A column of one page that a test writes byte for byte, and the file of one row group around its columns. */
struct hand_leaf {
    int32_t physical, encoding, codec;
    bool v2, required;
    int32_t def_len; /* v2: the bytes of body before the values */
    int32_t extra;   /* bytes of body that the uncompressed size does not count */
    cn_slice body;
};

static uint32_t g_hand_len;

static cn_status hand_write(void *, const uint8_t *src, uint32_t n)
{
    CN_ASSERT(n <= FILE_MAX - g_hand_len);
    memcpy(g_file + g_hand_len, src, n);
    g_hand_len += n;
    return CN_OK;
}

static void hand_i32(struct io_thrift_writer *w, int16_t id, int32_t value)
{
    CN_ASSERT(io_thrift_write_field(w, id, IO_THRIFT_I32) == CN_OK && io_thrift_write_i32(w, value) == CN_OK);
}

static void hand_i64(struct io_thrift_writer *w, int16_t id, int64_t value)
{
    CN_ASSERT(io_thrift_write_field(w, id, IO_THRIFT_I64) == CN_OK && io_thrift_write_i64(w, value) == CN_OK);
}

static void hand_name(struct io_thrift_writer *w, int16_t id, const char *name)
{
    CN_ASSERT(io_thrift_write_field(w, id, IO_THRIFT_BINARY) == CN_OK);
    CN_ASSERT(io_thrift_write_binary(w, (cn_slice){(const uint8_t *)name, strlen(name)}) == CN_OK);
}

/* The struct of field id, or the next of a list when id is 0. */
static void hand_open(struct io_thrift_writer *w, int16_t id)
{
    CN_ASSERT(id == 0 || io_thrift_write_field(w, id, IO_THRIFT_STRUCT) == CN_OK);
    CN_ASSERT(io_thrift_write_struct_begin(w) == CN_OK);
}

static void hand_close(struct io_thrift_writer *w)
{
    CN_ASSERT(io_thrift_write_struct_end(w) == CN_OK);
}

static void hand_list(struct io_thrift_writer *w, int16_t id, uint32_t count)
{
    CN_ASSERT(io_thrift_write_field(w, id, IO_THRIFT_LIST) == CN_OK);
    CN_ASSERT(io_thrift_write_list(w, IO_THRIFT_STRUCT, count) == CN_OK);
}

/* Into g_file; with variant, the leaves are the metadata and the value of one VARIANT column. No rows, no pages: the
 * chunks then have the zero offsets and sizes that pyarrow writes for an empty table. */
static uint32_t hand_file(const struct hand_leaf *leaves, uint32_t n, int32_t rows, bool variant)
{
    struct io_sink sink = {.write = hand_write};
    struct io_thrift_writer w;
    int64_t at[2] = {0}, size[2] = {0};
    CN_ASSERT(n <= 2);
    g_hand_len = 0;
    (void)hand_write(nullptr, (const uint8_t *)"PAR1", 4);
    for (uint32_t i = 0; i < n && rows > 0; i++) {
        const struct hand_leaf *leaf = &leaves[i];
        at[i] = g_hand_len;
        io_thrift_writer_init(&w, &sink);
        hand_open(&w, 0);
        hand_i32(&w, 1, leaf->v2 ? 3 : 0);
        hand_i32(&w, 2, (int32_t)leaf->body.len - leaf->extra);
        hand_i32(&w, 3, (int32_t)leaf->body.len);
        hand_open(&w, leaf->v2 ? 8 : 5);
        hand_i32(&w, 1, rows);
        hand_i32(&w, leaf->v2 ? 4 : 2, leaf->encoding);
        hand_i32(&w, leaf->v2 ? 5 : 3, leaf->v2 ? leaf->def_len : 3);
        hand_i32(&w, leaf->v2 ? 6 : 4, leaf->v2 ? 0 : 3);
        hand_close(&w);
        hand_close(&w);
        CN_ASSERT(io_thrift_write_flush(&w) == CN_OK);
        (void)hand_write(nullptr, leaf->body.ptr, (uint32_t)leaf->body.len);
        size[i] = g_hand_len - at[i];
    }
    const uint32_t footer = g_hand_len;
    io_thrift_writer_init(&w, &sink);
    hand_open(&w, 0);
    hand_i32(&w, 1, 2);
    hand_list(&w, 2, 1 + n + variant);
    hand_open(&w, 0);
    hand_name(&w, 4, "root");
    hand_i32(&w, 5, variant ? 1 : (int32_t)n);
    hand_close(&w);
    if (variant) {
        hand_open(&w, 0);
        hand_i32(&w, 3, 0);
        hand_name(&w, 4, "v");
        hand_i32(&w, 5, 2);
        hand_open(&w, 10);
        hand_open(&w, 16);
        hand_close(&w);
        hand_close(&w);
        hand_close(&w);
    }
    for (uint32_t i = 0; i < n; i++) {
        hand_open(&w, 0);
        hand_i32(&w, 1, leaves[i].physical);
        hand_i32(&w, 3, leaves[i].required ? 0 : 1);
        hand_name(&w, 4, variant ? (i == 0 ? "metadata" : "value") : (i == 0 ? "a" : "b"));
        hand_close(&w);
    }
    hand_i64(&w, 3, rows);
    hand_list(&w, 4, 1);
    hand_open(&w, 0);
    hand_list(&w, 1, n);
    for (uint32_t i = 0; i < n; i++) {
        hand_open(&w, 0);
        hand_open(&w, 3);
        hand_i32(&w, 1, leaves[i].physical);
        hand_i32(&w, 4, leaves[i].codec);
        hand_i64(&w, 5, rows);
        hand_i64(&w, 7, size[i]);
        hand_i64(&w, 9, at[i]);
        hand_close(&w);
        hand_close(&w);
    }
    hand_i64(&w, 3, rows);
    hand_close(&w);
    hand_close(&w);
    CN_ASSERT(io_thrift_write_flush(&w) == CN_OK);
    uint8_t tail[8] = {[4] = 'P', 'A', 'R', '1'};
    for (uint32_t i = 0; i < 4; i++) tail[i] = (uint8_t)((g_hand_len - footer) >> (8 * i));
    (void)hand_write(nullptr, tail, 8);
    return g_hand_len;
}

/* Column 1 of the file in g_file, rendered, one value after the other. */
static bool hand_reads(struct fixture *fix, uint32_t len, const char *want)
{
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory, .ordinal = SOURCE_ORDINAL};
    struct io_options options = {0};
    struct io_reader reader;
    static char line[LINE_MAX];
    size_t n = 0;
    line[0] = '\0';
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &options, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++) {
            val_ref value;
            exec_cell_get(batch, 1, row, &value);
            render(fix, &value, line, &n);
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    bool same = status == CN_EOF && strcmp(line, want) == 0;
    if (!same) printf("  want \"%s\", got \"%s\", %d %s\n", want, line, status, fix->test->base.error.message);
    return same;
}

static void pages_body(void *arg, uint32_t, int *failed)
{
    enum : int32_t { BOOLEAN = 0, INT64 = 2, BYTE_ARRAY = 6 };
    struct io_test *test = arg;
    static struct fixture fix;
    fixture_open(&fix, test);
    // Three nulls and not one byte of values, in each encoding whose values start with a header, and compressed: to
    // nothing, or to the zeros that Snappy, LZ4 and its Hadoop framing give for nothing.
    static const uint8_t nulls[6] = {6, 0};
    static const struct {
        int32_t physical, encoding, codec, extra;
    } empty[] = {{INT64, 8, 0, 0},      {INT64, 5, 0, 0},      {BOOLEAN, 3, 0, 0},    {BYTE_ARRAY, 6, 0, 0},
                 {BYTE_ARRAY, 7, 0, 0}, {BYTE_ARRAY, 0, 1, 0}, {BYTE_ARRAY, 0, 2, 0}, {BYTE_ARRAY, 0, 6, 0},
                 {BYTE_ARRAY, 0, 1, 1}, {BYTE_ARRAY, 0, 7, 1}, {BYTE_ARRAY, 0, 5, 4}};
    for (uint32_t i = 0; i < sizeof empty / sizeof empty[0]; i++) {
        const struct hand_leaf leaf = {.physical = empty[i].physical,
                                       .encoding = empty[i].encoding,
                                       .codec = empty[i].codec,
                                       .v2 = true,
                                       .def_len = 2,
                                       .extra = empty[i].extra,
                                       .body = {nulls, 2 + (uint32_t)empty[i].extra}};
        CN_CHECK(hand_reads(&fix, hand_file(&leaf, 1, 3, false), "---"));
    }
    // Levels that promise a value which the page does not have.
    static const uint8_t missing[] = {2, 1};
    const struct hand_leaf no_value = {
        .physical = INT64, .encoding = 5, .v2 = true, .def_len = 2, .body = {missing, sizeof missing}};
    uint32_t len = hand_file(&no_value, 1, 1, false);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "too few values"));

    // A table without rows.
    const struct hand_leaf none[] = {{.physical = INT64}, {.physical = BYTE_ARRAY, .codec = 6}};
    CN_CHECK(hand_reads(&fix, hand_file(none, 2, 0, false), ""));

    // Lengths in one block of 2^62 values of width 0, and as many of them.
    static const uint8_t endless[] = {2,    1,    0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x40, 4, 0x80, 0x80,
                                      0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x40, 0,    0,    0,    0,    0, 0};
    const struct hand_leaf lengths = {
        .physical = BYTE_ARRAY, .encoding = 6, .v2 = true, .def_len = 2, .body = {endless, sizeof endless}};
    len = hand_file(&lengths, 1, 1, false);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_IMPORT_CORRUPT, "header out of range"));

    // A VARIANT timestamp of the smallest int64 of nanoseconds.
    static const uint8_t metadata[] = {3, 0, 0, 0, 1, 0, 0};
    static const uint8_t value[] = {9, 0, 0, 0, 19 << 2, 0, 0, 0, 0, 0, 0, 0, 0x80};
    const struct hand_leaf variant[] = {{.physical = BYTE_ARRAY, .required = true, .body = {metadata, sizeof metadata}},
                                        {.physical = BYTE_ARRAY, .required = true, .body = {value, sizeof value}}};
    len = hand_file(variant, 2, 1, true);
    CN_CHECK(hand_reads(&fix, len, "L-9223372037.145224192"));

    // Decoding a row group looks at the cancel flag at each page.
    atomic_store(&test->cancel, 1);
    CN_CHECK(refused(&fix, nullptr, g_file, len, true, CN_ERR_CANCELLED, "cancelled"));
    atomic_store(&test->cancel, 0);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_parquet_pages)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, pages_body, &test));
    io_test_stop(&test);
}
