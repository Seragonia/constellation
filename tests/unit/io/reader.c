/* The CSV reader: header, sampled types, quotes, nulls and a BOM, plain, through gzip and zstd and in split ranges;
 * declared types over a stream; row errors, rejects and limits; the slab peak of each zstd phase. N-Triples and N-Quads
 * through it: every term form, rejects, long terms and lines, RDF 1.2 refused. */
#include "io_read.h"
#include "io_test.h"
#include "wide_check.h"
#include "io_csv.h"

#include <locale.h>

enum : uint32_t { FILE_MAX = 1u << 20, SOURCE_ORDINAL = 3, TEXT_MAX = 4096 };
static uint8_t g_file[FILE_MAX];
static char g_text[TEXT_MAX];

struct memory_source {
    const uint8_t *bytes;
    uint64_t len;
    uint64_t pos;
    const struct io_test *test;
    uint32_t base;
    uint32_t peak; /* slabs above base at any read */
    bool quiet_end; /* gives no byte with CN_OK at the end, never CN_EOF */
};

static cn_status memory_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct memory_source *src = ctx;
    uint32_t slabs = tmp_test_slabs(&src->test->base) - src->base;
    if (slabs > src->peak) src->peak = slabs;
    *n = 0;
    if (off >= src->len) return src->quiet_end ? CN_OK : CN_EOF;
    // Short reads, so every refill loop runs.
    uint32_t give = cap < 3000 ? cap : 3000;
    *n = src->len - off < give ? (uint32_t)(src->len - off) : give;
    memcpy(dst, src->bytes + off, *n);
    return CN_OK;
}

static cn_status memory_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct memory_source *src = ctx;
    cn_status status = memory_read_at(ctx, src->pos, dst, cap, n);
    src->pos += *n;
    return status;
}

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status memory_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct memory_source *)ctx)->len;
    return CN_OK;
}

static struct io_source source_of(struct memory_source *memory, bool seekable)
{
    return (struct io_source){.read = memory_read,
                              .read_at = seekable ? memory_read_at : nullptr,
                              .size = seekable ? memory_size : nullptr,
                              .ctx = memory,
                              .ordinal = SOURCE_ORDINAL};
}

struct fixture {
    struct io_test *test;
    struct exec_ctx ctx;
    mem_slab batch;
};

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

struct totals {
    uint64_t rows;
    uint64_t id_sum;
    uint64_t name_bytes;
    uint64_t nulls;
    uint64_t last_seq;
    bool ordered; /* input sequences rise, each one the row's record */
    bool typed;   /* id integer, score float, ok boolean */
};

static void add_totals(struct exec_batch *batch, struct totals *totals)
{
    for (uint32_t row = 0; row < batch->rows; row++) {
        val_ref seq, id, name, score, ok;
        exec_cell_get(batch, 0, row, &seq);
        exec_cell_get(batch, 1, row, &id);
        exec_cell_get(batch, 2, row, &name);
        exec_cell_get(batch, 3, row, &score);
        exec_cell_get(batch, 4, row, &ok);
        uint64_t want_seq = (uint64_t)(id.u.i + 1);
        totals->ordered = totals->ordered && (uint64_t)seq.u.i == want_seq && want_seq > totals->last_seq;
        totals->last_seq = want_seq;
        totals->typed = totals->typed && id.tag == FMT_TAG_INTEGER &&
                        (score.tag == FMT_TAG_FLOAT ? score.u.f == (double)id.u.i + 0.5 : id.u.i % 17 == 0) &&
                        ok.tag == (id.u.i % 2 != 0 ? FMT_TAG_TRUE : FMT_TAG_FALSE);
        totals->rows++;
        totals->id_sum += (uint64_t)id.u.i;
        if (name.tag == FMT_TAG_STRING)
            totals->name_bytes += name.u.s.len;
        else
            totals->nulls++;
    }
}

/* Every batch of a reader over src; the status that ended it. */
/* Every batch of a reader over src, parked and unparked after the open and after each batch; the status that ended
 * it, CN_ERR_INTERNAL when a parked reader held a slab. */
static cn_status read_rows(struct fixture *fix, const struct io_options *options, struct io_source *src,
                           const struct io_range *range, struct totals *totals)
{
    struct io_reader reader;
    uint32_t base = tmp_test_slabs(&fix->test->base);
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_CSV, options, src, range);
    while (status == CN_OK) {
        status = io_reader_park(&reader);
        if (status == CN_OK && tmp_test_slabs(&fix->test->base) != base) status = CN_ERR_INTERNAL;
        if (status == CN_OK) status = io_reader_unpark(&reader);
        if (status == CN_OK) status = io_reader_next(&reader, fix->batch.ptr);
        if (status == CN_OK) add_totals(fix->batch.ptr, totals);
    }
    io_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static bool totals_match(const struct totals *totals)
{
    char want[64];
    uint32_t len = io_test_file("rows.expect", (uint8_t *)want, sizeof(want) - 1);
    if (len == UINT32_MAX) return false;
    want[len] = '\0';
    char got[64];
    snprintf(got, sizeof(got), "%llu %llu %llu %llu\n", (unsigned long long)totals->rows,
             (unsigned long long)totals->id_sum, (unsigned long long)totals->name_bytes,
             (unsigned long long)totals->nulls);
    bool ok = strcmp(got, want) == 0 && totals->ordered && totals->typed;
    if (!ok) printf("  rows: got %s want %s ordered %d typed %d\n", got, want, totals->ordered, totals->typed);
    return ok;
}

static bool schema_is(struct io_reader *reader)
{
    static const char *const names[] = {"id", "name", "score", "ok"};
    static const uint8_t tags[] = {FMT_TAG_INTEGER, FMT_TAG_STRING, FMT_TAG_FLOAT, FMT_TAG_TRUE};
    struct io_schema schema;
    if (io_reader_schema(reader, &schema) != CN_OK || schema.n_columns != 4) return false;
    for (uint32_t i = 0; i < 4; i++) {
        struct io_column column;
        if (schema.column(schema.ctx, i, &column) != CN_OK || column.tag != tags[i] ||
            column.name.len != strlen(names[i]) || memcmp(column.name.ptr, names[i], column.name.len) != 0)
            return false;
    }
    return true;
}

static void rows_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    struct io_options options = {.header = true};
    // Plain, and the schema after the first batch.
    uint32_t len = io_test_file("rows.csv", g_file, FILE_MAX);
    CN_CHECK(len != UINT32_MAX);
    struct memory_source memory = {.bytes = g_file, .len = len, .test = test};
    struct io_source src = source_of(&memory, true);
    static struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &src, nullptr) == CN_OK);
    struct io_schema schema;
    CN_CHECK(io_reader_schema(&reader, &schema) == CN_ERR_ARGUMENT);
    CN_CHECK(io_reader_next(&reader, fix.batch.ptr) == CN_OK && schema_is(&reader));
    io_reader_close(&reader);
    struct totals totals = {.ordered = true, .typed = true};
    CN_CHECK(read_rows(&fix, &options, &src, nullptr, &totals) == CN_OK && totals_match(&totals));
    // gzip streams: the window and inflate.
    len = io_test_file("rows.csv.gz", g_file, FILE_MAX);
    memory = (struct memory_source){.bytes = g_file, .len = len, .test = test, .base = tmp_test_slabs(&test->base)};
    options.outer_codec = IO_CODEC_GZIP;
    totals = (struct totals){.ordered = true, .typed = true};
    CN_CHECK(read_rows(&fix, &options, &src, nullptr, &totals) == CN_OK && totals_match(&totals));
    CN_CHECK(memory.peak <= 2);
    // Split ranges, each sampling from the start, give the same rows in order.
    len = io_test_file("rows.csv", g_file, FILE_MAX);
    memory = (struct memory_source){.bytes = g_file, .len = len, .test = test};
    options.outer_codec = IO_CODEC_NONE;
    totals = (struct totals){.ordered = true, .typed = true};
    struct io_splitter splitter;
    struct io_range range;
    uint32_t ranges = 0;
    CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_CSV, &options, &src, 50000) == CN_OK);
    while (io_split_next(&splitter, &range) == CN_OK) {
        CN_CHECK(read_rows(&fix, &options, &src, &range, &totals) == CN_OK);
        ranges++;
    }
    io_split_close(&splitter);
    CN_CHECK(ranges > 4 && totals_match(&totals));
    // A range before the float still reads its integer as a float: every range samples the same rows.
    static const uint8_t floats[] = {'1', '\n', '2', '\n', '3', '.', '5', '\n'};
    // cppcheck-suppress redundantAssignment ; src reads memory through its pointer
    memory = (struct memory_source){.bytes = floats, .len = sizeof(floats), .test = test};
    options.header = false;
    CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_CSV, &options, &src, 1) == CN_OK);
    CN_CHECK(io_split_next(&splitter, &range) == CN_OK && range.end == 2);
    io_split_close(&splitter);
    struct io_reader first;
    CN_CHECK(io_reader_open(&first, &fix.ctx, IO_FMT_CSV, &options, &src, &range) == CN_OK);
    val_ref value = {0};
    CN_CHECK(io_reader_next(&first, fix.batch.ptr) == CN_OK);
    exec_cell_get(fix.batch.ptr, 1, 0, &value);
    CN_CHECK(value.tag == FMT_TAG_FLOAT && value.u.f == 1.0 && io_reader_next(&first, fix.batch.ptr) == CN_EOF);
    io_reader_close(&first);
    for (uint32_t i = 0; i < 2048; i++) memcpy(g_file + i * 7, "12,-3\r\n", 7);
    memcpy(g_file + 2048 * 7, "\"4\",7\n", 6);
    memory = (struct memory_source){.bytes = g_file, .len = 2048 * 7 + 6, .test = test};
    CN_CHECK(io_reader_open(&first, &fix.ctx, IO_FMT_CSV, &options, &src, nullptr) == CN_OK);
    struct exec_batch *batch = fix.batch.ptr;
    uint32_t seen = 0;
    while (io_reader_next(&first, batch) == CN_OK) {
        CN_CHECK(exec_col_kind_of(batch, 1) == EXEC_COL_FIXED8);
        for (uint32_t i = 0; i < batch->rows; i++, seen++) {
            exec_cell_get(batch, 1, i, &value);
            CN_CHECK(value.tag == FMT_TAG_INTEGER && value.u.i == (seen == 2048 ? 4 : 12));
            exec_cell_get(batch, 2, i, &value);
            CN_CHECK(value.tag == FMT_TAG_INTEGER && value.u.i == (seen == 2048 ? 7 : -3));
        }
    }
    CN_CHECK(seen == 2049);
    io_reader_close(&first);
    for (uint32_t i = 0; i < 2048; i++) memcpy(g_file + i * 10, "7,3.5,abc\n", 10);
    memory = (struct memory_source){.bytes = g_file, .len = 2048 * 10, .test = test};
    CN_CHECK(io_reader_open(&first, &fix.ctx, IO_FMT_CSV, &options, &src, nullptr) == CN_OK);
    seen = 0;
    while (io_reader_next(&first, batch) == CN_OK) {
        for (uint32_t i = 0; i < batch->rows; i++, seen++) {
            exec_cell_get(batch, 1, i, &value);
            CN_CHECK(value.tag == FMT_TAG_INTEGER && value.u.i == 7);
            exec_cell_get(batch, 2, i, &value);
            CN_CHECK(value.tag == FMT_TAG_FLOAT && value.u.f == 3.5);
            exec_cell_get(batch, 3, i, &value);
            CN_CHECK(value.tag == FMT_TAG_STRING && value.u.s.len == 3 && !memcmp(value.u.s.ptr, "abc", 3));
        }
    }
    CN_CHECK(seen == 2048);
    io_reader_close(&first);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_csv_reader)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, rows_body, &test));
    io_test_stop(&test);
}

