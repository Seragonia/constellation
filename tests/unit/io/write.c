/* The writers: rows written to CSV, TSV and Parquet (with each codec) are equal when the readers read them back,
 * including nulls, empty strings and large strings. N-Triples and N-Quads give their exact text. A lossy column fails
 * before any byte, a lossy value fails after the first byte, and the sink sees finish(false). */
#include "exec.h"
#include "io_test.h"
#include "io_thrift.h"

enum : uint32_t { OUT_MAX = 32u << 20, LONG_BYTES = 5000, MANY_ROWS = 1000050, N_COLS_MAX = 16 };
static uint8_t g_out[OUT_MAX];
static char g_long[LONG_BYTES];

struct mem_sink {
    uint64_t len;
    uint32_t finished;
    bool commit;
};

static cn_status sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct mem_sink *sink = ctx;
    if (sink->len + n > OUT_MAX) return CN_ERR_INTERNAL;
    memcpy(g_out + sink->len, src, n);
    sink->len += n;
    return CN_OK;
}

static cn_status sink_finish(void *ctx, bool commit)
{
    struct mem_sink *sink = ctx;
    sink->finished++;
    sink->commit = commit;
    return CN_OK;
}

struct memory_source {
    uint64_t len;
    uint64_t pos;
};

static cn_status memory_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct memory_source *src = ctx;
    *n = 0;
    if (off >= src->len) return CN_EOF;
    *n = src->len - off < cap ? (uint32_t)(src->len - off) : cap;
    memcpy(dst, g_out + off, *n);
    return CN_OK;
}

static cn_status memory_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct memory_source *src = ctx;
    cn_status status = memory_read_at(ctx, src->pos, dst, cap, n);
    src->pos += *n;
    return status;
}

static cn_status memory_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct memory_source *)ctx)->len;
    return CN_OK;
}

struct table {
    uint32_t n_cols;
    const char *const *names;
    const uint8_t *tags;
};

static cn_status table_column(void *ctx, uint64_t index, struct io_column *out)
{
    const struct table *table = ctx;
    *out = (struct io_column){.name = {(const uint8_t *)table->names[index], strlen(table->names[index])},
                              .tag = table->tags[index]};
    return CN_OK;
}

struct fixture {
    struct io_test *test;
    struct exec_ctx ctx;
    mem_slab in;
    mem_slab out;
};

static void fixture_open(struct fixture *fix, struct io_test *test)
{
    *fix = (struct fixture){.test = test, .ctx = {.run = test->base.ctx}};
    CN_ASSERT(exec_lobs_open(&fix->ctx.lobs, &fix->ctx.run) == CN_OK);
    CN_ASSERT(mem_slab_get(test->base.ctx.runtime, test->base.ctx.account, &fix->in) == CN_OK);
    CN_ASSERT(mem_slab_get(test->base.ctx.runtime, test->base.ctx.account, &fix->out) == CN_OK);
}

static void fixture_close(struct fixture *fix)
{
    mem_slab_put(fix->test->base.ctx.runtime, fix->test->base.ctx.account, fix->in);
    mem_slab_put(fix->test->base.ctx.runtime, fix->test->base.ctx.account, fix->out);
    exec_lobs_close(fix->ctx.lobs);
}

/* Appends one row of n cells, first pushing the batch to the writer when it is full. */
static cn_status row_put(struct fixture *fix, struct io_writer *writer, struct exec_batch *batch, const val_ref *cells,
                         uint32_t n)
{
    cn_status added = exec_row_append(&fix->ctx, batch, cells, n);
    if (added != CN_PENDING) return added;
    cn_status status = io_writer_push(writer, batch);
    exec_batch_unref(fix->ctx.lobs, batch);
    exec_batch_clear(batch);
    return status != CN_OK ? status : exec_row_append(&fix->ctx, batch, cells, n);
}

/* An input row of a Parquet writer, as a ParquetTranspose gives it: (group, column, row, value). */
static cn_status cell_put(struct fixture *fix, struct io_writer *writer, struct exec_batch *batch, int64_t group,
                          int64_t col, int64_t row, val_ref value)
{
    const val_ref cells[4] = {{.tag = FMT_TAG_INTEGER, .u.i = group},
                              {.tag = FMT_TAG_INTEGER, .u.i = col},
                              {.tag = FMT_TAG_INTEGER, .u.i = row},
                              value};
    return row_put(fix, writer, batch, cells, 4);
}

/* Writes rows of n_cols cells each through a batch of any-typed columns. For Parquet and Arrow they are transposed into
 * one group, after the notes of the columns. Returns the status of the first failing step, or of close with commit when
 * every step passed. */