/* zstd: the whole file staged into temp through the kept history, then read again from there. */
static void zstd_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    // The batch counts; the statement's large-value table does not.
    uint32_t start = tmp_test_slabs(&test->base) - 1;
    // Other dynamic accounts hold slabs too; the peak below sums them all.
    struct mem_stats stats;
    mem_stats_read(test->base.base.runtime, &stats);
    uint32_t all_start = stats.used_slabs[MEM_ACC_FIRST_DYNAMIC] - 1;
    uint32_t len = io_test_file("rows.csv.zst", g_file, FILE_MAX);
    CN_CHECK(len != UINT32_MAX);
    struct memory_source memory = {.bytes = g_file, .len = len, .test = test, .base = start};
    struct io_source src = source_of(&memory, false);
    struct io_options options = {.header = true, .outer_codec = IO_CODEC_ZSTD};
    struct totals totals = {.ordered = true, .typed = true};
    struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &src, nullptr) == CN_OK);
    uint32_t rows_peak = 0;
    cn_status status = CN_OK;
    while ((status = io_reader_next(&reader, fix.batch.ptr)) == CN_OK) {
        add_totals(fix.batch.ptr, &totals);
        uint32_t slabs = tmp_test_slabs(&test->base) - start;
        if (slabs > rows_peak) rows_peak = slabs;
        // Parked, it holds nothing; the staged file waits in temp.
        CN_CHECK(io_reader_park(&reader) == CN_OK && tmp_test_slabs(&test->base) - start == 1);
        CN_CHECK(io_reader_unpark(&reader) == CN_OK);
    }
    CN_CHECK(status == CN_EOF && totals_match(&totals));
    io_reader_close(&reader);
    mem_stats_read(test->base.base.runtime, &stats);
    // The batch and the window in both; the decoder's 4 while staging; the staged file's read slab after.
    CN_CHECK(memory.peak <= 6 && stats.peak_slabs[MEM_ACC_FIRST_DYNAMIC] - all_start <= 6 && rows_peak <= 3);
    // A Parquet file with zstd pages: the row group's pages decompressed into temp, then decoded column by column.
    len = io_test_file("pq_zstd.parquet", g_file, FILE_MAX);
    CN_CHECK(len != UINT32_MAX);
    memory = (struct memory_source){.bytes = g_file, .len = len, .test = test, .base = start};
    src = source_of(&memory, true);
    options = (struct io_options){0};
    uint64_t rows = 0;
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_PARQUET, &options, &src, nullptr) == CN_OK);
    while ((status = io_reader_next(&reader, fix.batch.ptr)) == CN_OK) {
        rows += ((const struct exec_batch *)fix.batch.ptr)->rows;
        exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    }
    io_reader_close(&reader);
    mem_stats_read(test->base.base.runtime, &stats);
    CN_CHECK(status == CN_EOF && rows == 2500);
    CN_CHECK(memory.peak <= 6 && stats.peak_slabs[MEM_ACC_FIRST_DYNAMIC] - all_start <= 6);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_zstd_phases)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, zstd_body, &test));
    io_test_stop(&test);
}

/* Rows of text as "cell,cell;": integers, floats, strings, t and f, <iri>, _:label for bytes, - for null. */
static void row_text(struct exec_batch *batch, char *out, size_t cap, size_t *len)
{
    for (uint32_t row = 0; row < batch->rows; row++)
        for (uint32_t col = 1; col < batch->n_cols; col++) {
            val_ref value;
            exec_cell_get(batch, col, row, &value);
            const char *sep = col + 1 == batch->n_cols ? ";" : ",";
            int n = value.tag == FMT_TAG_INTEGER ? snprintf(out + *len, cap - *len, "%lld%s", (long long)value.u.i, sep)
                    : value.tag == FMT_TAG_FLOAT ? snprintf(out + *len, cap - *len, "%g%s", value.u.f, sep)
                    : value.tag == FMT_TAG_STRING ? snprintf(out + *len, cap - *len, "%.*s%s", (int)value.u.s.len,
                                                             (const char *)value.u.s.ptr, sep)
                    : value.tag == FMT_TAG_TRUE   ? snprintf(out + *len, cap - *len, "t%s", sep)
                    : value.tag == FMT_TAG_FALSE  ? snprintf(out + *len, cap - *len, "f%s", sep)
                    : value.tag == FMT_TAG_IRI    ? snprintf(out + *len, cap - *len, "<%.*s>%s", (int)value.u.s.len,
                                                             (const char *)value.u.s.ptr, sep)
                    : value.tag == FMT_TAG_BYTES  ? snprintf(out + *len, cap - *len, "_:%.*s%s", (int)value.u.s.len,
                                                             (const char *)value.u.s.ptr, sep)
                                                  : snprintf(out + *len, cap - *len, "-%s", sep);
            if (n > 0 && (size_t)n < cap - *len) *len += (size_t)n;
        }
}

/* text through a reader into g_text; the status that ended it. */
static cn_status read_bytes(struct fixture *fix, uint8_t format, const struct io_options *options, const uint8_t *bytes,
                            uint64_t bytes_len, bool seekable)
{
    struct memory_source memory = {.bytes = bytes, .len = bytes_len, .test = fix->test};
    struct io_source src = source_of(&memory, seekable);
    struct io_reader reader;
    size_t len = 0;
    g_text[0] = '\0';
    cn_status status = io_reader_open(&reader, &fix->ctx, format, options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status == CN_OK) row_text(fix->batch.ptr, g_text, TEXT_MAX, &len);
        if (status == CN_OK) exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status read_text(struct fixture *fix, uint8_t format, const struct io_options *options, const char *text,
                           bool seekable)
{
    return read_bytes(fix, format, options, (const uint8_t *)text, strlen(text), seekable);
}

static void malformed_body(void *arg, uint32_t, int *failed)
{
    static const struct {
        uint8_t format;
        const char *cut, *bad;
    } cases[] = {
        {IO_FMT_CSV, "1,\"cut", "1,\xc0\x80\n"},
        {IO_FMT_JSON, "[{\"v\":[1", "[{\"v\":\"\xed\xa0\x80\"}]"},
        {IO_FMT_JSONL, "{\"v\":", "{\"v\":\"\xf4\x90\x80\x80\"}\n"},
        {IO_FMT_GRAPHML, "<graphml><graph>", "<graphml><graph><node id='\xff'/></graph></graphml>"},
        {IO_FMT_RDFXML, "<rdf:Description", "<x xmlns='urn:x'>\xff</x>"},
        {IO_FMT_JSONLD, "{\"@id\":\"", "{\"@id\":\"urn:\xff\"}"},
        {IO_FMT_TURTLE, "<urn:s> <urn:p> [", "<urn:s> <urn:p> \"\x80\" ."},
        {IO_FMT_TRIG, "<urn:g> {", "{ <urn:s> <urn:p> \"\xff\" . }"},
        {IO_FMT_NTRIPLES, "<urn:s> <urn:p> \"", "<urn:s> <urn:p> \"\xff\" ."},
        {IO_FMT_NQUADS, "<urn:s> <urn:p> \"v\" <urn:g", "<urn:s> <urn:p> \"v\" <urn:\xff> ."}};
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    struct io_options options = {0};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        CN_CHECK(read_text(&fix, cases[i].format, &options, cases[i].cut, true) == CN_ERR_IMPORT_CORRUPT);
        CN_CHECK(read_text(&fix, cases[i].format, &options, cases[i].bad, true) == CN_ERR_IMPORT_CORRUPT);
    }
    options.header = true;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "caf\xE9,b\n1,2\n", true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, ":0:1: invalid UTF-8") != nullptr);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a\xff,b\n1,2\n", true) == CN_ERR_IMPORT_CORRUPT);
    memset(g_file, 'a', 50000);
    for (uint32_t i = 4999; i < 50000; i += 5000) g_file[i] = ',';
    memcpy(g_file + 50000, "\"\xff\"\n", 4);
    CN_CHECK(read_bytes(&fix, IO_FMT_CSV, &options, g_file, 50004, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, ":0:11: invalid UTF-8") != nullptr);
    static char deep[50000];
    memcpy(deep, "{\"v\":", 5);
    memset(deep + 5, '[', sizeof deep - 6);
    CN_CHECK(read_text(&fix, IO_FMT_JSON, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(read_text(&fix, IO_FMT_JSONL, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(read_text(&fix, IO_FMT_JSONLD, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    for (size_t i = 0; i + 3 < sizeof deep; i += 3) memcpy(deep + i, "<x>", 3);
    deep[sizeof deep - 2] = 0;
    CN_CHECK(read_text(&fix, IO_FMT_GRAPHML, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(read_text(&fix, IO_FMT_RDFXML, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    memset(deep, '(', sizeof deep - 1);
    CN_CHECK(read_text(&fix, IO_FMT_TURTLE, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(read_text(&fix, IO_FMT_TRIG, &options, deep, true) == CN_ERR_IMPORT_CORRUPT);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_malformed_text)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, malformed_body, &test));
    io_test_stop(&test);
}

/* text as UTF-16, each byte a code unit; '~' is the BOM and '@' the surrogate pair of U+1F600. */
static uint32_t utf16_of(const char *text, bool little, uint8_t *out)
{
    uint32_t len = 0;
    for (const char *at = text; *at != '\0'; at++) {
        uint16_t units[2] = {(uint16_t)(uint8_t)*at, 0};
        uint32_t count = 1;
        if (*at == '~') units[0] = 0xFEFF;
        if (*at == '@') {
            units[0] = 0xD83D;
            units[1] = 0xDE00;
            count = 2;
        }
        for (uint32_t i = 0; i < count; i++) {
            out[len++] = (uint8_t)(little ? units[i] : units[i] >> 8);
            out[len++] = (uint8_t)(little ? units[i] >> 8 : units[i]);
        }
    }
    return len;
}

static bool text_is(const char *want)
{
    if (strcmp(g_text, want) == 0) return true;
    printf("  rows: got \"%s\" want \"%s\"\n", g_text, want);
    return false;
}

/* The one value of a one-field CSV as a large value: its length once its bytes are checked, 0 on any failure. */
static uint64_t read_long(struct fixture *fix, const char *text)
{
    static uint8_t value[65536];
    struct io_options options = {0};
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = strlen(text), .test = fix->test};
    struct io_source src = source_of(&memory, true);
    struct io_reader reader;
    uint64_t len = 0;
    if (io_reader_open(&reader, &fix->ctx, IO_FMT_CSV, &options, &src, nullptr) == CN_OK &&
        io_reader_next(&reader, fix->batch.ptr) == CN_OK) {
        val_ref cell;
        exec_cell_get(fix->batch.ptr, 1, 0, &cell);
        lob_loc loc;
        memcpy(&loc, cell.u.raw, sizeof(loc));
        uint32_t got = 0;
        uint32_t piece = 0;
        struct val_reader content;
        bool read = cell.tag == FMT_TAG_LOB_REF && loc.lob.inner_tag == FMT_TAG_STRING &&
                    val_reader_open(&content, &cell, &fix->ctx.run) == CN_OK;
        cn_status status = CN_OK;
        while (read && (status = val_reader_read(&content, value + got, sizeof(value) - got, &piece)) == CN_OK &&
               piece > 0)
            got += piece;
        // Each doubled quote is one quote.
        bool same = read && status == CN_EOF;
        for (uint32_t i = 0, raw = 1; same && i < got; i++, raw++) {
            same = value[i] == (uint8_t)text[raw];
            if (text[raw] == '"') raw++;
        }
        len = same ? got : 0;
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    return len;
}

static bool message_is(const struct io_test *test, const char *want, uint64_t position)
{
    if (strcmp(test->base.error.message, want) == 0 && test->base.error.position == position) return true;
    printf("  error: got \"%s\" at %llu\n", test->base.error.message, (unsigned long long)test->base.error.position);
    return false;
}

struct memory_sink {
    char text[65536];
    uint32_t len;
};

static cn_status memory_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct memory_sink *sink = ctx;
    if (n >= sizeof(sink->text) - sink->len) return CN_ERR_ARGUMENT;
    memcpy(sink->text + sink->len, src, n);
    sink->len += n;
    sink->text[sink->len] = '\0';
    return CN_OK;
}

struct declared {
    uint8_t tags[2];
};

static cn_status declared_column(void *ctx, uint64_t index, struct io_column *out)
{
    static const char *const names[] = {"k", "v"};
    *out = (struct io_column){.name = {(const uint8_t *)names[index], 1}, .tag = ((struct declared *)ctx)->tags[index]};
    return CN_OK;
}

static cn_status discard_piece(void *, cn_slice)
{
    return CN_OK;
}

static cn_status unexpected_end(void *, uint32_t, bool)
{
    return CN_ERR_INTERNAL;
}

static cn_status giant_read_at(void *, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const uint64_t end = (1ull << 31) + 10;
    if (off < end) {
        *n = end - off < cap ? (uint32_t)(end - off) : cap;
        memset(dst, 'x', *n);
    } else {
        memcpy(dst, ",7\n", 3);
        *n = 3;
    }
    return CN_OK;
}

static cn_status giant_field(void)
{
    struct io_source src = {.read_at = giant_read_at};
    struct io_csv_dialect dialect = {.delimiter = ',', .quote = '"', .escape = '"'};
    struct io_csv_stream stream = {0};
    uint8_t found = IO_CSV_MORE;
    const char *reason = nullptr;
    for (uint64_t off = 0; found == IO_CSV_MORE;) {
        uint32_t n = 0, used = 0;
        CN_TRY(src.read_at(nullptr, off, g_file, sizeof g_file, &n));
        CN_TRY(io_csv_stream_feed(&dialect, &stream, g_file, n, false, discard_piece, unexpected_end, nullptr, &used,
                                  &found, &reason));
        off += used;
    }
    return CN_OK;
}

static void errors_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    static char big[71000];
    struct io_options options = {.header = true};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a\nNA\n", true) == CN_OK && text_is("NA;"));
    static const char bom[] = "\xEF\xBB\xBF\"a,\",b\n1,2\n";
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, bom, true) == CN_OK && text_is("1,2;"));
    struct memory_source header = {.bytes = (const uint8_t *)bom, .len = sizeof bom - 1, .test = test};
    struct io_source input = source_of(&header, true);
    static struct io_reader reader;
    struct io_schema names;
    struct io_column first;
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &input, nullptr) == CN_OK);
    CN_CHECK(io_reader_next(&reader, fix.batch.ptr) == CN_OK && io_reader_schema(&reader, &names) == CN_OK);
    CN_CHECK(names.n_columns == 2 && names.column(names.ctx, 0, &first) == CN_OK && first.name.len == 2 &&
             !memcmp(first.name.ptr, "a,", 2));
    exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    io_reader_close(&reader);
    // Quoted empty against null, null_text, booleans in any case, edge lists with comments.
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "v\n\"\"\n\n", true) == CN_OK && text_is(";-;"));
    CN_CHECK(read_text(&fix, IO_FMT_TSV, &options, "v\r\n\r\nx\r\n", true) == CN_OK && text_is("-;x;"));
    options.null_text = base_src_slice(&(cn_slice){(const uint8_t *)"NA", 2});
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a,b,c\n\"\",NA,TRUE\n,\"NA\",false\n", true) == CN_OK);
    CN_CHECK(text_is(",-,t;-,NA,f;"));
    options = (struct io_options){0};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "\"a\rb\",c\nd,e\n", true) == CN_OK && text_is("a\rb,c;d,e;"));
    CN_CHECK(read_text(&fix, IO_FMT_EDGES, &options, "# graph\n1\t2\n2\t3\n", true) == CN_OK && text_is("1,2;2,3;"));
    static const char decimals[] = "3.5\n2.25\n1.0000000000000000000000000000000000000000000000000000000000000000000000\n";
    struct memory_source decimal_src = {.bytes = (const uint8_t *)decimals, .len = sizeof decimals - 1, .test = test};
    struct io_source decimal_input = source_of(&decimal_src, true);
    CN_CHECK(setlocale(LC_NUMERIC, "de-DE") != nullptr);
    cn_status status = io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &decimal_input, nullptr);
    if (status == CN_OK) status = io_reader_next(&reader, fix.batch.ptr);
    CN_CHECK(setlocale(LC_NUMERIC, "C") != nullptr);
    CN_CHECK(status == CN_OK);
    const double expected[] = {3.5, 2.25, 1.0};
    for (uint32_t i = 0; i < 3; i++) {
        val_ref value;
        exec_cell_get(fix.batch.ptr, 1, i, &value);
        CN_CHECK(value.tag == FMT_TAG_FLOAT && value.u.f == expected[i]);
    }
    exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    io_reader_close(&reader);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "02134\n10001\n", true) == CN_OK && text_is("02134;10001;"));
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "\"+007\"\n-001\n", true) == CN_OK && text_is("+007;-001;"));
    // Integers and floats sampled together are floats; all_text keeps the text.
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1,x\n2.5,y\n", true) == CN_OK && text_is("1,x;2.5,y;"));
    options.all_text = true;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1\n2.5\n", true) == CN_OK && text_is("1;2.5;"));
    // Keep out-of-range integer text exact, including when a smaller integer came first.
    options.all_text = false;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "9223372036854775807,-9223372036854775808\n", true) == CN_OK &&
             text_is("9223372036854775807,-9223372036854775808;"));
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1\n-9223372036854775809\n12345678901234567890\n", true) == CN_OK &&
             text_is("1;-9223372036854775809;12345678901234567890;"));
    // A short row stops the read, naming its row and column.
    options = (struct io_options){.header = true};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a,b\n1,2\n3\n", true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(message_is(test, "source #3:2:2: fewer fields than columns at byte 8: \"3\\x0A\"", 8));
    // A value after the sample that does not fit its sampled type.
    uint32_t pos = (uint32_t)snprintf(big, sizeof(big), "v\n");
    for (uint32_t i = 0; i < 1100; i++) pos += (uint32_t)snprintf(big + pos, sizeof(big) - pos, "%u\n", i);
    snprintf(big + pos, sizeof(big) - pos, "x\n");
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(message_is(test, "source #3:1101:1: not an integer at byte 4392: \"x\\x0A\"", 4392));
    memcpy(big + pos, "007\n", 5);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "not an integer") != nullptr);
    // Skipped rows go to the reject sink, up to the limit.
    static struct memory_sink rejects;
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    options = (struct io_options){.header = true, .on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 1};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a,b\n1,2\n3\n4,5\n", true) == CN_OK && text_is("1,2;4,5;"));
    CN_CHECK(strcmp(rejects.text, "3,2,8,\"fewer fields than columns\",\"3\n\"\n") == 0);
    options.reject_limit = 0;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a,b\n1,2\n3\n4,5\n", true) == CN_ERR_IMPORT_LIMIT);
    memset(&rejects, 0, sizeof rejects);
    options.reject_limit = 5;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "h,w\nBob,5'11\"\nAnn,6\n", true) == CN_OK && text_is("Ann,6;"));
    CN_CHECK(strstr(rejects.text, "quote inside an unquoted field") != nullptr);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "h,w\n\"ab\"c,\"a\nb\"\r\nAnn,6\n", true) == CN_OK && text_is("Ann,6;"));
    CN_CHECK(strstr(rejects.text, "text after a closing quote") != nullptr);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "h,w\nAnn,\"6\n", true) == CN_ERR_IMPORT_CORRUPT);
    memcpy(big, "1,a\n2,\"", 7);
    memset(big + 7, 'a', 70000);
    big[70007] = 0;
    options.header = false;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "quoted field not closed") != nullptr);
    // A quote left open.
    options = (struct io_options){0};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "a\n\"x\n", true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(test->base.error.position == 5);
    // A value above 1,000 bytes, with doubled quotes, becomes a temp large value; one with bad UTF-8 fails.
    big[0] = '"';
    for (uint32_t i = 1; i < 5000; i++) big[i] = i % 100 == 0 || (i % 100 == 1 && i > 1) ? '"' : (char)('a' + i % 26);
    memcpy(big + 5000, "\"\n", 3);
    CN_CHECK(read_long(&fix, big) == 4950);
    big[3005] = (char)0xC3;
    CN_CHECK(read_long(&fix, big) == 0 && test->base.error.code == CN_ERR_IMPORT_CORRUPT);
    // A record longer than the window goes through temp, in the sample and in the rows, after the rows before it.
    for (uint32_t i = 1; i < 59000; i++) big[i] = i % 100 == 0 || (i % 100 == 1 && i > 1) ? '"' : (char)('a' + i % 26);
    memcpy(big + 59000, "\"\n", 3);
    CN_CHECK(read_long(&fix, big) == 58410);
    big[0] = 'x';
    memcpy(big + 59000, "\"\n", 3);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_ERR_IMPORT_CORRUPT);
    memcpy(big, "k,v\n1,a\n2,", 10);
    memset(big + 10, 'y', 59000);
    memcpy(big + 59010, "\n3,b\n", 6);
    options = (struct io_options){.header = true};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_OK && text_is("1,a;2,-;3,b;"));
    // A long value where the column holds integers.
    struct declared numbers = {{FMT_TAG_INTEGER, FMT_TAG_INTEGER}};
    struct io_schema typed = {.n_columns = 2, .column = declared_column, .ctx = &numbers};
    options = (struct io_options){.schema = &typed};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "007,-001\n", true) == CN_OK && text_is("7,-1;"));
    memset(big + 2, '7', 59000);
    memcpy(big, "1,", 2);
    memcpy(big + 59002, "\n", 2);
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "not an integer") != nullptr);
    // A long record rejected reaches the sink whole.
    memcpy(big, "k,v\n1,a\n2,", 10);
    memset(big + 10, 'y', 59000);
    memcpy(big + 59010, ",z\n3,b\n", 8);
    memset(&rejects, 0, sizeof(rejects));
    options = (struct io_options){.header = true, .on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 1};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, big, true) == CN_OK && text_is("1,a;3,b;"));
    static const char head[] = "3,2,8,\"more fields than columns\",\"";
    CN_CHECK(rejects.len == sizeof(head) - 1 + 59005 + 2 && memcmp(rejects.text, head, sizeof(head) - 1) == 0 &&
             memcmp(rejects.text + sizeof(head) - 1, big + 8, 59005) == 0 &&
             memcmp(rejects.text + rejects.len - 2, "\"\n", 2) == 0);
    // Declared types over a stream; a stream without them cannot be sampled.
    struct declared declared = {{FMT_TAG_INTEGER, FMT_TAG_NULL}};
    struct io_schema schema = {.n_columns = 2, .column = declared_column, .ctx = &declared};
    options = (struct io_options){.schema = &schema, .all_text = true};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1,x\n2,\n", false) == CN_OK && text_is("1,x;2,-;"));
    options = (struct io_options){0};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1,x\n", false) == CN_ERR_ARGUMENT);
    // A stream cannot go back to where a parked reader stopped; any source ordinal reads.
    static const char rows[] = "1,x\n2,\n";
    struct memory_source memory = {.bytes = (const uint8_t *)rows, .len = sizeof(rows) - 1, .test = test};
    struct io_source stream = source_of(&memory, false);
    options = (struct io_options){.schema = &schema, .all_text = true};
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &stream, nullptr) == CN_OK);
    CN_CHECK(io_reader_park(&reader) == CN_ERR_ARGUMENT);
    io_reader_close(&reader);
    memory = (struct memory_source){.bytes = (const uint8_t *)rows, .len = sizeof(rows) - 1, .test = test};
    stream.ordinal = UINT32_MAX;
    val_ref second = {0};
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &stream, nullptr) == CN_OK &&
             io_reader_next(&reader, fix.batch.ptr) == CN_OK);
    exec_cell_get(fix.batch.ptr, 0, 1, &second);
    CN_CHECK(second.u.i == 2);
    exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    io_reader_close(&reader);
    // UTF-16 both ways with a BOM and a surrogate pair, ISO-8859-1; an unpaired surrogate and a cut unit fail.
    static uint8_t encoded[256];
    for (uint8_t encoding = IO_ENC_UTF16LE; encoding <= IO_ENC_UTF16BE; encoding++) {
        options = (struct io_options){.encoding = encoding};
        uint32_t len = utf16_of("~1,\xE9@\n", encoding == IO_ENC_UTF16LE, encoded);
        CN_CHECK(read_bytes(&fix, IO_FMT_CSV, &options, encoded, len, true) == CN_OK &&
                 text_is("1,\xC3\xA9\xF0\x9F\x98\x80;"));
        CN_CHECK(read_bytes(&fix, IO_FMT_CSV, &options, encoded, len - 1, true) == CN_ERR_IMPORT_CORRUPT);
    }
    options = (struct io_options){.encoding = IO_ENC_UTF16LE};
    static const uint8_t lone[] = {'1', 0, 0x00, 0xDC, '\n', 0};
    CN_CHECK(read_bytes(&fix, IO_FMT_CSV, &options, lone, sizeof(lone), true) == CN_ERR_IMPORT_CORRUPT);
    options = (struct io_options){.encoding = IO_ENC_LATIN1};
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1,caf\xE9\n", true) == CN_OK && text_is("1,caf\xC3\xA9;"));
    options.encoding = IO_ENC_CP1252;
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1,\x80\x93x\x94\n", true) == CN_OK &&
             text_is("1,\xE2\x82\xAC\xE2\x80\x9Cx\xE2\x80\x9D;"));
    CN_CHECK(read_text(&fix, IO_FMT_CSV, &options, "1,\x81\n", true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(giant_field() == CN_ERR_IMPORT_LIMIT);
    struct io_csv_stream near_wrap = {.decoded = UINT32_MAX - 1, .started = true};
    uint32_t used = 0;
    uint8_t found = 0;
    const char *reason = nullptr;
    CN_CHECK(io_csv_stream_feed(&(struct io_csv_dialect){.delimiter = ','}, &near_wrap, (const uint8_t *)"xxxxx,7\n", 8,
                                true, discard_piece, unexpected_end, nullptr, &used, &found, &reason) == CN_ERR_IMPORT_LIMIT);
    // Refused by name: a format this build does not read.
    options = (struct io_options){0};
    CN_CHECK(read_text(&fix, 200, &options, "{}\n", true) == CN_ERR_UNSUPPORTED);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_csv_reader_errors)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body, &test));
    io_test_stop(&test);
}

static const char *const temporal_names[] = {"id", "born", "at", "span"};
static const uint8_t temporal_tags[] = {FMT_TAG_INTEGER, FMT_TAG_DATE, FMT_TAG_LOCAL_DATETIME, FMT_TAG_DURATION};

static cn_status temporal_column(void *, uint64_t index, struct io_column *out)
{
    const char *name = temporal_names[index];
    *out = (struct io_column){.name = {(const uint8_t *)name, strlen(name)}, .tag = temporal_tags[index]};
    return CN_OK;
}

struct cell_sink {
    struct val_sink base;
    char text[64];
    uint32_t len;
};

static cn_status cell_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct cell_sink *cell = (struct cell_sink *)sink;
    if (n >= sizeof(cell->text) - cell->len) return CN_ERR_ARGUMENT;
    memcpy(cell->text + cell->len, bytes, n);
    cell->len += n;
    cell->text[cell->len] = '\0';
    return CN_OK;
}