static cn_status write_rows(struct fixture *fix, uint8_t format, const struct io_options *options,
                            const struct table *table, const val_ref *cells, uint32_t rows, struct mem_sink *sink)
{
    *sink = (struct mem_sink){0};
    struct io_sink io_sink = {.write = sink_write, .finish = sink_finish, .ctx = sink};
    struct io_schema schema = {.n_columns = table->n_cols, .column = table_column, .ctx = (void *)table};
    const bool columnar = format == IO_FMT_PARQUET || format == IO_FMT_ARROW_STREAM || format == IO_FMT_ARROW_FILE;
    const uint32_t width = columnar ? 4 : table->n_cols;
    struct exec_col_def defs[N_COLS_MAX];
    for (uint32_t i = 0; i < width; i++) defs[i] = (struct exec_col_def){.kind = EXEC_COL_CELL};
    struct exec_batch *batch = fix->in.ptr;
    CN_ASSERT(exec_batch_init(batch, defs, width, 0, 0) == CN_OK);
    struct io_writer writer;
    cn_status status = io_writer_open(&writer, &fix->ctx, format, options, &io_sink, &schema);
    for (uint32_t col = 0; columnar && col < table->n_cols && status == CN_OK; col++) {
        uint64_t note = 0;
        for (uint32_t row = 0; row < rows; row++) note = io_columnar_note(note, cells + row * table->n_cols + col);
        const val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)note};
        if (note != 0) status = cell_put(fix, &writer, batch, -1, col, 0, value);
    }
    if (columnar && status == CN_OK && rows > 0)
        status = cell_put(fix, &writer, batch, 0, -1, rows, (val_ref){.tag = FMT_TAG_NULL});
    for (uint32_t col = 0; columnar && col < table->n_cols; col++)
        for (uint32_t row = 0; status == CN_OK && row < rows; row++) {
            const val_ref *cell = cells + row * table->n_cols + col;
            if (cell->tag != FMT_TAG_NULL) status = cell_put(fix, &writer, batch, 0, col, row, *cell);
        }
    for (uint32_t row = 0; !columnar && status == CN_OK && row < rows; row++)
        status = row_put(fix, &writer, batch, cells + row * table->n_cols, table->n_cols);
    if (status == CN_OK) status = io_writer_push(&writer, batch);
    cn_status closed = io_writer_close(&writer, true);
    exec_batch_unref(fix->ctx.lobs, batch);
    if (status != CN_OK && status != CN_ERR_EXPORT_LOSSY)
        printf("  write: status %d %s\n", status, fix->test->base.error.message);
    return status != CN_OK ? status : closed;
}

/* A large string's content equals want. */
static bool content_is(struct fixture *fix, const val_ref *value, const char *want, uint64_t len)
{
    struct val_reader reader;
    if (val_reader_open(&reader, value, &fix->ctx.run) != CN_OK || reader.len != len) return false;
    char piece[1024];
    for (uint64_t at = 0;;) {
        uint32_t got = 0;
        cn_status status = val_reader_read(&reader, (uint8_t *)piece, sizeof piece, &got);
        if (status == CN_EOF || got == 0) return at == len;
        if (status != CN_OK || memcmp(piece, want + at, got) != 0) return false;
        at += got;
    }
}

static uint32_t fixed_bytes(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME: return 8;
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME: return 12;
    case FMT_TAG_UUID: return 16;
    case FMT_TAG_DATETIME: return 18;
    case FMT_TAG_DURATION: return 28;
    default: return 0;
    }
}

static bool same_value(struct fixture *fix, const val_ref *got, const val_ref *want)
{
    if (want->tag == FMT_TAG_LOB_REF) return got->tag == FMT_TAG_LOB_REF && content_is(fix, got, g_long, LONG_BYTES);
    if (got->tag != want->tag) return false;
    switch (want->tag) {
    case FMT_TAG_INTEGER: return got->u.i == want->u.i;
    case FMT_TAG_FLOAT: return memcmp(&got->u.f, &want->u.f, 8) == 0;
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
    case FMT_TAG_DECIMAL:
        return got->u.s.len == want->u.s.len && memcmp(got->u.s.ptr, want->u.s.ptr, want->u.s.len) == 0;
    default: return memcmp(got->u.raw, want->u.raw, fixed_bytes(want->tag)) == 0;
    }
}