/* A cell read back: its declared tag and its text as val_text prints it, "-" for null. */
static bool temporal_cell_is(struct exec_batch *batch, uint32_t col, uint32_t row, const char *want)
{
    val_ref value;
    exec_cell_get(batch, col, row, &value);
    if (strcmp(want, "-") == 0) return value.tag == FMT_TAG_NULL;
    struct cell_sink cell = {.base = {cell_write}};
    bool same = value.tag == temporal_tags[col - 1] && val_text(&value, VAL_TEXT_PLAIN, &cell.base) == CN_OK;
    return same && strcmp(cell.text, want) == 0;
}

static void temporal_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    static const char rows[] = "id,born,at,span\n1,1990-05-17,2020-01-02T03:04:05,P1DT2H\n"
                               "2,,2021-06-07 08:09:10.5,PT0S\n3,2000-02-29,,P1M\n";
    static const char *const want[3][4] = {{"1", "1990-05-17", "2020-01-02T03:04:05", "P1DT2H"},
                                           {"2", "-", "2021-06-07T08:09:10.5", "PT0S"},
                                           {"3", "2000-02-29", "-", "P1M"}};
    struct io_schema schema = {.n_columns = 4, .column = temporal_column};
    struct io_options options = {.header = true, .schema = &schema};
    struct memory_source memory = {.bytes = (const uint8_t *)rows, .len = sizeof(rows) - 1, .test = test};
    struct io_source src = source_of(&memory, true);
    struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_CSV, &options, &src, nullptr) == CN_OK);
    uint32_t count = 0;
    bool same = true;
    cn_status status = CN_OK;
    while (same && (status = io_reader_next(&reader, fix.batch.ptr)) == CN_OK) {
        struct exec_batch *batch = fix.batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, count++)
            for (uint32_t col = 1; col < batch->n_cols; col++)
                same = same && count < 3 && temporal_cell_is(batch, col, row, want[count][col - 1]);
        exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    }
    io_reader_close(&reader);
    CN_CHECK(status == CN_EOF && same && count == 3);
    // 2020-13-40 is no date: the read stops there with the reason.
    static const char bad[] =
        "id,born,at,span\n1,1990-05-17,2020-01-02T03:04:05,P1D\n2,2020-13-40,2021-06-07T08:09:10,PT0S\n";
    options = (struct io_options){.header = true, .schema = &schema};
    CN_CHECK(read_bytes(&fix, IO_FMT_CSV, &options, (const uint8_t *)bad, sizeof(bad) - 1, true) ==
             CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "not a date") != nullptr);
    static struct memory_sink rejects;
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    options.on_error = IO_ON_ERROR_SKIP;
    options.reject = &sink;
    options.reject_limit = 5;
    static const char invalid[] = "id,born,at,span\n1,2024-02-30,,\n2,,,P99999999999999999Y\n3,,,P999999999999999999Y\n";
    CN_CHECK(read_bytes(&fix, IO_FMT_CSV, &options, (const uint8_t *)invalid, sizeof invalid - 1, true) == CN_OK);
    CN_CHECK(text_is("2,-,-,-;") && strstr(rejects.text, "not a date") && strstr(rejects.text, "not a duration"));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_csv_declared_temporal)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, temporal_body, &test));
    io_test_stop(&test);
}

enum : uint32_t { WIDE_TEXT_MAX = 1u << 20, WIDE_SLABS = 6 };
static char g_wide[WIDE_TEXT_MAX];

struct wide_case {
    struct wide_shape shape;
    uint32_t rows;
    uint32_t pad;
    uint32_t name_width;
    uint32_t slabs;
};

static const struct wide_case wide_cases[] = {
    {{2000, false}, 50, 0, 0, WIDE_SLABS},
    {{2000, false}, 10, 24, 0, 7},
    {{2000, false}, 10, 0, 99, 6},
    {{10000, true}, 10, 0, 0, 6},
};

static size_t wide_text(struct wide_case wide)
{
    size_t n = 0;
    for (uint32_t f = 0; f < wide.shape.cols; f++)
        n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "%sc%0*u", f > 0 ? "," : "", (int)wide.name_width, f + 1);
    n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "\n");
    for (uint32_t r = 0; r < wide.rows; r++) {
        for (uint32_t f = 0; f < wide.shape.cols; f++) {
            const char *sep = f > 0 ? "," : "";
            if (r == WIDE_NULL_ROW && f == WIDE_NULL_COL)
                n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "%s", sep);
            else if (f == WIDE_TEXT_COL)
                n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "%s\"q,%u\"", sep, r);
            else if (wide.shape.flags)
                n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "%s%s", sep, (r + f) % 3 == 0 ? "true" : "false");
            else
                n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "%s%0*u", sep, (int)wide.pad, r * 10000 + f);
        }
        n += (size_t)snprintf(g_wide + n, sizeof(g_wide) - n, "\n");
    }
    return n;
}

static cn_status padded_column(void *, uint64_t index, struct io_column *out)
{
    static char name[32];
    int n = snprintf(name, sizeof name, "c%llu", (unsigned long long)index + 1);
    *out = (struct io_column){.name = {(const uint8_t *)name, (uint64_t)n},
                              .tag = index == WIDE_TEXT_COL ? FMT_TAG_NULL : FMT_TAG_INTEGER};
    return CN_OK;
}

/* The file read park and unpark before every batch, under a grant of the case's slabs: the window and the per-column
 * tables are all the reader holds, as for a narrow file. */
static bool wide_read(struct fixture *fix, struct wide_case wide)
{
    size_t len = wide_text(wide);
    struct memory_source memory = {.bytes = (const uint8_t *)g_wide, .len = len, .test = fix->test};
    struct io_source src = source_of(&memory, true);
    struct io_schema padded = {.n_columns = wide.shape.cols, .column = padded_column};
    struct io_options options = {.header = true, .schema = wide.pad ? &padded : nullptr};
    mem_account small = 0;
    if (mem_account_open(fix->test->base.ctx.runtime, wide.slabs, wide.slabs, &small) != CN_OK) return false;
    fix->ctx.run.account = small;
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_CSV, &options, &src, nullptr);
    uint64_t seen = 0;
    bool same = true;
    while (same && status == CN_OK) {
        status = io_reader_park(&reader);
        if (status == CN_OK) status = io_reader_unpark(&reader);
        if (status == CN_OK) status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        same = wide_batch_is(&fix->ctx, fix->batch.ptr, &seen, 1, wide.shape);
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    struct io_schema schema;
    struct io_column last;
    char want[128];
    int n = snprintf(want, sizeof(want), "c%0*u", (int)wide.name_width, wide.shape.cols);
    bool named = status == CN_OK || status == CN_EOF;
    named = named && io_reader_schema(&reader, &schema) == CN_OK && schema.n_columns == wide.shape.cols;
    named = named && schema.column(schema.ctx, wide.shape.cols - 1, &last) == CN_OK && last.name.len == (uint64_t)n &&
            memcmp(last.name.ptr, want, (size_t)n) == 0;
    io_reader_close(&reader);
    fix->ctx.run.account = fix->test->base.ctx.account;
    mem_account_close(fix->test->base.ctx.runtime, small);
    bool ok = status == CN_EOF && same && named && seen == wide.rows;
    if (!ok)
        printf("  wide %u columns, %u rows: status %d (%s) seen %llu same %d named %d\n", wide.shape.cols, wide.rows,
               status, fix->test->base.error.message, (unsigned long long)seen, same, named);
    return ok;
}

static void wide_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    fixture_open(&fix, test);
    for (uint32_t i = 0; i < sizeof(wide_cases) / sizeof(wide_cases[0]); i++) CN_CHECK(wide_read(&fix, wide_cases[i]));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_csv_wide)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, wide_body, &test));
    io_test_stop(&test);
}

static void nt_run(void *arg, void (*body)(struct io_test *, struct fixture *, int *), int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    fixture_open(&fix, test);
    body(test, &fix, failed);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

static bool nt_schema_is(struct io_reader *reader)
{
    static const char *const names[] = {"s", "p", "o", "datatype", "lang", "g"};
    struct io_schema schema;
    if (io_reader_schema(reader, &schema) != CN_OK || schema.n_columns != 6) return false;
    for (uint32_t i = 0; i < 6; i++) {
        struct io_column column;
        if (schema.column(schema.ctx, i, &column) != CN_OK || column.name.len != strlen(names[i]) ||
            memcmp(column.name.ptr, names[i], column.name.len) != 0)
            return false;
    }
    return true;
}

static void nt_terms(struct io_test *test, struct fixture *fix, int *failed)
{
    struct io_options options = {.header = true}; /* a CSV option N-Triples ignores */
    static const char text[] = "# comment\n"
                               "<http://a/s> <http://a/p> <http://a/o> .\n"
                               "_:b1 <http://a/p> \"x\\ty\\u00E9\\U0001F600\\\"\" .\n"
                               "  <http://a/s>\t<http://a/p> \"chat\"@FR-be .  # tail\n"
                               "<http://a/s> <http://a/p> \"1\"^^<http://www.w3.org/2001/XMLSchema#integer> .\n"
                               "<http://a/\\u0073> <http://a/p> _:b.2.\n"
                               "\n"
                               "<http://a/s><http://a/p>\"\" .\r\n";
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, text, true) == CN_OK);
    CN_CHECK(text_is("<http://a/s>,<http://a/p>,<http://a/o>,-,-,-;"
                     "_:b1,<http://a/p>,x\ty\xC3\xA9\xF0\x9F\x98\x80\",-,-,-;"
                     "<http://a/s>,<http://a/p>,chat,-,fr-be,-;"
                     "<http://a/s>,<http://a/p>,1,<http://www.w3.org/2001/XMLSchema#integer>,-,-;"
                     "<http://a/s>,<http://a/p>,_:b.2,-,-,-;"
                     "<http://a/s>,<http://a/p>,,-,-,-;"));
    // Each row's sequence is its line; the columns are named, over a stream too.
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = sizeof(text) - 1, .test = test};
    struct io_source stream = source_of(&memory, false);
    struct io_reader reader;
    val_ref first = {0};
    val_ref last = {0};
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_NTRIPLES, &options, &stream, nullptr) == CN_OK &&
             io_reader_next(&reader, fix->batch.ptr) == CN_OK && nt_schema_is(&reader));
    struct exec_batch *batch = fix->batch.ptr;
    exec_cell_get(batch, 0, 0, &first);
    exec_cell_get(batch, 0, batch->rows - 1, &last);
    CN_CHECK(batch->rows == 6 && first.u.i == 2 && last.u.i == 8);
    exec_batch_unref(fix->ctx.lobs, batch);
    io_reader_close(&reader);
    // N-Quads: a graph label is an IRI or a blank node, and may be left out.
    CN_CHECK(read_text(fix, IO_FMT_NQUADS, &options,
                       "<http://a/s> <http://a/p> <http://a/o> <http://a/g> .\n"
                       "_:x <http://a/p> \"v\"@en _:g .\n"
                       "<http://a/s> <http://a/p> <http://a/o> .\n",
                       true) == CN_OK);
    CN_CHECK(text_is("<http://a/s>,<http://a/p>,<http://a/o>,-,-,<http://a/g>;"
                     "_:x,<http://a/p>,v,-,en,_:g;"
                     "<http://a/s>,<http://a/p>,<http://a/o>,-,-,-;"));
    // A graph label in N-Triples, and column types, are refused.
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, "<http://a/s> <http://a/p> <http://a/o> <http://a/g> .\n",
                       true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "source #3:1:6: graph label in N-Triples at byte 0") != nullptr);
    struct declared declared = {{FMT_TAG_INTEGER, FMT_TAG_NULL}};
    struct io_schema schema = {.n_columns = 2, .column = declared_column, .ctx = &declared};
    options = (struct io_options){.schema = &schema};
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, "", true) == CN_ERR_ARGUMENT);
}

static void nt_terms_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, nt_terms, failed);
}

CN_TEST(u_io_nt_terms)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, nt_terms_body, &test));
    io_test_stop(&test);
}

static void nt_reject(struct io_test *test, struct fixture *fix, int *failed)
{
    static const char *const reasons[] = {
        "relative IRI",       "literal not closed",      "predicate is not an IRI",
        "no '.' at the end of the statement", "bad language tag", "bad escape in a literal",
        "text after the statement's '.'",     "bad blank node label", "character not allowed in an IRI",
        "invalid UTF-8",      "character not allowed in an IRI", "bad escape in an IRI",
        "subject is not an IRI or a blank node"};
    static const char text[] = "<http://a/s> <http://a/p> <http://a/o> .\n"
                               "<rel> <http://a/p> <http://a/o> .\n"
                               "<http://a/s> <http://a/p> \"open .\n"
                               "<http://a/s> \"p\" <http://a/o> .\n"
                               "<http://a/s> <http://a/p> <http://a/o>\n"
                               "<http://a/s> <http://a/p> \"x\"@1a .\n"
                               "<http://a/s> <http://a/p> \"\\q\" .\n"
                               "<http://a/s> <http://a/p> <http://a/o> . x\n"
                               "_:-a <http://a/p> <http://a/o> .\n"
                               "<http://a/b c> <http://a/p> <http://a/o> .\n"
                               "<http://a/s> <http://a/p> \"\xC3\x28\" .\n"
                               "<http://a/\\u0020> <http://a/p> <http://a/o> .\n"
                               "<http://a/s> <http://a/p> <http://a/\\uD800> .\n"
                               "\"s\" <http://a/p> <http://a/o> .\n"
                               "<http://a/s> <http://a/p> <http://a/o> .\n";
    static struct memory_sink rejects;
    memset(&rejects, 0, sizeof(rejects));
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    struct io_options options = {.on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 13};
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, text, true) == CN_OK);
    CN_CHECK(text_is("<http://a/s>,<http://a/p>,<http://a/o>,-,-,-;<http://a/s>,<http://a/p>,<http://a/o>,-,-,-;"));
    static const char first[] = "3,2,41,\"relative IRI\",\"<rel> <http://a/p> <http://a/o> .\n\"\n";
    CN_CHECK(strncmp(rejects.text, first, sizeof(first) - 1) == 0);
    // One reject record per bad line, in line order.
    const char *at = rejects.text;
    for (uint32_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        char want[96];
        snprintf(want, sizeof(want), "3,%u,", i + 2);
        bool found = strncmp(at, want, strlen(want)) == 0 && strstr(at, reasons[i]) != nullptr;
        if (!found) printf("  reject %u: %.60s\n", i, at);
        CN_CHECK(found);
        const char *next = strstr(at, "\"\n3,");
        at = next != nullptr ? next + 2 : at + strlen(at);
    }
    options.reject_limit = 12;
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, text, true) == CN_ERR_IMPORT_LIMIT);
    // Without skip the first bad line stops the load, naming its line, term and byte.
    options = (struct io_options){0};
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, text, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(message_is(test, "source #3:2:1: relative IRI at byte 41: \"<rel> <http://a/p> <http://a/o> .\\x0A\"", 41));
}

static void nt_reject_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, nt_reject, failed);
}

CN_TEST(u_io_nt_reject)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, nt_reject_body, &test));
    io_test_stop(&test);
}

/* The content of a cell, inline or a temp large value of tag inner, into out; its length, UINT32_MAX on a mismatch. */
static uint32_t cell_content(struct fixture *fix, uint32_t col, uint32_t row, uint8_t inner, uint8_t *out,
                             uint32_t cap)
{
    val_ref cell;
    exec_cell_get(fix->batch.ptr, col, row, &cell);
    lob_loc loc;
    memcpy(&loc, cell.u.raw, sizeof(loc));
    if (cell.tag != FMT_TAG_LOB_REF || loc.lob.inner_tag != inner) return UINT32_MAX;
    struct val_reader content;
    if (val_reader_open(&content, &cell, &fix->ctx.run) != CN_OK) return UINT32_MAX;
    uint32_t got = 0;
    uint32_t piece = 0;
    cn_status status = CN_OK;
    while ((status = val_reader_read(&content, out + got, cap - got, &piece)) == CN_OK && piece > 0) got += piece;
    return status == CN_EOF ? got : UINT32_MAX;
}

static void nt_long(struct io_test *test, struct fixture *fix, int *failed)
{
    static char text[200000];
    static uint8_t value[140000];
    // A 2,000-byte IRI and a literal of 5,000 escapes in a short line; a 120,000-byte literal in a line past the
    // input area, after and before short lines.
    uint32_t pos = (uint32_t)snprintf(text, sizeof(text), "<http://a/");
    memset(text + pos, 'i', 2000);
    pos += 2000;
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "> <http://a/p> \"");
    for (uint32_t i = 0; i < 5000; i++) pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "\\u0041");
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "\" .\n<http://a/s> <http://a/p> \"");
    for (uint32_t i = 0; i < 120000; i++) text[pos++] = i % 1000 == 500 ? '\\' : (char)('a' + i % 26);
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "\" .\n<http://a/s> <http://a/p> \"end\" .\n");
    // The letter after each lone backslash becomes 't', so the escape is a tab.
    for (uint32_t i = 0; i < pos; i++)
        if (text[i] == '\\' && text[i + 1] != 'u') text[i + 1] = 't';
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = pos, .test = test};
    struct io_source src = source_of(&memory, true);
    struct io_reader reader;
    struct io_options options = {0};
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_NTRIPLES, &options, &src, nullptr) == CN_OK);
    uint32_t rows = 0;
    bool iri = false;
    bool escaped = false;
    bool long_line = false;
    for (cn_status status; (status = io_reader_next(&reader, fix->batch.ptr)) != CN_EOF;) {
        CN_CHECK(status == CN_OK);
        if (status != CN_OK) break;
        struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            val_ref seq;
            exec_cell_get(batch, 0, row, &seq);
            if (seq.u.i == 1) {
                uint32_t len = cell_content(fix, 1, row, FMT_TAG_IRI, value, sizeof(value));
                iri = len == 2009 && memcmp(value, "http://a/iii", 12) == 0 && value[len - 1] == 'i';
                len = cell_content(fix, 3, row, FMT_TAG_STRING, value, sizeof(value));
                escaped = len == 5000 && value[0] == 'A' && value[4999] == 'A';
            } else if (seq.u.i == 2) {
                uint32_t len = cell_content(fix, 3, row, FMT_TAG_STRING, value, sizeof(value));
                long_line = len == 120000 - 120 && value[0] == 'a' && value[500] == '\t' && value[501] == 'i';
            }
        }
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    io_reader_close(&reader);
    CN_CHECK(rows == 3 && iri && escaped && long_line);
    // A long line that is not a statement reaches the reject sink whole.
    static struct memory_sink rejects;
    memset(&rejects, 0, sizeof(rejects));
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    options = (struct io_options){.on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 1};
    memcpy(text, "<rel> <http://a/p> \"", 20);
    memset(text + 20, 'z', 60000);
    memcpy(text + 60020, "\" .\n<http://a/s> <http://a/p> \"ok\" .\n", 38);
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, text, true) == CN_OK && text_is("<http://a/s>,<http://a/p>,ok,-,-,-;"));
    CN_CHECK(strncmp(rejects.text, "3,1,0,\"relative IRI\",\"<rel>", 27) == 0 && rejects.len > 60020);
    // Many short lines across batches, the reader parked and unparked between them.
    pos = 0;
    for (uint32_t i = 0; i < 4000; i++)
        pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "<http://a/s%u> <http://a/p> \"%u\" .\n", i, i);
    memory = (struct memory_source){.bytes = (const uint8_t *)text, .len = pos, .test = test};
    src = source_of(&memory, true);
    options = (struct io_options){0};
    uint64_t seq_sum = 0;
    uint32_t batches = 0;
    rows = 0;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_NTRIPLES, &options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_park(&reader);
        if (status == CN_OK) status = io_reader_unpark(&reader);
        if (status == CN_OK) status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            val_ref seq;
            exec_cell_get(batch, 0, row, &seq);
            seq_sum += (uint64_t)seq.u.i;
        }
        batches++;
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    io_reader_close(&reader);
    CN_CHECK(status == CN_EOF && rows == 4000 && seq_sum == 4000ull * 4001 / 2 && batches > 1);
}

static void nt_long_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, nt_long, failed);
}

CN_TEST(u_io_nt_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, nt_long_body, &test));
    io_test_stop(&test);
}

static void nt_rdf12(struct io_test *test, struct fixture *fix, int *failed)
{
    // Refused by name even when bad lines are skipped.
    static struct memory_sink rejects;
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    struct io_options options = {.on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 10};
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options,
                       "<http://a/s> <http://a/p> <<( <http://a/s> <http://a/p> <http://a/o> )>> .\n",
                       true) == CN_ERR_UNSUPPORTED_RDF12);
    CN_CHECK(strstr(test->base.error.message, "source #3:1:3: RDF 1.2 triple terms are not available") != nullptr);
    CN_CHECK(read_text(fix, IO_FMT_NTRIPLES, &options, "<http://a/s> <http://a/p> \"x\"@en--ltr .\n", true) ==
             CN_ERR_UNSUPPORTED_RDF12);
    CN_CHECK(strstr(test->base.error.message, "RDF 1.2 base directions are not available") != nullptr);
    CN_CHECK(rejects.len == 0);
}

static void nt_rdf12_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, nt_rdf12, failed);
}

CN_TEST(u_io_nt_rdf12_refused)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, nt_rdf12_body, &test));
    io_test_stop(&test);
}

static void ttl_terms(struct io_test *test, struct fixture *fix, int *failed)
{
    struct io_options options = {.base_iri = base_src_slice(&(cn_slice){(const uint8_t *)"http://b/doc", 12})};
    static const char text[] = "@prefix ex: <http://a/> .\n"
                               "ex:s a ex:C ; ex:p \"v\"@EN, 'w', \"\"\"l\n\"q\" \"\"\", 42, -1.5, 2e3, true ;\n"
                               "  ex:q <rel>, <../up#f> ; .\n"
                               "@base <x/y/> .\n"
                               "PREFIX e2: <z> BASE <http://c/> e2:s e2:p <o>, ex:a\\.b%20c,\"7\"^^ex:t .\n"
                               "_:x ex:p [ ex:q ex:r ; ex:q [] ], ( 1 ( ) ), () .\n"
                               "[ ex:p ex:o ] .\n";
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options, text, true) == CN_OK);
    // The blank nodes a statement makes are named from its offset: 0xFF, the offset, '.', their order.
    char want[2048];
    uint64_t list = (uint64_t)(strstr(text, "_:x ex:p [") - text) - 1;
    uint64_t alone = (uint64_t)(strstr(text, "[ ex:p ex:o ]") - text) - 1;
    snprintf(want, sizeof want,
             "<http://a/s>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>,<http://a/C>,-,-,-;"
             "<http://a/s>,<http://a/p>,v,-,en,-;"
             "<http://a/s>,<http://a/p>,w,-,-,-;"
             "<http://a/s>,<http://a/p>,l\n\"q\" ,-,-,-;"
             "<http://a/s>,<http://a/p>,42,<http://www.w3.org/2001/XMLSchema#integer>,-,-;"
             "<http://a/s>,<http://a/p>,-1.5,<http://www.w3.org/2001/XMLSchema#decimal>,-,-;"
             "<http://a/s>,<http://a/p>,2e3,<http://www.w3.org/2001/XMLSchema#double>,-,-;"
             "<http://a/s>,<http://a/p>,true,<http://www.w3.org/2001/XMLSchema#boolean>,-,-;"
             "<http://a/s>,<http://a/q>,<http://b/rel>,-,-,-;"
             "<http://a/s>,<http://a/q>,<http://b/up#f>,-,-,-;"
             "<http://b/x/y/zs>,<http://b/x/y/zp>,<http://c/o>,-,-,-;"
             "<http://b/x/y/zs>,<http://b/x/y/zp>,<http://a/a.b%%20c>,-,-,-;"
             "<http://b/x/y/zs>,<http://b/x/y/zp>,7,<http://a/t>,-,-;"
             "_:x,<http://a/p>,_:\xFF%llu.0,-,-,-;"
             "_:\xFF%llu.0,<http://a/q>,<http://a/r>,-,-,-;"
             "_:\xFF%llu.0,<http://a/q>,_:\xFF%llu.1,-,-,-;"
             "_:x,<http://a/p>,_:\xFF%llu.2,-,-,-;"
             "_:\xFF%llu.2,<http://www.w3.org/1999/02/22-rdf-syntax-ns#first>,1,<http://www.w3.org/2001/XMLSchema#integer>,-,-;"
             "_:\xFF%llu.2,<http://www.w3.org/1999/02/22-rdf-syntax-ns#rest>,_:\xFF%llu.3,-,-,-;"
             "_:\xFF%llu.3,<http://www.w3.org/1999/02/22-rdf-syntax-ns#first>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#nil>,-,-,-;"
             "_:\xFF%llu.3,<http://www.w3.org/1999/02/22-rdf-syntax-ns#rest>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#nil>,-,-,-;"
             "_:x,<http://a/p>,<http://www.w3.org/1999/02/22-rdf-syntax-ns#nil>,-,-,-;"
             "_:\xFF%llu.0,<http://a/p>,<http://a/o>,-,-,-;",
             (unsigned long long)list, (unsigned long long)list, (unsigned long long)list, (unsigned long long)list,
             (unsigned long long)list, (unsigned long long)list, (unsigned long long)list, (unsigned long long)list,
             (unsigned long long)list, (unsigned long long)list, (unsigned long long)alone);
    CN_CHECK(text_is(want));
    // Each row's sequence is its triple's ordinal; the columns are those of N-Quads, over a stream too.
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = sizeof(text) - 1, .test = test};
    struct io_source stream = source_of(&memory, false);
    struct io_reader reader;
    val_ref first = {0}, last = {0};
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_TURTLE, &options, &stream, nullptr) == CN_OK &&
             io_reader_next(&reader, fix->batch.ptr) == CN_OK && nt_schema_is(&reader));
    struct exec_batch *batch = fix->batch.ptr;
    exec_cell_get(batch, 0, 0, &first);
    exec_cell_get(batch, 0, batch->rows - 1, &last);
    CN_CHECK(batch->rows == 23 && first.u.i == 1 && last.u.i == 23);
    exec_batch_unref(fix->ctx.lobs, batch);
    io_reader_close(&reader);
    // A relative base_iri is refused; a relative IRI with no base fails its statement.
    options.base_iri = base_src_slice(&(cn_slice){(const uint8_t *)"rel/", 4});
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options, "", true) == CN_ERR_ARGUMENT);
    options = (struct io_options){0};
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options, "<s> <http://a/p> <http://a/o> .\n", true) ==
             CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(message_is(test, "source #3:1: relative IRI with no base IRI at byte 0: \"<s> <http://a/p> <http://a/o> .\"", 0));
}