/* Reads the bytes of the sink back. Every row must equal want, after the reader's sequence column. */
static bool read_back(struct fixture *fix, uint8_t format, const struct io_options *options,
                      const struct mem_sink *sink, const val_ref *want, uint32_t n_cols, uint32_t rows)
{
    struct memory_source memory = {.len = sink->len};
    struct io_source src = {.read = memory_read, .read_at = memory_read_at, .size = memory_size, .ctx = &memory};
    struct io_reader reader;
    uint32_t seen = 0;
    bool same = true;
    cn_status status = io_reader_open(&reader, &fix->ctx, format, options, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->out.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->out.ptr;
        for (uint32_t row = 0; row < batch->rows; row++, seen++)
            for (uint32_t col = 0; col < n_cols && seen < rows; col++) {
                uint8_t buf[FMT_INLINE_VALUE_MAX];
                val_ref got;
                if (exec_cell_read(&fix->ctx, batch, col + 1, row, buf, &got) != CN_OK ||
                    !same_value(fix, &got, want + seen * n_cols + col)) {
                    if (same) printf("  row %u column %u differs (tag %u)\n", seen, col, got.tag);
                    same = false;
                }
            }
        exec_batch_unref(fix->ctx.lobs, fix->out.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  read back: status %d %s\n", status, fix->test->base.error.message);
    return same && status == CN_EOF && seen == rows;
}

static val_ref str(const char *text)
{
    return (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text, strlen(text)}};
}

static val_ref fixed(uint8_t tag, int64_t first, int64_t second, int64_t third)
{
    val_ref v = {.tag = tag};
    uint8_t *raw = v.u.raw;
    for (uint32_t i = 0; i < 8; i++) raw[i] = (uint8_t)((uint64_t)first >> (8 * i));
    for (uint32_t i = 0; i < 4; i++) raw[8 + i] = (uint8_t)((uint64_t)second >> (8 * i));
    for (uint32_t i = 0; i < 4; i++) raw[12 + i] = (uint8_t)((uint64_t)third >> (8 * i));
    return v;
}

/* The body of a decimal from its digits: the sign, the scale, then base 10^9 limbs, least significant first. */
static val_ref decimal(uint8_t *body, const char *digits, int64_t scale, bool negative)
{
    uint32_t len = 0;
    body[len++] = negative;
    for (uint32_t i = 0; i < 8; i++) body[len++] = (uint8_t)((uint64_t)scale >> (8 * i));
    uint32_t n = (uint32_t)strlen(digits), limbs = strcmp(digits, "0") == 0 ? 0 : (n + 8) / 9;
    body[len++] = (uint8_t)limbs;
    for (uint32_t k = 0; k < limbs; k++) {
        uint32_t limb = 0;
        uint32_t end = n - 9 * k, begin = end > 9 ? end - 9 : 0;
        for (uint32_t i = begin; i < end; i++) limb = limb * 10 + (uint32_t)(digits[i] - '0');
        for (uint32_t i = 0; i < 4; i++) body[len++] = (uint8_t)(limb >> (8 * i));
    }
    return (val_ref){.tag = FMT_TAG_DECIMAL, .u.s = {body, len}};
}

/* A temp large string of LONG_BYTES, counted once for the test, which drops it with exec_lob_unref. */
static val_ref long_string(struct fixture *fix)
{
    for (uint32_t i = 0; i < LONG_BYTES; i++) g_long[i] = (char)('a' + i % 26);
    g_long[100] = ',';
    g_long[200] = '"';
    struct val_builder builder;
    val_ref out = {0};
    CN_ASSERT(val_builder_init(&builder, &fix->ctx.run, FMT_TAG_STRING) == CN_OK);
    CN_ASSERT(val_builder_append(&builder, (cn_slice){(const uint8_t *)g_long, LONG_BYTES}) == CN_OK);
    CN_ASSERT(val_builder_finish(&builder, &out) == CN_OK && out.tag == FMT_TAG_LOB_REF);
    val_builder_close(&builder);
    CN_ASSERT(exec_lob_ref(fix->ctx.lobs, (const lob_loc *)(const void *)out.u.raw) == CN_OK);
    return out;
}

static void text_formats(struct fixture *fix, int *failed)
{
    static const char *const names[] = {"i", "f", "s", "b", "d", "lt", "t", "ldt", "dt", "dur"};
    static const uint8_t tags[] = {FMT_TAG_INTEGER,  FMT_TAG_FLOAT,      FMT_TAG_STRING, FMT_TAG_TRUE,
                                   FMT_TAG_DATE,     FMT_TAG_LOCAL_TIME, FMT_TAG_TIME,   FMT_TAG_LOCAL_DATETIME,
                                   FMT_TAG_DATETIME, FMT_TAG_DURATION};
    const struct table table = {.n_cols = 10, .names = names, .tags = tags};
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref dur = fixed(FMT_TAG_DURATION, 14, 0, 0);
    memcpy(dur.u.raw + 8, &(int64_t){2}, 8);
    memcpy(dur.u.raw + 16, &(int64_t){3723}, 8);
    memcpy(dur.u.raw + 24, &(int32_t){5000}, 4);
    val_ref cells[] = {
        {.tag = FMT_TAG_INTEGER, .u.i = 42},
        {.tag = FMT_TAG_FLOAT, .u.f = 2.5},
        str("a,\"b\"\nc"),
        {.tag = FMT_TAG_TRUE},
        fixed(FMT_TAG_DATE, 19000, 0, 0),
        fixed(FMT_TAG_LOCAL_TIME, 3600000000005, 0, 0),
        fixed(FMT_TAG_TIME, 7200000000000, 3600, 0),
        fixed(FMT_TAG_LOCAL_DATETIME, 1700000000, 123, 0),
        fixed(FMT_TAG_DATETIME, 1700000000, 5, 3600),
        dur,
        null,
        null,
        str(""),
        null,
        null,
        null,
        null,
        null,
        null,
        null,
        {.tag = FMT_TAG_INTEGER, .u.i = INT64_MIN},
        {.tag = FMT_TAG_FLOAT, .u.f = 1e300},
        long_string(fix),
        {.tag = FMT_TAG_FALSE},
        fixed(FMT_TAG_DATE, -1, 0, 0),
        null,
        null,
        null,
        null,
        null,
    };
    struct mem_sink sink;
    struct io_options options = {.header = true, .schema = &(struct io_schema){10, table_column, (void *)&table}};
    for (uint8_t codec = IO_CODEC_NONE; codec <= IO_CODEC_GZIP; codec += IO_CODEC_GZIP) {
        options.outer_codec = codec;
        CN_CHECK(write_rows(fix, IO_FMT_CSV, &options, &table, cells, 3, &sink) == CN_OK);
        CN_CHECK(sink.finished == 1 && sink.commit);
        CN_CHECK(read_back(fix, IO_FMT_CSV, &options, &sink, cells, 10, 3));
    }
    options.outer_codec = IO_CODEC_NONE;
    // TSV has no quotes, so a string that contains a tab or a line break, or that reads as null, has no exact form.
    val_ref tsv[10];
    memcpy(tsv, cells, sizeof tsv);
    tsv[2] = str("plain \"text\", with a comma");
    CN_CHECK(write_rows(fix, IO_FMT_TSV, &options, &table, tsv, 1, &sink) == CN_OK);
    CN_CHECK(read_back(fix, IO_FMT_TSV, &options, &sink, tsv, 10, 1));
    tsv[2] = str("a\tb");
    CN_CHECK(write_rows(fix, IO_FMT_TSV, &options, &table, tsv, 1, &sink) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(sink.finished == 1 && !sink.commit);
    CN_CHECK(strcmp(fix->test->base.error.message,
                    "column 's' holds the delimiter or a line break, which an unquoted field cannot hold") == 0);
    tsv[2] = str("");
    CN_CHECK(write_rows(fix, IO_FMT_TSV, &options, &table, tsv, 1, &sink) == CN_ERR_EXPORT_LOSSY);
    options.null_text = base_src_slice(&(cn_slice){(const uint8_t *)g_long, LONG_BYTES});
    tsv[2] = cells[22];
    CN_CHECK(write_rows(fix, IO_FMT_TSV, &options, &table, tsv, 1, &sink) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(!sink.commit);
    exec_lob_unref(fix->ctx.lobs, (const lob_loc *)(const void *)cells[22].u.raw);
}

static void parquet(struct fixture *fix, int *failed)
{
    static const char *const names[] = {"i", "f", "s", "b", "by", "u", "d", "lt", "t", "ldt", "dt", "dec", "n"};
    static const uint8_t tags[] = {FMT_TAG_INTEGER, FMT_TAG_FLOAT,          FMT_TAG_STRING,   FMT_TAG_TRUE,
                                   FMT_TAG_BYTES,   FMT_TAG_UUID,           FMT_TAG_DATE,     FMT_TAG_LOCAL_TIME,
                                   FMT_TAG_TIME,    FMT_TAG_LOCAL_DATETIME, FMT_TAG_DATETIME, FMT_TAG_DECIMAL,
                                   FMT_TAG_NULL};
    const struct table table = {.n_cols = 13, .names = names, .tags = tags};
    const val_ref null = {.tag = FMT_TAG_NULL};
    val_ref uuid = {.tag = FMT_TAG_UUID};
    for (uint32_t i = 0; i < 16; i++) uuid.u.raw[i] = (uint8_t)(i * 17);
    static uint8_t bodies[3][64];
    val_ref cells[] = {
        {.tag = FMT_TAG_INTEGER, .u.i = 42},
        {.tag = FMT_TAG_FLOAT, .u.f = -0.0},
        str("caf\xC3\xA9"),
        {.tag = FMT_TAG_TRUE},
        {.tag = FMT_TAG_BYTES, .u.s = {(const uint8_t *)"\0\1\2", 3}},
        uuid,
        fixed(FMT_TAG_DATE, -719162, 0, 0),
        fixed(FMT_TAG_LOCAL_TIME, 86399999999999, 0, 0),
        fixed(FMT_TAG_TIME, 1, 0, 0),
        fixed(FMT_TAG_LOCAL_DATETIME, -1, 999999999, 0),
        fixed(FMT_TAG_DATETIME, 1700000000, 5, 0),
        decimal(bodies[0], "12340", 3, true),
        null,
        null,
        null,
        str(""),
        {.tag = FMT_TAG_FALSE},
        null,
        null,
        null,
        null,
        null,
        null,
        null,
        decimal(bodies[1], "0", 3, false),
        null,
        {.tag = FMT_TAG_INTEGER, .u.i = INT64_MIN},
        {.tag = FMT_TAG_FLOAT, .u.f = 1e300},
        long_string(fix),
        {.tag = FMT_TAG_TRUE},
        null,
        null,
        null,
        null,
        null,
        null,
        null,
        decimal(bodies[2], "123456789012345678901234567890", 3, false),
        null,
    };
    struct io_options options = {0};
    struct mem_sink sink;
    static const uint8_t codecs[] = {IO_CODEC_NONE, IO_CODEC_SNAPPY, IO_CODEC_GZIP};
    for (uint32_t c = 0; c < sizeof codecs; c++) {
        options.outer_codec = codecs[c];
        CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &table, cells, 3, &sink) == CN_OK);
        CN_CHECK(sink.finished == 1 && sink.commit);
        options.outer_codec = IO_CODEC_NONE;
        CN_CHECK(read_back(fix, IO_FMT_PARQUET, &options, &sink, cells, 13, 3));
    }
    const struct table arrow = {.n_cols = 8, .names = names, .tags = tags};
    for (uint8_t fmt = IO_FMT_ARROW_STREAM; fmt <= IO_FMT_ARROW_FILE; fmt++) {
        CN_CHECK(write_rows(fix, fmt, &options, &arrow, cells, 1, &sink) == CN_OK);
        CN_CHECK(read_back(fix, fmt, &options, &sink, cells, 8, 1));
    }
    // A declared list has no Parquet form, so it is refused before any byte. An any-typed column that changes type and
    // a datetime with an offset fail when they are met, and the sink discards what it got.
    static const uint8_t list_tags[] = {FMT_TAG_LIST};
    const struct table list = {.n_cols = 1, .names = names, .tags = list_tags};
    CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &list, cells, 0, &sink) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(sink.len == 0 && sink.finished == 1 && !sink.commit);
    static const uint8_t any_tags[] = {FMT_TAG_NULL};
    const struct table any = {.n_cols = 1, .names = names, .tags = any_tags};
    const val_ref mixed[] = {{.tag = FMT_TAG_INTEGER, .u.i = 1}, null, str("x")};
    CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &any, mixed, 3, &sink) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(sink.finished == 1 && !sink.commit);
    CN_CHECK(strcmp(fix->test->base.error.message,
                    "column 'i' holds values of more than one type, which one Parquet column cannot hold") == 0);
    const val_ref zoned[] = {fixed(FMT_TAG_DATETIME, 0, 0, 3600)};
    CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &any, zoned, 1, &sink) == CN_ERR_EXPORT_LOSSY);
    exec_lob_unref(fix->ctx.lobs, (const lob_loc *)(const void *)cells[28].u.raw);
}