static void ttl_terms_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, ttl_terms, failed);
}

CN_TEST(u_io_ttl_terms)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ttl_terms_body, &test));
    io_test_stop(&test);
}

/* An RDF graph read by one of the readers: each row's six cells, a blank node as its label's number. */
enum : uint32_t { RDF_ROWS = 1024, RDF_POOL = 1u << 20, RDF_BLANKS = 512 };
struct rdf_cell {
    uint32_t off, len;
    uint8_t tag;
};
struct rdf_graph {
    struct rdf_cell cells[RDF_ROWS][IO_NT_COLS];
    uint32_t rows, used, blanks;
    char pool[RDF_POOL];
};

static bool cell_bytes(struct fixture *fix, const val_ref *cell, struct rdf_graph *graph, struct rdf_cell *out)
{
    out->tag = cell->tag;
    out->off = graph->used;
    out->len = 0;
    if (cell->tag == FMT_TAG_NULL) return true;
    if (cell->tag != FMT_TAG_LOB_REF) {
        if (cell->u.s.len > RDF_POOL - graph->used) return false;
        memcpy(graph->pool + graph->used, cell->u.s.ptr, cell->u.s.len);
        out->len = (uint32_t)cell->u.s.len;
    } else {
        lob_loc loc;
        memcpy(&loc, cell->u.raw, sizeof(loc));
        out->tag = loc.lob.inner_tag;
        struct val_reader content;
        if (val_reader_open(&content, cell, &fix->ctx.run) != CN_OK) return false;
        uint32_t piece = 0;
        cn_status status = CN_OK;
        while ((status = val_reader_read(&content, (uint8_t *)graph->pool + graph->used + out->len,
                                         RDF_POOL - graph->used - out->len, &piece)) == CN_OK &&
               piece > 0)
            out->len += piece;
        if (status != CN_EOF) return false;
    }
    if (out->tag != FMT_TAG_BYTES) {
        graph->used += out->len;
        return true;
    }
    // A blank node: the number of its label, the first seen being 0.
    for (uint32_t r = 0; r <= graph->rows; r++)
        for (uint32_t c = 0; c < IO_NT_COLS; c++) {
            const struct rdf_cell *seen = &graph->cells[r][c];
            if (r == graph->rows && seen == out) break;
            if (seen->tag == FMT_TAG_BYTES && seen->len == out->len &&
                memcmp(graph->pool + seen->off, graph->pool + graph->used, out->len) == 0) {
                out->off = seen->off;
                out->len = seen->len;
                out->tag = FMT_TAG_BYTES;
                return true;
            }
        }
    graph->used += out->len;
    return true;
}

/* The file at path through the reader into graph, rows the same as one before dropped. */
static cn_status graph_read(struct fixture *fix, uint8_t format, const char *base, const char *path,
                            struct rdf_graph *graph)
{
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return CN_ERR_IO;
    size_t len = fread(g_file, 1, FILE_MAX, file);
    fclose(file);
    graph->rows = graph->used = 0;
    struct io_options options = {.base_iri = base_src_slice(&(cn_slice){(const uint8_t *)base, strlen(base)})};
    struct memory_source memory = {.bytes = g_file, .len = len, .test = fix->test};
    struct io_source src = source_of(&memory, true);
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, format, &options, &src, nullptr);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows && status == CN_OK; row++) {
            if (graph->rows == RDF_ROWS) status = CN_ERR_IMPORT_LIMIT;
            for (uint32_t col = 0; col < IO_NT_COLS && status == CN_OK; col++) {
                val_ref cell;
                exec_cell_get(batch, col + 1, row, &cell);
                if (!cell_bytes(fix, &cell, graph, &graph->cells[graph->rows][col])) status = CN_ERR_IMPORT_LIMIT;
            }
            bool repeated = false;
            for (uint32_t r = 0; status == CN_OK && r < graph->rows && !repeated; r++) {
                repeated = true;
                for (uint32_t c = 0; c < IO_NT_COLS && repeated; c++) {
                    const struct rdf_cell *a = &graph->cells[r][c], *b = &graph->cells[graph->rows][c];
                    repeated = a->tag == b->tag && a->len == b->len &&
                               memcmp(graph->pool + a->off, graph->pool + b->off, a->len) == 0;
                }
            }
            if (status == CN_OK && !repeated) graph->rows++;
        }
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    io_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

/* Blank node labels are their offsets in the pool, so a map pairs offsets. */
struct iso {
    const struct rdf_graph *a, *b;
    uint32_t from[RDF_BLANKS], to[RDF_BLANKS];
    uint32_t n_pairs;
    bool used[RDF_ROWS];
    uint64_t steps;
};

static bool cell_match(struct iso *iso, const struct rdf_cell *x, const struct rdf_cell *y, uint32_t *added)
{
    if (x->tag != y->tag) return false;
    if (x->tag != FMT_TAG_BYTES)
        return x->len == y->len && memcmp(iso->a->pool + x->off, iso->b->pool + y->off, x->len) == 0;
    for (uint32_t i = 0; i < iso->n_pairs; i++)
        if (iso->from[i] == x->off || iso->to[i] == y->off) return iso->from[i] == x->off && iso->to[i] == y->off;
    if (iso->n_pairs == RDF_BLANKS) return false;
    iso->from[iso->n_pairs] = x->off;
    iso->to[iso->n_pairs++] = y->off;
    (*added)++;
    return true;
}

/* Row i of a onward matched to unused rows of b, the blank node pairs kept consistent. */
static bool iso_from(struct iso *iso, uint32_t i)
{
    if (i == iso->a->rows) return true;
    for (uint32_t j = 0; j < iso->b->rows; j++) {
        if (iso->used[j] || ++iso->steps > 5000000) continue;
        uint32_t added = 0;
        bool same = true;
        for (uint32_t c = 0; c < IO_NT_COLS && same; c++)
            same = cell_match(iso, &iso->a->cells[i][c], &iso->b->cells[j][c], &added);
        if (same) {
            iso->used[j] = true;
            if (iso_from(iso, i + 1)) return true;
            iso->used[j] = false;
        }
        iso->n_pairs -= added;
    }
    return false;
}

static bool isomorphic(const struct rdf_graph *a, const struct rdf_graph *b)
{
    static struct iso iso;
    memset(&iso, 0, sizeof iso);
    iso.a = a;
    iso.b = b;
    return a->rows == b->rows && iso_from(&iso, 0);
}

/* Every case of a W3C suite list: + reads, - fails, = reads the graph its N-Triples or N-Quads file holds. */
static uint32_t w3c_suite(struct fixture *fix, const char *list_path, uint8_t format, uint8_t expected)
{
    static struct rdf_graph got, want;
    static char line[4096];
    FILE *list = fopen(list_path, "rb");
    uint32_t failures = 0, cases = 0;
    if (list == nullptr) return 1;
    while (fgets(line, sizeof line, list) != nullptr) {
        char *fields[5] = {line};
        for (uint32_t i = 1; i < 5 && fields[i - 1] != nullptr; i++) {
            fields[i] = strchr(fields[i - 1], '\t');
            if (fields[i] != nullptr) *fields[i]++ = '\0';
        }
        if (fields[4] == nullptr) continue;
        fields[4][strcspn(fields[4], "\r\n")] = '\0';
        cases++;
        cn_status status = graph_read(fix, format, fields[3], fields[1], &got);
        bool ok = fields[0][0] == '-' ? status == CN_ERR_IMPORT_CORRUPT || status == CN_ERR_UNSUPPORTED_RDF12
                                      : status == CN_OK;
        if (ok && fields[0][0] == '=') {
            ok = graph_read(fix, expected, fields[3], fields[2], &want) == CN_OK && isomorphic(&got, &want);
            if (!ok) printf("  %s: %u rows, %u expected\n", fields[4], got.rows, want.rows);
        } else if (!ok) {
            printf("  %s: status %d %s\n", fields[4], status, fix->test->base.error.message);
        }
        failures += ok ? 0 : 1;
    }
    fclose(list);
    return cases == 0 ? 1 : failures;
}

static void ttl_w3c(struct io_test *, struct fixture *fix, int *failed)
{
#ifdef CN_W3C_TURTLE_LIST
    CN_CHECK(w3c_suite(fix, CN_W3C_TURTLE_LIST, IO_FMT_TURTLE, IO_FMT_NTRIPLES) == 0);
    CN_CHECK(w3c_suite(fix, CN_W3C_TRIG_LIST, IO_FMT_TRIG, IO_FMT_NQUADS) == 0);
    CN_CHECK(w3c_suite(fix, CN_W3C_NTRIPLES_LIST, IO_FMT_NTRIPLES, IO_FMT_NTRIPLES) == 0);
    CN_CHECK(w3c_suite(fix, CN_W3C_NQUADS_LIST, IO_FMT_NQUADS, IO_FMT_NQUADS) == 0);
#else
    (void)fix;
    (void)failed;
#endif
}

static void ttl_w3c_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, ttl_w3c, failed);
}

CN_TEST(u_io_ttl_w3c)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ttl_w3c_body, &test));
    io_test_stop(&test);
}

static void ttl_reject(struct io_test *test, struct fixture *fix, int *failed)
{
    static const char *const reasons[] = {"prefix not declared",
                                          "expected an IRI, a prefixed name or a blank node",
                                          "no '.' at the end of the statement",
                                          "a literal cannot be a subject",
                                          "character not allowed in an IRI",
                                          "a graph in Turtle",
                                          "no '.' at the end of the statement"};
    static const uint32_t rows[] = {3, 4, 5, 6, 7, 8, 8};
    static const char text[] = "@prefix ex: <http://a/> .\n"
                               "ex:s ex:p ex:o .\n"
                               "ex:s ex:p und:o .\n"
                               "ex:s \"p\" ex:o .\n"
                               "ex:s ex:p ex:o ex:x .\n"
                               "\"s\" ex:p ex:o .\n"
                               "ex:s ex:p <http://a/b c> .\n"
                               "{ ex:s ex:p ex:o }\n"
                               "ex:s ex:p ex:o2 .\n";
    static struct memory_sink rejects;
    memset(&rejects, 0, sizeof(rejects));
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    struct io_options options = {.on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 7};
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options, text, true) == CN_OK);
    CN_CHECK(text_is("<http://a/s>,<http://a/p>,<http://a/o>,-,-,-;<http://a/s>,<http://a/p>,<http://a/o2>,-,-,-;"));
    // One reject record per bad statement, with the line it starts on.
    const char *at = rejects.text;
    for (uint32_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        char want[96];
        snprintf(want, sizeof(want), "3,%u,", rows[i]);
        bool found = strncmp(at, want, strlen(want)) == 0 && strstr(at, reasons[i]) != nullptr;
        if (!found) printf("  reject %u: %.80s\n", i, at);
        CN_CHECK(found);
        const char *next = strstr(at, "\"\n3,");
        at = next != nullptr ? next + 2 : at + strlen(at);
    }
    options.reject_limit = 6;
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options, text, true) == CN_ERR_IMPORT_LIMIT);
    // Without skip the first bad statement stops the load, naming its line and byte.
    options = (struct io_options){0};
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options, text, true) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(message_is(test, "source #3:3: prefix not declared at byte 42: \"\\x0Aex:s ex:p und:o .\"", 42));
    // RDF 1.2 syntax is refused by name, also when bad statements are skipped.
    options = (struct io_options){.on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 10};
    rejects.len = 0;
    CN_CHECK(read_text(fix, IO_FMT_TURTLE, &options,
                       "<http://a/s> <http://a/p> <<( <http://a/s> <http://a/p> <http://a/o> )>> .\n",
                       true) == CN_ERR_UNSUPPORTED_RDF12);
    CN_CHECK(strstr(test->base.error.message, "source #3:1: RDF 1.2 triple terms are not available") != nullptr);
    CN_CHECK(read_text(fix, IO_FMT_TRIG, &options, "<http://a/s> <http://a/p> \"x\"@en--ltr .\n", true) ==
             CN_ERR_UNSUPPORTED_RDF12);
    CN_CHECK(strstr(test->base.error.message, "RDF 1.2 base directions are not available") != nullptr);
    CN_CHECK(rejects.len == 0);
}

static void ttl_reject_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, ttl_reject, failed);
}

CN_TEST(u_io_ttl_reject)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ttl_reject_body, &test));
    io_test_stop(&test);
}

/* The text read through batches, parked and unparked before each: rows, the sum of their sequences and of the
 * integer objects, and whether every subject is <http://a/s>. */
struct ttl_totals {
    uint64_t rows, seq_sum, value_sum, batches;
    bool subjects;
};

static cn_status ttl_totals(struct fixture *fix, const char *text, uint64_t len, bool seekable, struct ttl_totals *out)
{
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = len, .test = fix->test};
    struct io_source src = source_of(&memory, seekable);
    struct io_options options = {0};
    struct io_reader reader;
    *out = (struct ttl_totals){.subjects = true};
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_TURTLE, &options, &src, nullptr);
    while (status == CN_OK) {
        if (seekable) status = io_reader_park(&reader);
        if (status == CN_OK && seekable) status = io_reader_unpark(&reader);
        if (status == CN_OK) status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, out->rows++) {
            val_ref seq, subject, value;
            exec_cell_get(batch, 0, row, &seq);
            exec_cell_get(batch, 1, row, &subject);
            exec_cell_get(batch, 3, row, &value);
            out->seq_sum += (uint64_t)seq.u.i;
            out->subjects = out->subjects && subject.tag == FMT_TAG_IRI && subject.u.s.len == 10 &&
                            memcmp(subject.u.s.ptr, "http://a/s", 10) == 0;
            uint64_t number = 0;
            for (uint64_t i = 0; value.tag == FMT_TAG_STRING && i < value.u.s.len; i++)
                number = number * 10 + (uint64_t)(value.u.s.ptr[i] - '0');
            out->value_sum += number;
        }
        out->batches++;
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    io_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static void ttl_long(struct io_test *test, struct fixture *fix, int *failed)
{
    static char text[400000];
    static uint8_t value[8000];
    // 3,000 objects in a statement the input area holds, then 20,000 in one past it, each cut by full batches.
    for (uint32_t n = 3000; n <= 20000; n += 17000) {
        uint32_t pos = (uint32_t)snprintf(text, sizeof(text), "@prefix ex: <http://a/> .\nex:s ex:p 1");
        for (uint32_t i = 2; i <= n; i++) pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, ",\n %u", i);
        pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, " .\nex:s ex:q 0 .\n");
        for (uint32_t seekable = 0; seekable < 2; seekable++) {
            struct ttl_totals totals;
            CN_CHECK(ttl_totals(fix, text, pos, seekable == 1, &totals) == CN_OK);
            uint64_t rows = n + 1;
            CN_CHECK(totals.rows == rows && totals.seq_sum == rows * (rows + 1) / 2 &&
                     totals.value_sum == (uint64_t)n * (n + 1) / 2 && totals.subjects && totals.batches > 2);
        }
    }
    // Terms past 1,000 bytes: a long literal, a prefixed name whose IRI is long, a relative IRI resolved long.
    uint32_t pos = (uint32_t)snprintf(text, sizeof(text), "@prefix ex: <http://a/");
    memset(text + pos, 'p', 900);
    pos += 900;
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "/> .\n@base <http://b/");
    memset(text + pos, 'b', 1000);
    pos += 1000;
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "/> .\n<s> ex:");
    memset(text + pos, 'l', 200);
    pos += 200;
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, " '''");
    memset(text + pos, 'v', 5000);
    pos += 5000;
    pos += (uint32_t)snprintf(text + pos, sizeof(text) - pos, "''' .\n");
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = pos, .test = test};
    struct io_source src = source_of(&memory, true);
    struct io_options options = {0};
    struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_TURTLE, &options, &src, nullptr) == CN_OK &&
             io_reader_next(&reader, fix->batch.ptr) == CN_OK);
    uint32_t subject = cell_content(fix, 1, 0, FMT_TAG_IRI, value, sizeof(value));
    CN_CHECK(subject == 1011 && memcmp(value, "http://b/bbb", 12) == 0 && value[subject - 1] == 's');
    uint32_t predicate = cell_content(fix, 2, 0, FMT_TAG_IRI, value, sizeof(value));
    CN_CHECK(predicate == 910 + 200 && value[909] == '/' && value[910] == 'l');
    CN_CHECK(cell_content(fix, 3, 0, FMT_TAG_STRING, value, sizeof(value)) == 5000 && value[4999] == 'v');
    exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    io_reader_close(&reader);
}

static void ttl_long_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, ttl_long, failed);
}

CN_TEST(u_io_ttl_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, ttl_long_body, &test));
    io_test_stop(&test);
}

static void trig_graphs(struct io_test *test, struct fixture *fix, int *failed)
{
    struct io_options options = {0};
    static const char text[] = "@prefix ex: <http://a/> .\n"
                               "ex:s ex:p ex:o .\n"
                               "ex:g1 { ex:s ex:p ex:o1 . ex:s ex:p ex:o2 }\n"
                               "GRAPH ex:g2 { ex:s ex:p ex:o3 . }\n"
                               "{ ex:s ex:p ex:o4 }\n"
                               "_:b { ex:s ex:p ex:o5 }\n"
                               "[] {}\n";
    CN_CHECK(read_text(fix, IO_FMT_TRIG, &options, text, true) == CN_OK);
    CN_CHECK(text_is("<http://a/s>,<http://a/p>,<http://a/o>,-,-,-;"
                     "<http://a/s>,<http://a/p>,<http://a/o1>,-,-,<http://a/g1>;"
                     "<http://a/s>,<http://a/p>,<http://a/o2>,-,-,<http://a/g1>;"
                     "<http://a/s>,<http://a/p>,<http://a/o3>,-,-,<http://a/g2>;"
                     "<http://a/s>,<http://a/p>,<http://a/o4>,-,-,-;"
                     "<http://a/s>,<http://a/p>,<http://a/o5>,-,-,_:b;"));
    static const char *const bad[][2] = {
        {"<http://a/s> <http://a/p> <http://a/o> .\n}\n", "'}' outside a graph"},
        {"<http://a/g> { <http://a/s> <http://a/p> <http://a/o> .\n", "the source ends inside a graph"},
        {"<http://a/g> { <http://a/h> { } }\n", "a graph inside a graph"},
        {"<http://a/g> { @prefix ex: <http://a/> . }\n", "a directive inside a graph"},
        {"GRAPH ( <http://a/x> ) { }\n", "a graph is named by an IRI or a blank node"},
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        bool refused = read_text(fix, IO_FMT_TRIG, &options, bad[i][0], true) == CN_ERR_IMPORT_CORRUPT &&
                       strstr(test->base.error.message, bad[i][1]) != nullptr;
        if (!refused) printf("  %s: %s\n", bad[i][0], test->base.error.message);
        CN_CHECK(refused);
    }
}

static void trig_graphs_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, trig_graphs, failed);
}

CN_TEST(u_io_trig_graphs)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, trig_graphs_body, &test));
    io_test_stop(&test);
}

/* JSON Lines rows as "cell,cell;": like row_text, with L, M and D for a list, a map and a decimal, date for a date. */
static void jsonl_text(struct exec_batch *batch, char *out, size_t cap, size_t *len)
{
    for (uint32_t row = 0; row < batch->rows; row++)
        for (uint32_t col = 1; col < batch->n_cols; col++) {
            val_ref value;
            exec_cell_get(batch, col, row, &value);
            const char *sep = col + 1 == batch->n_cols ? ";" : ",";
            const char *word = value.tag == FMT_TAG_LIST      ? "L"
                               : value.tag == FMT_TAG_MAP     ? "M"
                               : value.tag == FMT_TAG_DECIMAL ? "D"
                               : value.tag == FMT_TAG_DATE    ? "date"
                               : value.tag == FMT_TAG_TRUE    ? "t"
                               : value.tag == FMT_TAG_FALSE   ? "f"
                               : value.tag == FMT_TAG_NULL    ? "-"
                                                              : nullptr;
            int n = word != nullptr                ? snprintf(out + *len, cap - *len, "%s%s", word, sep)
                    : value.tag == FMT_TAG_INTEGER ? snprintf(out + *len, cap - *len, "%lld%s", (long long)value.u.i, sep)
                    : value.tag == FMT_TAG_FLOAT   ? snprintf(out + *len, cap - *len, "%g%s", value.u.f, sep)
                    : value.tag == FMT_TAG_STRING  ? snprintf(out + *len, cap - *len, "%.*s%s", (int)value.u.s.len,
                                                              (const char *)value.u.s.ptr, sep)
                                                   : snprintf(out + *len, cap - *len, "?%s", sep);
            if (n > 0 && (size_t)n < cap - *len) *len += (size_t)n;
        }
}

/* A JSON text in format through a reader into g_text, and its schema's names as "name:tag,name:tag"; the status that
 * ended it. */
static cn_status json_read(struct fixture *fix, uint8_t format, const struct io_options *options, const char *text,
                           bool seekable, char *names, size_t names_cap)
{
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = strlen(text), .test = fix->test};
    struct io_source src = source_of(&memory, seekable);
    struct io_reader reader;
    size_t len = 0;
    g_text[0] = '\0';
    names[0] = '\0';
    cn_status status = io_reader_open(&reader, &fix->ctx, format, options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        jsonl_text(fix->batch.ptr, g_text, TEXT_MAX, &len);
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
        struct io_schema schema;
        size_t at = 0;
        if (io_reader_schema(&reader, &schema) != CN_OK) continue;
        for (uint64_t i = 0; i < schema.n_columns; i++) {
            struct io_column column;
            if (schema.column(schema.ctx, i, &column) != CN_OK) continue;
            int n = snprintf(names + at, names_cap - at, "%s%.*s:%u", i == 0 ? "" : ",", (int)column.name.len,
                             (const char *)column.name.ptr, column.tag);
            if (n > 0 && (size_t)n < names_cap - at) at += (size_t)n;
        }
    }
    io_reader_close(&reader);
    return status == CN_EOF ? CN_OK : status;
}

static bool names_are(const char *names, const char *want)
{
    if (strcmp(names, want) == 0) return true;
    printf("  names: got \"%s\" want \"%s\"\n", names, want);
    return false;
}

static void jsonl_rows(struct io_test *test, struct fixture *fix, int *failed)
{
    char names[256];
    struct io_options options = {0};
    // Columns are the keys of the sample in first-seen order; each value keeps its JSON type.
    static const char text[] = "{\"id\":1,\"name\":\"a\",\"score\":1.5,\"ok\":true,\"tags\":[\"x\",\"y\"],\"m\":{\"k\":null}}\n"
                               "{\"name\":\"b\\u00e9\",\"id\":2}\r\n"
                               "\n"
                               "  {\"id\":3,\"extra\":null}  \n"
                               "{\"id\":9223372036854775808,\"score\":-0}";
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, text, true, names, sizeof names) == CN_OK);
    CN_CHECK(text_is("1,a,1.5,t,L,M,-;2,b\xC3\xA9,-,-,-,-,-;3,-,-,-,-,-,-;D,-,0,-,-,-,-;"));
    CN_CHECK(names_are(names, "id:0,name:0,score:0,ok:0,tags:0,m:0,extra:0"));
    // Each row's sequence is its line.
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = sizeof(text) - 1, .test = test};
    struct io_source src = source_of(&memory, true);
    struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_JSONL, &options, &src, nullptr) == CN_OK &&
             io_reader_next(&reader, fix->batch.ptr) == CN_OK);
    struct exec_batch *batch = fix->batch.ptr;
    val_ref seq[4] = {0};
    for (uint32_t i = 0; i < 4 && i < batch->rows; i++) exec_cell_get(batch, 0, i, &seq[i]);
    CN_CHECK(batch->rows == 4 && seq[0].u.i == 1 && seq[1].u.i == 2 && seq[2].u.i == 4 && seq[3].u.i == 5);
    exec_batch_unref(fix->ctx.lobs, batch);
    io_reader_close(&reader);
    // A source that ends with an empty read instead of CN_EOF still ends.
    memory.quiet_end = true;
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_JSONL, &options, &src, nullptr) == CN_OK);
    uint32_t quiet_rows = 0;
    cn_status quiet = CN_OK;
    while ((quiet = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        quiet_rows += batch->rows;
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    io_reader_close(&reader);
    CN_CHECK(quiet == CN_EOF && quiet_rows == 4);
    // A key past the sample is not a column; an empty file has none.
    static char late[64 * 1100];
    size_t n = 0;
    for (uint32_t i = 0; i < 1100; i++) n += (size_t)snprintf(late + n, sizeof late - n, "{\"a\":%u}\n", i);
    snprintf(late + n, sizeof late - n, "{\"b\":1}\n");
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, late, true, names, sizeof names) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "source #3:1101: a key that is not a column") != nullptr);
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, "", true, names, sizeof names) == CN_OK && text_is("") && names_are(names, ""));
    // Sampling reads the source twice: a stream needs a schema, which then fixes the columns.
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, text, false, names, sizeof names) == CN_ERR_ARGUMENT);
}