/* A SchemaElement of a written footer: its name, ConvertedType (-1 when absent), scale, precision, and the TimeUnit of
 * its TIME or TIMESTAMP logical type (1 millis, 2 micros, 3 nanos, 0 none). */
struct pq_field {
    char name[16];
    int32_t converted, scale, precision, unit;
};

static cn_status out_fetch(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct mem_sink *sink = ctx;
    *n = 0;
    if (off >= sink->len) return CN_EOF;
    *n = sink->len - off < cap ? (uint32_t)(sink->len - off) : cap;
    memcpy(dst, g_out + off, *n);
    return CN_OK;
}

static cn_status logical_unit(struct io_thrift_reader *r, int32_t *unit)
{
    int16_t id = 0, inner = 0;
    uint8_t type = 0, kind = 0;
    CN_TRY(io_thrift_struct_begin(r));
    for (;;) {
        CN_TRY(io_thrift_field(r, &id, &type));
        if (type == IO_THRIFT_STOP) return CN_OK;
        if ((id != 7 && id != 8) || type != IO_THRIFT_STRUCT) {
            CN_TRY(io_thrift_skip(r, type));
            continue;
        }
        CN_TRY(io_thrift_struct_begin(r));
        for (;;) {
            CN_TRY(io_thrift_field(r, &inner, &kind));
            if (kind == IO_THRIFT_STOP) break;
            if (inner != 2 || kind != IO_THRIFT_STRUCT) {
                CN_TRY(io_thrift_skip(r, kind));
                continue;
            }
            CN_TRY(io_thrift_struct_begin(r));
            CN_TRY(io_thrift_field(r, &inner, &kind));
            *unit = inner;
            CN_TRY(io_thrift_skip(r, kind));
            CN_TRY(io_thrift_field(r, &inner, &kind));
        }
    }
}