static void jsonl_rows_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, jsonl_rows, failed);
}

CN_TEST(u_io_jsonl_rows)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, jsonl_rows_body, &test));
    io_test_stop(&test);
}

static cn_status jsonl_declared_column(void *, uint64_t index, struct io_column *out)
{
    static const char *const names[] = {"id", "at", "f", "s", "b", "any"};
    static const uint8_t tags[] = {FMT_TAG_INTEGER, FMT_TAG_DATE, FMT_TAG_FLOAT, FMT_TAG_STRING, FMT_TAG_FALSE, 0};
    *out = (struct io_column){.name = {(const uint8_t *)names[index], strlen(names[index])}, .tag = tags[index]};
    return CN_OK;
}

static void jsonl_declared(struct io_test *test, struct fixture *fix, int *failed)
{
    static const char *const reasons[] = {
        "not an integer",       "not a date",       "not a string", "a key that is not a column",
        "a line that is not a JSON object", "text after the JSON value", "repeated key", "object key expected",
        "number out of range",  "not a float"};
    static const char line1[] = "{\"id\":1,\"at\":\"2024-01-02\",\"f\":3,\"s\":\"x\",\"b\":false,\"any\":[1]}\n";
    static const char text[] = "{\"id\":1,\"at\":\"2024-01-02\",\"f\":3,\"s\":\"x\",\"b\":false,\"any\":[1]}\n"
                               "{\"id\":1.5}\n"
                               "{\"at\":\"nope\"}\n"
                               "{\"s\":5}\n"
                               "{\"zz\":1}\n"
                               "[1]\n"
                               "{\"id\":1} x\n"
                               "{\"id\":1,\"id\":2}\n"
                               "{bad\n"
                               "{\"f\":1e400}\n"
                               "{\"id\":2,\"f\":\"1\"}\n"
                               "{\"id\":3,\"b\":null}\n";
    char names[256];
    struct io_schema schema = {.n_columns = 6, .column = jsonl_declared_column};
    static struct memory_sink rejects;
    memset(&rejects, 0, sizeof(rejects));
    struct io_sink sink = {.write = memory_write, .ctx = &rejects};
    struct io_options options = {.schema = &schema, .on_error = IO_ON_ERROR_SKIP, .reject = &sink, .reject_limit = 10};
    // Declared columns need no sample, so a stream reads.
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, text, false, names, sizeof names) == CN_OK);
    CN_CHECK(text_is("1,date,3,x,f,L;3,-,-,-,-,-;"));
    CN_CHECK(names_are(names, "id:3,at:12,f:4,s:5,b:2,any:0"));
    const char *at = rejects.text;
    for (uint32_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
        char want[16];
        snprintf(want, sizeof(want), "3,%u,", i + 2);
        bool found = strncmp(at, want, strlen(want)) == 0 && strstr(at, reasons[i]) != nullptr;
        if (!found) printf("  reject %u: %.60s\n", i, at);
        CN_CHECK(found);
        const char *next = strstr(at, "\n3,");
        at = next != nullptr ? next + 1 : at + strlen(at);
    }
    options.reject_limit = 9;
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, text, false, names, sizeof names) == CN_ERR_IMPORT_LIMIT);
    // Without skip the first bad line stops the read, naming its line, column and the value's byte.
    options = (struct io_options){.schema = &schema};
    CN_CHECK(json_read(fix, IO_FMT_JSONL, &options, text, false, names, sizeof names) == CN_ERR_IMPORT_CORRUPT);
    char want[96];
    snprintf(want, sizeof(want), "source #3:2:1: not an integer at byte %zu", sizeof(line1) - 1 + 6);
    CN_CHECK(strstr(test->base.error.message, want) != nullptr);
}

static void jsonl_declared_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, jsonl_declared, failed);
}

CN_TEST(u_io_jsonl_declared)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, jsonl_declared_body, &test));
    io_test_stop(&test);
}

static void jsonl_long(struct io_test *test, struct fixture *fix, int *failed)
{
    enum : uint32_t { LONG = 70000, ITEMS = 300 };
    static char text[LONG + ITEMS * 8 + 256];
    static uint8_t value[LONG + 16];
    // The first line passes the input area: it is sampled and read through temp, its long values temp large values.
    size_t n = (size_t)snprintf(text, sizeof text, "{\"id\":1,\"text\":\"");
    memset(text + n, 'a', LONG);
    n += LONG;
    n += (size_t)snprintf(text + n, sizeof text - n, "\",\"list\":[");
    for (uint32_t i = 0; i < ITEMS; i++) n += (size_t)snprintf(text + n, sizeof text - n, "%s\"abcd\"", i ? "," : "");
    n += (size_t)snprintf(text + n, sizeof text - n, "]}\n{\"id\":2,\"text\":\"s\",\"list\":[]}\n");
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = n, .test = test};
    struct io_source src = source_of(&memory, true);
    struct io_options options = {0};
    struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix->ctx, IO_FMT_JSONL, &options, &src, nullptr) == CN_OK);
    uint32_t rows = 0;
    for (cn_status status; (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK;) {
        struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            val_ref id, list;
            exec_cell_get(batch, 1, row, &id);
            exec_cell_get(batch, 3, row, &list);
            CN_CHECK(id.tag == FMT_TAG_INTEGER && id.u.i == rows + 1);
            if (rows == 0) {
                CN_CHECK(cell_content(fix, 2, row, FMT_TAG_STRING, value, sizeof value) == LONG && value[LONG - 1] == 'a');
                CN_CHECK(list.tag == FMT_TAG_LOB_REF &&
                         ((const lob_loc *)(const void *)list.u.raw)->lob.inner_tag == FMT_TAG_LIST);
            } else {
                CN_CHECK(list.tag == FMT_TAG_LIST);
            }
        }
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    CN_CHECK(rows == 2);
    io_reader_close(&reader);
}

static void jsonl_long_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, jsonl_long, failed);
}

CN_TEST(u_io_jsonl_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, jsonl_long_body, &test));
    io_test_stop(&test);
}

static void jsonl_wide(struct io_test *test, struct fixture *fix, int *failed)
{
    enum : uint32_t { COLS = 600 };
    static char text[COLS * 32];
    size_t n = 0;
    // Past a batch's own columns, keys out of column order in the second line: the index finds them.
    for (uint32_t i = 0; i < COLS; i++) n += (size_t)snprintf(text + n, sizeof text - n, "%s\"c%u\":%u", i ? "," : "{", i, i);
    n += (size_t)snprintf(text + n, sizeof text - n, "}\n");
    for (uint32_t i = COLS; i-- > 0;)
        n += (size_t)snprintf(text + n, sizeof text - n, "%s\"c%u\":%u", i + 1 == COLS ? "{" : ",", i, 1000 + i);
    n += (size_t)snprintf(text + n, sizeof text - n, "}\n");
    struct memory_source memory = {.bytes = (const uint8_t *)text, .len = n, .test = test};
    struct io_source src = source_of(&memory, true);
    struct io_options options = {0};
    struct io_reader reader;
    uint32_t base = tmp_test_slabs(&test->base);
    // Parked inside the prelude, then between batches: a parked reader holds no slab.
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_JSONL, &options, &src, nullptr);
    uint32_t rows = 0;
    while (status == CN_OK) {
        status = io_reader_park(&reader);
        if (status == CN_OK && tmp_test_slabs(&test->base) != base) status = CN_ERR_INTERNAL;
        if (status == CN_OK) status = io_reader_unpark(&reader);
        if (status == CN_OK) status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        struct exec_batch *batch = fix->batch.ptr;
        bool right = batch->n_cols == COLS + 1;
        for (uint32_t row = 0; row < batch->rows; row++, rows++) {
            // Overflow columns come from the row's iterator, in column order.
            struct exec_ov_iter iter;
            right = right && exec_ov_open(&fix->ctx, batch, row, &iter) == CN_OK;
            for (uint32_t col = 1; col <= COLS && right; col++) {
                val_ref v = {0};
                uint32_t got = 0;
                if (col < EXEC_COLS_MAX - 1)
                    exec_cell_get(batch, col, row, &v);
                else
                    right = exec_ov_next(&iter, &got, &v) == CN_OK && got == col;
                right = right && v.tag == FMT_TAG_INTEGER && v.u.i == (rows == 0 ? 0 : 1000) + col - 1;
            }
        }
        CN_CHECK(right);
        exec_batch_unref(fix->ctx.lobs, batch);
    }
    CN_CHECK(status == CN_EOF && rows == 2);
    io_reader_close(&reader);
}

static void jsonl_wide_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, jsonl_wide, failed);
}

CN_TEST(u_io_jsonl_wide)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, jsonl_wide_body, &test));
    io_test_stop(&test);
}

static void json_documents(struct io_test *test, struct fixture *fix, int *failed)
{
    char names[256];
    struct io_options options = {0};
    // An array's elements are the rows, written over any lines; its whole text is read once, so a stream reads.
    static const char array[] = "\xEF\xBB\xBF[\n"
                                "  {\"id\": 1,\n"
                                "   \"name\": \"a\\n\"},\n"
                                "  {\"id\": 2, \"tags\": [1,\r\n"
                                "     2]}\n"
                                "]\n";
    CN_CHECK(json_read(fix, IO_FMT_JSON, &options, array, false, names, sizeof names) == CN_OK);
    CN_CHECK(text_is("1,a\n,-;2,-,L;") && names_are(names, "id:0,name:0,tags:0"));
    CN_CHECK(json_read(fix, IO_FMT_JSON, &options, " { \"id\" : 7 }\n", true, names, sizeof names) == CN_OK &&
             text_is("7;"));
    CN_CHECK(json_read(fix, IO_FMT_JSON, &options, "[ ]", true, names, sizeof names) == CN_OK && text_is(""));
    CN_CHECK(json_read(fix, IO_FMT_JSON, &options, "", true, names, sizeof names) == CN_OK && text_is(""));
    // A document that is not one array or object stops the read, naming the byte.
    static const char *const bad[][3] = {
        {"[{\"a\":1},,{\"a\":2}]", "a value expected in the array", "at byte 9"},
        {"[{\"a\":1},]", "a value expected in the array", "at byte 9"},
        {"[{\"a\":1}] x", "text after the JSON document", "at byte 10"},
        {"\"x\"", "a JSON document is an array or an object", "at byte 0"},
        {"[{\"a\":1}", "the JSON document ends inside a value", "at byte 8"},
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        bool refused = json_read(fix, IO_FMT_JSON, &options, bad[i][0], true, names, sizeof names) ==
                           CN_ERR_IMPORT_CORRUPT &&
                       strstr(test->base.error.message, bad[i][1]) != nullptr &&
                       strstr(test->base.error.message, bad[i][2]) != nullptr;
        if (!refused) printf("  %s: %s\n", bad[i][0], test->base.error.message);
        CN_CHECK(refused);
    }
    // An element is a row: one that is not an object, or with a line end in a string, fails as its row.
    CN_CHECK(json_read(fix, IO_FMT_JSON, &options, "[{\"a\":1}, 2]", true, names, sizeof names) ==
             CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "source #3:2: a line that is not a JSON object") != nullptr);
    CN_CHECK(json_read(fix, IO_FMT_JSON, &options, "[{\"a\":\"x\ny\"}]", true, names, sizeof names) ==
             CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(test->base.error.message, "control character in a string") != nullptr);
    // Parked in the prelude and between batches: the rows resume from the staged lines.
    struct memory_source memory = {.bytes = (const uint8_t *)array, .len = sizeof(array) - 1, .test = test};
    struct io_source src = source_of(&memory, false);
    struct io_reader reader;
    uint32_t base = tmp_test_slabs(&test->base), rows = 0;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_JSON, &options, &src, nullptr);
    status = status == CN_OK ? io_reader_park(&reader) : status;
    // A stream cannot be read again: it parks only once staged, in the rows.
    CN_CHECK(status == CN_ERR_ARGUMENT);
    io_reader_close(&reader);
    src = source_of(&memory, true);
    status = io_reader_open(&reader, &fix->ctx, IO_FMT_JSON, &options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_park(&reader);
        if (status == CN_OK && tmp_test_slabs(&test->base) != base) status = CN_ERR_INTERNAL;
        if (status == CN_OK) status = io_reader_unpark(&reader);
        if (status == CN_OK) status = io_reader_next(&reader, fix->batch.ptr);
        if (status != CN_OK) break;
        rows += ((struct exec_batch *)fix->batch.ptr)->rows;
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    CN_CHECK(status == CN_EOF && rows == 2);
    io_reader_close(&reader);
}

static void json_documents_body(void *arg, uint32_t, int *failed)
{
    nt_run(arg, json_documents, failed);
}

CN_TEST(u_io_json_documents)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, json_documents_body, &test));
    io_test_stop(&test);
}