/* The schema elements of the footer after the root, at most cap. */
static bool footer_fields(struct fixture *fix, const struct mem_sink *sink, struct pq_field *out, uint32_t cap,
                          uint32_t *n)
{
    static uint8_t buf[64];
    uint32_t footer = 0;
    for (uint32_t i = 0; i < 4; i++) footer |= (uint32_t)g_out[sink->len - 8 + i] << (8 * i);
    struct io_thrift_reader r;
    io_thrift_reader_init(&r, &fix->ctx.run, out_fetch, (void *)sink, sink->len - 8 - footer, sink->len - 8, buf,
                          sizeof buf);
    int16_t id = 0;
    uint8_t type = 0, elem = 0;
    uint32_t count = 0;
    *n = 0;
    if (io_thrift_struct_begin(&r) != CN_OK) return false;
    for (;;) {
        if (io_thrift_field(&r, &id, &type) != CN_OK || type == IO_THRIFT_STOP) return false;
        if (id == 2) break;
        if (io_thrift_skip(&r, type) != CN_OK) return false;
    }
    if (io_thrift_list(&r, type, &elem, &count) != CN_OK || count == 0 || count - 1 > cap) return false;
    for (uint32_t i = 0; i < count; i++) {
        struct pq_field field = {.converted = -1};
        if (io_thrift_struct_begin(&r) != CN_OK) return false;
        for (;;) {
            uint64_t off = 0;
            uint32_t len = 0;
            cn_status status = io_thrift_field(&r, &id, &type);
            if (status != CN_OK) return false;
            if (type == IO_THRIFT_STOP) break;
            if (id == 4) {
                status = io_thrift_binary(&r, type, &off, &len);
                memcpy(field.name, g_out + off, len < sizeof field.name - 1 ? len : sizeof field.name - 1);
            } else if (id == 6)
                status = io_thrift_i32(&r, type, &field.converted);
            else if (id == 7)
                status = io_thrift_i32(&r, type, &field.scale);
            else if (id == 8)
                status = io_thrift_i32(&r, type, &field.precision);
            else if (id == 10)
                status = logical_unit(&r, &field.unit);
            else
                status = io_thrift_skip(&r, type);
            if (status != CN_OK) return false;
        }
        if (i > 0) out[(*n)++] = field;
    }
    return true;
}

/* The footer's field of that name, or a field named "?" when there is none. */
static struct pq_field field_named(const struct pq_field *fields, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(fields[i].name, name) == 0) return fields[i];
    return (struct pq_field){.name = "?"};
}

/* The ConvertedType that each column class has for older readers, with the scale and precision of a decimal. */
static void parquet_footer(struct fixture *fix, int *failed)
{
    static const char *const names[] = {"s", "dec", "d", "t", "ts", "u", "lt", "lts"};
    static const uint8_t tags[] = {FMT_TAG_STRING,   FMT_TAG_DECIMAL, FMT_TAG_DATE,       FMT_TAG_TIME,
                                   FMT_TAG_DATETIME, FMT_TAG_UUID,    FMT_TAG_LOCAL_TIME, FMT_TAG_LOCAL_DATETIME};
    const struct table table = {.n_cols = 8, .names = names, .tags = tags};
    static uint8_t body[64];
    val_ref uuid = {.tag = FMT_TAG_UUID};
    const val_ref cells[] = {str("a"),
                             decimal(body, "125", 2, false),
                             fixed(FMT_TAG_DATE, 19723, 0, 0),
                             fixed(FMT_TAG_TIME, 3000, 0, 0),
                             fixed(FMT_TAG_DATETIME, 1, 2000, 0),
                             uuid,
                             fixed(FMT_TAG_LOCAL_TIME, 3000, 0, 0),
                             fixed(FMT_TAG_LOCAL_DATETIME, 1, 2000, 0)};
    struct io_options options = {0};
    struct mem_sink sink;
    struct pq_field fields[8];
    uint32_t n = 0;
    CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &table, cells, 1, &sink) == CN_OK);
    CN_CHECK(read_back(fix, IO_FMT_PARQUET, &options, &sink, cells, 8, 1));
    CN_CHECK(footer_fields(fix, &sink, fields, 8, &n) && n == 8);
    CN_CHECK(field_named(fields, n, "s").converted == 0);
    const struct pq_field dec = field_named(fields, n, "dec");
    CN_CHECK(dec.converted == 5 && dec.scale == 2 && dec.precision == 3);
    CN_CHECK(field_named(fields, n, "d").converted == 6);
    CN_CHECK(field_named(fields, n, "t").converted == 8 && field_named(fields, n, "t").unit == 2);
    CN_CHECK(field_named(fields, n, "ts").converted == 10 && field_named(fields, n, "ts").unit == 2);
    // A UUID has no converted type, and the converted time types would read a local time as UTC.
    CN_CHECK(field_named(fields, n, "u").converted == -1);
    CN_CHECK(field_named(fields, n, "lt").converted == -1 && field_named(fields, n, "lt").unit == 2);
    CN_CHECK(field_named(fields, n, "lts").converted == -1 && field_named(fields, n, "lts").unit == 2);
}

/* One column of decimals of three scales, including a negative one, is written at the largest scale, exactly. A
 * datetime before 1677 is written in microseconds, and a column with a part finer than a microsecond in nanoseconds. */
static void parquet_notes(struct fixture *fix, int *failed)
{
    static const char *const names[] = {"x"};
    static const uint8_t any_tags[] = {FMT_TAG_NULL};
    const struct table one = {.n_cols = 1, .names = names, .tags = any_tags};
    static uint8_t bodies[6][64];
    const val_ref mixed[] = {decimal(bodies[0], "15", 1, false), decimal(bodies[1], "225", 2, true),
                             decimal(bodies[2], "1", -3, false)};
    const val_ref want[] = {decimal(bodies[3], "150", 2, false), decimal(bodies[4], "225", 2, true),
                            decimal(bodies[5], "100000", 2, false)};
    struct io_options options = {0};
    struct mem_sink sink;
    static const uint8_t formats[] = {IO_FMT_PARQUET, IO_FMT_ARROW_FILE};
    for (uint32_t i = 0; i < sizeof formats; i++) {
        CN_CHECK(write_rows(fix, formats[i], &options, &one, mixed, 3, &sink) == CN_OK);
        CN_CHECK(read_back(fix, formats[i], &options, &sink, want, 1, 3));
    }
    static const char *const two_names[] = {"old", "fine"};
    static const uint8_t two_tags[] = {FMT_TAG_LOCAL_DATETIME, FMT_TAG_LOCAL_DATETIME};
    const struct table two = {.n_cols = 2, .names = two_names, .tags = two_tags};
    const val_ref times[] = {fixed(FMT_TAG_LOCAL_DATETIME, -14831769600, 0, 0),
                             fixed(FMT_TAG_LOCAL_DATETIME, 0, 123, 0)};
    struct pq_field fields[4];
    uint32_t n = 0;
    CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &two, times, 1, &sink) == CN_OK);
    CN_CHECK(read_back(fix, IO_FMT_PARQUET, &options, &sink, times, 2, 1));
    CN_CHECK(footer_fields(fix, &sink, fields, 4, &n) && n == 2);
    CN_CHECK(field_named(fields, n, "old").unit == 2 && field_named(fields, n, "fine").unit == 3);
    CN_CHECK(write_rows(fix, IO_FMT_ARROW_FILE, &options, &two, times, 1, &sink) == CN_OK);
    CN_CHECK(read_back(fix, IO_FMT_ARROW_FILE, &options, &sink, times, 2, 1));
    // The smallest instants of an int64 of nanoseconds and of microseconds.
    const val_ref lowest[] = {fixed(FMT_TAG_LOCAL_DATETIME, -9223372037, 145224192, 0),
                              fixed(FMT_TAG_LOCAL_DATETIME, -9223372036855, 224192000, 0)};
    for (uint32_t i = 0; i < sizeof formats; i++) {
        CN_CHECK(write_rows(fix, formats[i], &options, &two, lowest, 1, &sink) == CN_OK);
        CN_CHECK(read_back(fix, formats[i], &options, &sink, lowest, 2, 1));
    }
    // Nanoseconds are needed, and one value is outside their range, so no Parquet unit holds both.
    const val_ref both[] = {fixed(FMT_TAG_LOCAL_DATETIME, -14831769600, 0, 0),
                            fixed(FMT_TAG_LOCAL_DATETIME, 0, 123, 0)};
    CN_CHECK(write_rows(fix, IO_FMT_PARQUET, &options, &one, both, 2, &sink) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(strcmp(fix->test->base.error.message, "column 'x' holds a datetime beyond Parquet's nanosecond range") ==
             0);
}

/* Two row groups, many pages, and a null in every third row. */
static void parquet_many(struct fixture *fix, int *failed)
{
    static const char *const names[] = {"id", "name"};
    static const uint8_t tags[] = {FMT_TAG_INTEGER, FMT_TAG_STRING};
    const struct table table = {.n_cols = 2, .names = names, .tags = tags};
    struct mem_sink sink = {0};
    struct io_sink io_sink = {.write = sink_write, .finish = sink_finish, .ctx = &sink};
    struct io_schema schema = {.n_columns = 2, .column = table_column, .ctx = (void *)&table};
    struct exec_batch *batch = fix->in.ptr;
    struct exec_col_def defs[4];
    for (uint32_t i = 0; i < 4; i++) defs[i] = (struct exec_col_def){.kind = EXEC_COL_CELL};
    CN_ASSERT(exec_batch_init(batch, defs, 4, 0, 0) == CN_OK);
    struct io_writer writer;
    struct io_options options = {.outer_codec = IO_CODEC_SNAPPY};
    cn_status status = io_writer_open(&writer, &fix->ctx, IO_FMT_PARQUET, &options, &io_sink, &schema);
    for (uint32_t first = 0, group = 0; status == CN_OK && first < MANY_ROWS; first += IO_PARQUET_GROUP_ROWS, group++) {
        const uint32_t n = MANY_ROWS - first < IO_PARQUET_GROUP_ROWS ? MANY_ROWS - first : IO_PARQUET_GROUP_ROWS;
        status = cell_put(fix, &writer, batch, group, -1, n, (val_ref){.tag = FMT_TAG_NULL});
        for (uint32_t row = 0; status == CN_OK && row < n; row++)
            status =
                cell_put(fix, &writer, batch, group, 0, row, (val_ref){.tag = FMT_TAG_INTEGER, .u.i = first + row});
        for (uint32_t row = 0; status == CN_OK && row < n; row++) {
            char text[16];
            if ((first + row) % 3 == 0) continue;
            snprintf(text, sizeof text, "n%u", first + row);
            status = cell_put(fix, &writer, batch, group, 1, row, str(text));
        }
    }
    if (status == CN_OK) status = io_writer_push(&writer, batch);
    const uint64_t written = io_writer_rows(&writer);
    cn_status closed = io_writer_close(&writer, true);
    exec_batch_unref(fix->ctx.lobs, batch);
    CN_CHECK(status == CN_OK && closed == CN_OK && sink.commit && written == MANY_ROWS);
    struct memory_source memory = {.len = sink.len};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory};
    struct io_reader reader;
    uint64_t seen = 0;
    bool same = true;
    status = io_reader_open(&reader, &fix->ctx, IO_FMT_PARQUET, &(struct io_options){0}, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->out.ptr)) == CN_OK) {
        const struct exec_batch *out = fix->out.ptr;
        for (uint32_t row = 0; row < out->rows; row++, seen++) {
            val_ref id, name;
            exec_cell_get(out, 1, row, &id);
            exec_cell_get(out, 2, row, &name);
            char want[16];
            int len = snprintf(want, sizeof want, "n%llu", (unsigned long long)seen);
            same &= id.tag == FMT_TAG_INTEGER && id.u.i == (int64_t)seen;
            same &= seen % 3 == 0 ? name.tag == FMT_TAG_NULL
                                  : name.tag == FMT_TAG_STRING && name.u.s.len == (uint64_t)len &&
                                        memcmp(name.u.s.ptr, want, (size_t)len) == 0;
        }
        exec_batch_unref(fix->ctx.lobs, fix->out.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF || !same || seen != MANY_ROWS)
        printf("  many: status %d seen %llu same %d\n", status, (unsigned long long)seen, same);
    CN_CHECK(status == CN_EOF && same && seen == MANY_ROWS);
}

static void ntriples(struct fixture *fix, int *failed)
{
    static const char *const names[] = {"s", "p", "o", "g"};
    static const uint8_t tags[] = {FMT_TAG_NULL, FMT_TAG_NULL, FMT_TAG_NULL, FMT_TAG_NULL};
    const struct table three = {.n_cols = 3, .names = names, .tags = tags};
    const struct table four = {.n_cols = 4, .names = names, .tags = tags};
    const val_ref s = {.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)"http://a/s", 10}};
    const val_ref p = {.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)"http://a/p", 10}};
    const val_ref odd = {.tag = FMT_TAG_IRI, .u.s = {(const uint8_t *)"http://a/<x>", 12}};
    const val_ref null = {.tag = FMT_TAG_NULL};
    static uint8_t body[64];
    const val_ref cells[] = {
        s,
        p,
        str("say \"hi\"\n"),
        s,
        s,
        p,
        {.tag = FMT_TAG_INTEGER, .u.i = -7},
        null,
        s,
        p,
        p,
        p,
        s,
        p,
        decimal(body, "180", 2, false),
        null,
        s,
        p,
        fixed(FMT_TAG_DATETIME, 0, 0, 0),
        null,
    };
    struct io_options options = {0};
    struct mem_sink sink;
    static const char want[] =
        "<http://a/s> <http://a/p> \"say \\\"hi\\\"\\n\" <http://a/s> .\n"
        "<http://a/s> <http://a/p> \"-7\"^^<http://www.w3.org/2001/XMLSchema#integer> .\n"
        "<http://a/s> <http://a/p> <http://a/p> <http://a/p> .\n"
        "<http://a/s> <http://a/p> \"1.80\"^^<http://www.w3.org/2001/XMLSchema#decimal> .\n"
        "<http://a/s> <http://a/p> \"1970-01-01T00:00:00Z\"^^<http://www.w3.org/2001/XMLSchema#dateTime> .\n";
    CN_CHECK(write_rows(fix, IO_FMT_NQUADS, &options, &four, cells, 5, &sink) == CN_OK);
    if (sink.len != strlen(want) || memcmp(g_out, want, sink.len) != 0)
        printf("  N-Quads:\n%.*s", (int)sink.len, (const char *)g_out);
    CN_CHECK(sink.len == strlen(want) && memcmp(g_out, want, sink.len) == 0);
    struct memory_source memory = {.len = sink.len};
    struct io_source src = {.read = memory_read, .ctx = &memory};
    struct io_reader reader;
    uint32_t rows = 0;
    cn_status status = io_reader_open(&reader, &fix->ctx, IO_FMT_NQUADS, &options, &src);
    while (status == CN_OK && (status = io_reader_next(&reader, fix->out.ptr)) == CN_OK) {
        rows += ((const struct exec_batch *)fix->out.ptr)->rows;
        exec_batch_unref(fix->ctx.lobs, fix->out.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  N-Quads read: %d %s rows %u\n", status, fix->test->base.error.message, rows);
    CN_CHECK(status == CN_EOF && rows == 5);
    // Three columns for N-Triples. An IRI that the import refuses, a predicate that is not an IRI, and a fourth column
    // are refused.
    CN_CHECK(write_rows(fix, IO_FMT_NTRIPLES, &options, &three, (const val_ref[]){s, p, s}, 1, &sink) == CN_OK);
    CN_CHECK(sink.len == 41 && memcmp(g_out, "<http://a/s> <http://a/p> <http://a/s> .\n", 41) == 0);
    CN_CHECK(write_rows(fix, IO_FMT_NTRIPLES, &options, &three, (const val_ref[]){s, p, odd}, 1, &sink) ==
             CN_ERR_EXPORT_LOSSY);
    CN_CHECK(strcmp(fix->test->base.error.message, "column 'o' holds an IRI with a character N-Triples cannot hold") ==
             0);
    CN_CHECK(write_rows(fix, IO_FMT_NTRIPLES, &options, &three, (const val_ref[]){s, str("p"), s}, 1, &sink) ==
             CN_ERR_EXPORT_LOSSY);
    CN_CHECK(strcmp(fix->test->base.error.message, "column 'p' holds a predicate that is not an IRI") == 0);
    CN_CHECK(write_rows(fix, IO_FMT_NTRIPLES, &options, &four, cells, 1, &sink) == CN_ERR_EXPORT_LOSSY);
}

static void write_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    fixture_open(&fix, test);
    text_formats(&fix, failed);
    parquet(&fix, failed);
    parquet_notes(&fix, failed);
    parquet_footer(&fix, failed);
    ntriples(&fix, failed);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_write_roundtrip)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, write_body, &test));
    io_test_stop(&test);
}

static void many_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct fixture fix;
    fixture_open(&fix, test);
    parquet_many(&fix, failed);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_write_parquet_groups)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, many_body, &test));
    io_test_stop(&test);
}
