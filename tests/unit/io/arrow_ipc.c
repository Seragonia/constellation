/* The Arrow IPC reader: every type group read from a stream and from a file, plain and body-compressed, through a
 * source that reads by position and one that reads in order; a 1,000,000-row stream in 20 batches with a 5 MB string.
 * The cells are rendered as gen_arrow.py writes them, and each row is compared with the rows it wrote. */
#include "io_read.h"
#include "io_test.h"
#include "val.h"

#include <stdio.h>
#include <string.h>

enum : uint32_t {
    ARROW_COLS = 18,       /* the columns gen_arrow.py writes, sequence not counted */
    FILE_MAX = 1u << 20,   /* the small Arrow files */
    ROWS_MAX = 1u << 17,   /* the expected rows of the types table */
    LINE_MAX = 1u << 17,   /* one rendered row */
    CHUNK = 4096,
    SOURCE_ORDINAL = 3,
    VALUE_DEPTH = 4,
    CORRUPT_FILES = 27, /* arrow_corrupt_00 to _26, from gen_arrow.py */
};

static uint8_t g_file[FILE_MAX];
static char g_rows[ROWS_MAX];
static char g_line[LINE_MAX];
static uint8_t g_chunk[CHUNK];
static struct val_items g_items[VALUE_DEPTH];
static struct val_reader g_reader;

/* A source over a byte array, read by position, or in order when seekable is false. */
struct memory_source {
    const uint8_t *bytes;
    uint64_t len;
    uint64_t pos;
    bool seekable;
};

static cn_status memory_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct memory_source *src = ctx;
    *n = 0;
    if (off >= src->len) return CN_EOF;
    uint64_t left = src->len - off;
    uint32_t give = cap < 3000 ? cap : 3000; /* short reads, so every refill loop runs */
    *n = left < give ? (uint32_t)left : give;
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

static cn_status memory_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct memory_source *)ctx)->len;
    return CN_OK;
}

static struct io_source memory_of(struct memory_source *memory)
{
    return (struct io_source){.read = memory->seekable ? nullptr : memory_read,
                              .read_at = memory->seekable ? memory_read_at : nullptr,
                              .size = memory->seekable ? memory_size : nullptr,
                              .ctx = memory,
                              .ordinal = SOURCE_ORDINAL};
}

/* A row as text: cells separated by '|', written into a bounded buffer. */
struct line {
    struct val_sink sink; /* first, so val_text's sink is this line */
    char *buf;
    uint32_t len;
    uint32_t cap;
    bool full;
};

static cn_status line_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct line *out = (struct line *)(void *)sink;
    if (out->len + n > out->cap) {
        out->full = true;
        return CN_ERR_ARGUMENT;
    }
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static void line_text(struct line *out, const char *text)
{
    uint32_t n = (uint32_t)strlen(text);
    if (out->len + n > out->cap) {
        out->full = true;
        return;
    }
    memcpy(out->buf + out->len, text, n);
    out->len += n;
}

static void line_hex(struct line *out, const uint8_t *bytes, uint64_t n)
{
    static const char digits[] = "0123456789abcdef";
    if (out->len + 2 * n > out->cap) {
        out->full = true;
        return;
    }
    for (uint64_t i = 0; i < n; i++) {
        out->buf[out->len++] = digits[bytes[i] >> 4];
        out->buf[out->len++] = digits[bytes[i] & 15];
    }
}

static void line_float_bits(struct line *out, double f)
{
    uint64_t bits = 0;
    memcpy(&bits, &f, 8);
    char text[32];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)bits);
    line_text(out, text);
}

static bool render(struct io_test *test, struct line *out, const val_ref *v, uint32_t depth);

/* A list's items, or a map's pairs as key=value, in the order the value holds them. */
static bool render_items(struct io_test *test, struct line *out, const val_ref *v, uint32_t depth)
{
    if (depth >= VALUE_DEPTH) return false;
    struct val_items *items = &g_items[depth];
    if (val_items_open(items, v, nullptr) != CN_OK) return false;
    bool is_map = v->tag == FMT_TAG_MAP;
    line_text(out, is_map ? "{" : "[");
    for (bool first = true;; first = false) {
        val_ref key = {0}, item = {0};
        cn_status status = val_items_next(items, &key, &item);
        if (status == CN_EOF) break;
        if (status != CN_OK) return false;
        if (!first) line_text(out, ",");
        if (is_map) {
            if (key.tag != FMT_TAG_STRING || key.u.s.ptr == nullptr) return false;
            line_text(out, "x");
            line_hex(out, key.u.s.ptr, key.u.s.len);
            line_text(out, "=");
        }
        if (!render(test, out, &item, depth + 1)) return false;
    }
    line_text(out, is_map ? "}" : "]");
    return true;
}

/* A large value's content, read through the reader, as hex. */
static bool render_large(struct io_test *test, struct line *out, const val_ref *v)
{
    if (val_reader_open(&g_reader, v, &test->base.ctx) != CN_OK) return false;
    line_text(out, "x");
    for (;;) {
        uint32_t n = 0;
        cn_status status = val_reader_read(&g_reader, g_chunk, CHUNK, &n);
        if (status == CN_EOF) break;
        if (status != CN_OK) return false;
        line_hex(out, g_chunk, n);
    }
    return !out->full;
}

static bool render(struct io_test *test, struct line *out, const val_ref *v, uint32_t depth)
{
    switch (v->tag) {
    case FMT_TAG_NULL: line_text(out, "NULL"); return true;
    case FMT_TAG_FALSE: line_text(out, "false"); return true;
    case FMT_TAG_TRUE: line_text(out, "true"); return true;
    case FMT_TAG_INTEGER: {
        char text[32];
        snprintf(text, sizeof text, "%lld", (long long)v->u.i);
        line_text(out, text);
        return true;
    }
    case FMT_TAG_FLOAT: line_float_bits(out, v->u.f); return true;
    case FMT_TAG_STRING:
    case FMT_TAG_BYTES:
        line_text(out, "x");
        line_hex(out, v->u.s.ptr, v->u.s.len);
        return true;
    case FMT_TAG_LIST:
    case FMT_TAG_MAP: return render_items(test, out, v, depth);
    case FMT_TAG_DATE:
    case FMT_TAG_DECIMAL: return val_text(v, VAL_TEXT_PLAIN, &out->sink) == CN_OK;
    case FMT_TAG_LOB_REF: return render_large(test, out, v);
    default: return false;
    }
}

/* The rendered cells of one row, columns 1 to cols, into g_line. */
static bool render_row(struct io_test *test, const struct exec_batch *batch, uint32_t row, uint32_t cols)
{
    struct line out = {.sink = {.write = line_write}, .buf = g_line, .cap = LINE_MAX};
    for (uint32_t col = 1; col <= cols; col++) {
        if (col > 1) line_text(&out, "|");
        val_ref value = {0};
        exec_cell_get(batch, col, row, &value);
        if (!render(test, &out, &value, 0)) return false;
    }
    if (out.full) return false;
    g_line[out.len] = '\0';
    return true;
}

/* The next line of text from *at; false at the end. */
static bool next_line(const char *text, uint32_t len, uint32_t *at, const char **line, uint32_t *line_len)
{
    if (*at >= len) return false;
    uint32_t end = *at;
    while (end < len && text[end] != '\n') end++;
    *line = text + *at;
    *line_len = end - *at;
    *at = end + 1;
    return true;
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

/* The file's rows as the rows file has them, from the reader through src. */
static bool types_match(struct fixture *fix, uint8_t format, struct io_source *src, uint32_t expect_len)
{
    uint32_t at = 0;
    uint64_t row = 0;
    struct io_options options = {0};
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, format, &options, src, nullptr);
    bool same = status == CN_OK;
    while (same && (status = io_reader_next(&reader, fix->batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix->batch.ptr;
        for (uint32_t r = 0; r < batch->rows && same; r++, row++) {
            const char *want = nullptr;
            uint32_t want_len = 0;
            if (!next_line(g_rows, expect_len, &at, &want, &want_len)) {
                printf("  more rows than the %llu written\n", (unsigned long long)row);
                same = false;
                break;
            }
            if (!render_row(fix->test, batch, r, ARROW_COLS) || strlen(g_line) != want_len ||
                memcmp(g_line, want, want_len) != 0) {
                printf("  row %llu\n    want %.*s\n    got  %s\n", (unsigned long long)row, (int)want_len, want,
                       g_line);
                same = false;
            }
        }
        exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  status %d %s\n", status, fix->test->base.error.message);
    return same && status == CN_EOF && row > 0 && at == expect_len;
}

static bool types_file(struct fixture *fix, const char *name, uint8_t format, bool seekable)
{
    uint32_t file_len = io_test_file(name, g_file, FILE_MAX);
    if (file_len == UINT32_MAX) {
        printf("  %s is missing\n", name);
        return false;
    }
    uint32_t rows_len = io_test_file("arrow_types.rows", (uint8_t *)g_rows, ROWS_MAX);
    if (rows_len == UINT32_MAX) {
        printf("  arrow_types.rows is missing\n");
        return false;
    }
    struct memory_source memory = {.bytes = g_file, .len = file_len, .seekable = seekable};
    struct io_source src = memory_of(&memory);
    bool ok = types_match(fix, format, &src, rows_len);
    if (!ok) printf("  %s\n", name);
    return ok;
}

static void types_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    *failed |= !types_file(&fix, "arrow_types_stream.arrow", IO_FMT_ARROW_STREAM, true);
    *failed |= !types_file(&fix, "arrow_types_file.arrow", IO_FMT_ARROW_FILE, true);
    *failed |= !types_file(&fix, "arrow_types_stream.arrow", IO_FMT_ARROW_STREAM, false);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_arrow_ipc_types)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, types_body, &test));
    io_test_stop(&test);
}

static void compressed_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    *failed |= !types_file(&fix, "arrow_types_lz4.arrow", IO_FMT_ARROW_STREAM, true);
    *failed |= !types_file(&fix, "arrow_types_zstd.arrow", IO_FMT_ARROW_STREAM, true);
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_arrow_ipc_compressed)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, compressed_body, &test));
    io_test_stop(&test);
}

static bool refused(struct fixture *fix, uint8_t format, uint32_t len, cn_status want)
{
    if (len > FILE_MAX) return false;
    struct memory_source memory = {.bytes = g_file, .len = len, .seekable = true};
    struct io_source src = memory_of(&memory);
    struct io_options options = {0};
    struct io_reader reader;
    cn_status status = io_reader_open(&reader, &fix->ctx, format, &options, &src, nullptr);
    while (status == CN_OK) {
        status = io_reader_next(&reader, fix->batch.ptr);
        if (status == CN_OK) exec_batch_unref(fix->ctx.lobs, fix->batch.ptr);
    }
    io_reader_close(&reader);
    if (status != want) printf("  Arrow %u bytes: got %d, want %d\n", len, status, want);
    return status == want;
}

static void errors_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    struct fixture fix;
    fixture_open(&fix, test);
    for (uint32_t i = 0; i < CORRUPT_FILES; i++) {
        char name[64];
        snprintf(name, sizeof name, "arrow_corrupt_%02u.arrow", i);
        uint32_t len = io_test_file(name, g_file, FILE_MAX);
        CN_CHECK(refused(&fix, i < 22 ? IO_FMT_ARROW_STREAM : IO_FMT_ARROW_FILE, len, CN_ERR_IMPORT_CORRUPT));
    }
    uint32_t len = io_test_file("arrow_wide.arrow", g_file, FILE_MAX);
    CN_CHECK(len <= FILE_MAX && len > 9032);
    struct memory_source memory = {.bytes = g_file, .len = len, .seekable = true};
    struct io_source src = memory_of(&memory);
    struct io_options options = {0};
    struct io_reader reader;
    CN_CHECK(io_reader_open(&reader, &fix.ctx, IO_FMT_ARROW_STREAM, &options, &src, nullptr) == CN_OK);
    CN_CHECK(io_reader_next(&reader, fix.batch.ptr) == CN_OK);
    val_ref fixed, instant;
    exec_cell_get(fix.batch.ptr, 2, 0, &instant);
    int32_t offset;
    memcpy(&offset, instant.u.raw + 12, 4);
    CN_CHECK(instant.tag == FMT_TAG_DATETIME && offset == 5400);
    exec_cell_get(fix.batch.ptr, 1, 0, &fixed);
    CN_CHECK(val_reader_open(&g_reader, &fixed, &test->base.ctx) == CN_OK && g_reader.len == 9000);
    exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    CN_CHECK(io_reader_next(&reader, fix.batch.ptr) == CN_EOF);
    io_reader_close(&reader);
    // The last 32 bytes are two list offsets, one int64 and the end marker.
    g_file[len - 25] = 0x80;
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_IMPORT_CORRUPT));
    g_file[len - 25] = 0;
    uint32_t zone = 0;
    while (zone + 6 <= len && memcmp(g_file + zone, "+01:30", 6) != 0) zone++;
    CN_CHECK(zone + 6 <= len);
    g_file[zone + 1] = ' ';
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_UNKNOWN_ZONE));
    memcpy(g_file + zone, "-18:01", 6);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_UNKNOWN_ZONE));
    len = io_test_file("arrow_bigendian.arrow", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_UNSUPPORTED));
    len = io_test_file("arrow_bigendian_footer.arrow", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_FILE, len, CN_ERR_UNSUPPORTED));
    len = io_test_file("arrow_null_entry.arrow", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_IMPORT_CORRUPT));
    len = io_test_file("arrow_unknown_codec.arrow", g_file, FILE_MAX);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_UNSUPPORTED));
    len = io_test_file("arrow_good_stream.arrow", g_file, FILE_MAX);
    CN_CHECK(len < FILE_MAX);
    g_file[len] = 1;
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len + 1, CN_ERR_IMPORT_CORRUPT));
    CN_CHECK(refused(&fix, IO_FMT_ARROW_FILE, len, CN_ERR_IMPORT_CORRUPT));
    uint32_t at = 0;
    while (at + 7 <= len && memcmp(g_file + at, "xyyzzzw", 7) != 0) at++;
    CN_CHECK(at + 7 <= len);
    g_file[at] = 0xff;
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_IMPORT_CORRUPT));
    len = io_test_file("arrow_good_file.arrow", g_file, FILE_MAX);
    CN_CHECK(len < FILE_MAX && len > 10);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_STREAM, len, CN_ERR_IMPORT_CORRUPT));
    uint32_t footer;
    memcpy(&footer, g_file + len - 10, 4);
    CN_CHECK(footer >= 4 && footer <= len - 10);
    memset(g_file + len - 10 - footer, 0xff, 4);
    CN_CHECK(refused(&fix, IO_FMT_ARROW_FILE, len, CN_ERR_IMPORT_CORRUPT));
    fixture_close(&fix);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_arrow_ipc_errors)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, errors_body, &test));
    io_test_stop(&test);
}

/* The long stream is written here, as the messages Arrow reads: a Flatbuffers writer that places each table before
 * the tables it points to and patches the offsets once every position is known, and the batch bodies appended to a
 * temp stream. Two columns, an int64 and a large_utf8, LONG_BATCHES batches of LONG_ROWS / LONG_BATCHES rows. */
enum : uint32_t {
    LONG_ROWS = 1000000,
    LONG_BATCHES = 20,
    LONG_STRING_ROW = 777777,
    LONG_STRING_BYTES = 5000000,
    FB_BYTES = 1 << 20,
    FB_LABELS = 1 << 14,
    FB_PATCHES = 1 << 15,
    DEEP_DEPTH = 5000,
    FB_SLOTS = 8,
    BODY_CHUNK = 4096,
    TY_INT = 2,
    TY_LIST = 12,
    TY_LARGE_UTF8 = 20,
    MSG_SCHEMA = 1,
    MSG_BATCH = 3,
};

struct fbw {
    uint8_t buf[FB_BYTES];
    uint32_t len;
    uint32_t label_at[FB_LABELS];
    uint32_t n_labels;
    struct {
        uint32_t at, label;
    } patch[FB_PATCHES];
    uint32_t n_patches;
};

struct fb_table {
    uint32_t at;
    uint32_t n_slots;
    uint16_t slot[FB_SLOTS]; /* each field's offset from the table start, 0 when absent */
};

static struct fbw g_fb;
static uint8_t g_body[BODY_CHUNK];
static uint32_t g_body_len;

static void fb_reset(struct fbw *f)
{
    f->len = 0;
    f->n_labels = 0;
    f->n_patches = 0;
}

static uint32_t fb_label(struct fbw *f)
{
    CN_ASSERT(f->n_labels < FB_LABELS);
    return f->n_labels++;
}

static void fb_put(struct fbw *f, uint64_t v, uint32_t n)
{
    CN_ASSERT(f->len + n <= FB_BYTES);
    for (uint32_t i = 0; i < n; i++) f->buf[f->len++] = (uint8_t)(v >> (8 * i));
}

static void fb_pad(struct fbw *f, uint32_t align)
{
    while (f->len % align != 0) fb_put(f, 0, 1);
}

/* A 4-byte offset to label, patched at finish. */
static void fb_ref(struct fbw *f, uint32_t label)
{
    CN_ASSERT(f->n_patches < FB_PATCHES);
    f->patch[f->n_patches].at = f->len;
    f->patch[f->n_patches].label = label;
    f->n_patches++;
    fb_put(f, 0, 4);
}

static void fb_finish(struct fbw *f)
{
    for (uint32_t i = 0; i < f->n_patches; i++) {
        const uint32_t at = f->patch[i].at;
        const uint32_t target = f->label_at[f->patch[i].label];
        const uint32_t off = target - at;
        for (uint32_t k = 0; k < 4; k++) f->buf[at + k] = (uint8_t)(off >> (8 * k));
    }
}

/* A table: its soffset first, its fields inline, its vtable after them. */
static struct fb_table tbl_begin(struct fbw *f, uint32_t n_slots)
{
    fb_pad(f, 4);
    struct fb_table t = {.at = f->len, .n_slots = n_slots};
    fb_put(f, 0, 4);
    return t;
}

static void tbl_scalar(struct fbw *f, struct fb_table *t, uint32_t slot, uint64_t v, uint32_t n)
{
    fb_pad(f, n);
    t->slot[slot] = (uint16_t)(f->len - t->at);
    fb_put(f, v, n);
}

static void tbl_ref(struct fbw *f, struct fb_table *t, uint32_t slot, uint32_t label)
{
    fb_pad(f, 4);
    t->slot[slot] = (uint16_t)(f->len - t->at);
    fb_ref(f, label);
}

static void tbl_end(struct fbw *f, struct fb_table *t)
{
    const uint32_t end = f->len;
    fb_pad(f, 2);
    const uint32_t vt = f->len;
    fb_put(f, 4 + 2 * t->n_slots, 2);
    fb_put(f, end - t->at, 2);
    for (uint32_t i = 0; i < t->n_slots; i++) fb_put(f, t->slot[i], 2);
    const uint64_t soffset = (uint64_t)(int64_t)((int64_t)t->at - (int64_t)vt);
    for (uint32_t k = 0; k < 4; k++) f->buf[t->at + k] = (uint8_t)(soffset >> (8 * k));
}

/* A vector's count; the elements follow, structs of 8-byte fields aligned to 8. Its position is the label's. */
static void vec_count(struct fbw *f, uint32_t label, uint32_t n, bool align8)
{
    fb_pad(f, 4);
    if (align8)
        while ((f->len + 4) % 8 != 0) fb_put(f, 0, 1);
    f->label_at[label] = f->len;
    fb_put(f, n, 4);
}

/* A string: its length and bytes, a label at its length. */
static void str_put(struct fbw *f, uint32_t label, const char *text)
{
    fb_pad(f, 4);
    f->label_at[label] = f->len;
    fb_put(f, strlen(text), 4);
    for (const char *p = text; *p; p++) fb_put(f, (uint8_t)*p, 1);
    fb_put(f, 0, 1);
}

/* The schema message: an int64 "a" and a large_utf8 "b", not nullable. */
static void long_schema_meta(struct fbw *f)
{
    fb_reset(f);
    const uint32_t root = fb_label(f), msg_label = fb_label(f), schema_label = fb_label(f);
    const uint32_t fields_label = fb_label(f), field_a = fb_label(f), field_b = fb_label(f);
    const uint32_t name_a = fb_label(f), name_b = fb_label(f), type_a = fb_label(f), type_b = fb_label(f);
    fb_ref(f, root);
    struct fb_table m = tbl_begin(f, 4);
    f->label_at[root] = m.at;
    tbl_scalar(f, &m, 0, 4, 2);
    tbl_scalar(f, &m, 1, MSG_SCHEMA, 1);
    tbl_ref(f, &m, 2, schema_label);
    tbl_end(f, &m);
    struct fb_table s = tbl_begin(f, 2);
    f->label_at[schema_label] = s.at;
    tbl_ref(f, &s, 1, fields_label);
    tbl_end(f, &s);
    vec_count(f, fields_label, 2, false);
    fb_ref(f, field_a);
    fb_ref(f, field_b);
    struct fb_table fa = tbl_begin(f, 4);
    f->label_at[field_a] = fa.at;
    tbl_ref(f, &fa, 0, name_a);
    tbl_scalar(f, &fa, 2, TY_INT, 1);
    tbl_ref(f, &fa, 3, type_a);
    tbl_end(f, &fa);
    struct fb_table fb = tbl_begin(f, 4);
    f->label_at[field_b] = fb.at;
    tbl_ref(f, &fb, 0, name_b);
    tbl_scalar(f, &fb, 2, TY_LARGE_UTF8, 1);
    tbl_ref(f, &fb, 3, type_b);
    tbl_end(f, &fb);
    str_put(f, name_a, "a");
    str_put(f, name_b, "b");
    struct fb_table ta = tbl_begin(f, 2);
    f->label_at[type_a] = ta.at;
    tbl_scalar(f, &ta, 0, 64, 4);
    tbl_scalar(f, &ta, 1, 1, 1);
    tbl_end(f, &ta);
    struct fb_table tb = tbl_begin(f, 0);
    f->label_at[type_b] = tb.at;
    tbl_end(f, &tb);
    (void)msg_label;
    fb_finish(f);
    while (f->len % 8 != 0) fb_put(f, 0, 1);
}

/* The record batch message of rows rows: nodes and buffers as the layout gives them. */
static void long_batch_meta(struct fbw *f, uint64_t rows, const uint64_t buf[5][2], uint64_t body_len)
{
    fb_reset(f);
    const uint32_t root = fb_label(f), rb_label = fb_label(f), nodes = fb_label(f), buffers = fb_label(f);
    fb_ref(f, root);
    struct fb_table m = tbl_begin(f, 4);
    f->label_at[root] = m.at;
    tbl_scalar(f, &m, 0, 4, 2);
    tbl_scalar(f, &m, 1, MSG_BATCH, 1);
    tbl_ref(f, &m, 2, rb_label);
    tbl_scalar(f, &m, 3, body_len, 8);
    tbl_end(f, &m);
    struct fb_table r = tbl_begin(f, 5);
    f->label_at[rb_label] = r.at;
    tbl_scalar(f, &r, 0, rows, 8);
    tbl_ref(f, &r, 1, nodes);
    tbl_ref(f, &r, 2, buffers);
    tbl_end(f, &r);
    vec_count(f, nodes, 2, true);
    for (uint32_t n = 0; n < 2; n++) {
        fb_put(f, rows, 8);
        fb_put(f, 0, 8);
    }
    vec_count(f, buffers, 5, true);
    for (uint32_t b = 0; b < 5; b++) {
        fb_put(f, buf[b][0], 8);
        fb_put(f, buf[b][1], 8);
    }
    fb_finish(f);
    while (f->len % 8 != 0) fb_put(f, 0, 1);
}

static cn_status message_put(struct tmp_stream *s, const uint8_t *meta, uint32_t meta_len)
{
    uint8_t head[8];
    for (uint32_t k = 0; k < 4; k++) head[k] = 0xFF;
    for (uint32_t k = 0; k < 4; k++) head[4 + k] = (uint8_t)(meta_len >> (8 * k));
    CN_TRY(tmp_stream_append(s, (cn_slice){head, 8}));
    return tmp_stream_append(s, (cn_slice){meta, meta_len});
}

/* Body bytes, batched into g_body: each put goes out when the chunk is full. */
static cn_status body_put(struct tmp_stream *s, const uint8_t *bytes, uint32_t n)
{
    while (n > 0) {
        const uint32_t room = BODY_CHUNK - g_body_len;
        const uint32_t k = n < room ? n : room;
        memcpy(g_body + g_body_len, bytes, k);
        g_body_len += k;
        bytes += k;
        n -= k;
        if (g_body_len == BODY_CHUNK) {
            CN_TRY(tmp_stream_append(s, (cn_slice){g_body, BODY_CHUNK}));
            g_body_len = 0;
        }
    }
    return CN_OK;
}

static cn_status body_flush(struct tmp_stream *s)
{
    if (g_body_len == 0) return CN_OK;
    CN_TRY(tmp_stream_append(s, (cn_slice){g_body, g_body_len}));
    g_body_len = 0;
    return CN_OK;
}

static uint64_t row_text_len(uint64_t row)
{
    if (row == LONG_STRING_ROW) return LONG_STRING_BYTES;
    uint64_t n = 2; /* "r" and at least one digit */
    for (uint64_t v = row; v >= 10; v /= 10) n++;
    return n;
}

static uint8_t g_text_chunk[BODY_CHUNK];

static cn_status row_text_put(struct tmp_stream *s, uint64_t row)
{
    if (row == LONG_STRING_ROW) {
        for (uint64_t done = 0; done < LONG_STRING_BYTES;) {
            const uint32_t k = LONG_STRING_BYTES - done < BODY_CHUNK ? (uint32_t)(LONG_STRING_BYTES - done) : BODY_CHUNK;
            for (uint32_t j = 0; j < k; j++) g_text_chunk[j] = (uint8_t)('a' + (done + j) % 26);
            CN_TRY(body_put(s, g_text_chunk, k));
            done += k;
        }
        return CN_OK;
    }
    char text[32];
    const int n = snprintf(text, sizeof text, "r%llu", (unsigned long long)row);
    return body_put(s, (const uint8_t *)text, (uint32_t)n);
}

/* The whole stream into s, sealed: the schema, the batches, the end marker. */
static cn_status long_stream_build(struct run_ctx *ctx, struct tmp_stream *s)
{
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, s));
    long_schema_meta(&g_fb);
    CN_TRY(message_put(s, g_fb.buf, g_fb.len));
    const uint64_t per = LONG_ROWS / LONG_BATCHES;
    for (uint64_t b = 0; b < LONG_BATCHES; b++) {
        const uint64_t first = b * per;
        uint64_t data_len = 0;
        for (uint64_t r = 0; r < per; r++) data_len += row_text_len(first + r);
        const uint64_t ints = per * 8, offsets = (per + 1) * 8;
        const uint64_t buf[5][2] = {
            {0, 0}, {0, ints}, {ints, 0}, {ints, offsets}, {ints + offsets, data_len}};
        const uint64_t body_len = ints + offsets + (data_len + 7) / 8 * 8;
        long_batch_meta(&g_fb, per, buf, body_len);
        CN_TRY(message_put(s, g_fb.buf, g_fb.len));
        g_body_len = 0;
        for (uint64_t r = 0; r < per; r++) {
            uint8_t le[8];
            for (uint32_t k = 0; k < 8; k++) le[k] = (uint8_t)((first + r) >> (8 * k));
            CN_TRY(body_put(s, le, 8));
        }
        uint64_t at = 0;
        for (uint64_t r = 0;; r++) {
            uint8_t le[8];
            for (uint32_t k = 0; k < 8; k++) le[k] = (uint8_t)(at >> (8 * k));
            CN_TRY(body_put(s, le, 8));
            if (r == per) break;
            at += row_text_len(first + r);
        }
        for (uint64_t r = 0; r < per; r++) CN_TRY(row_text_put(s, first + r));
        const uint64_t pad = (data_len + 7) / 8 * 8 - data_len;
        for (uint64_t k = 0; k < pad; k++) CN_TRY(body_put(s, (const uint8_t[1]){0}, 1));
        CN_TRY(body_flush(s));
    }
    const uint8_t eos[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
    CN_TRY(tmp_stream_append(s, (cn_slice){eos, 8}));
    return tmp_stream_seal(s);
}

static cn_status stream_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    return tmp_stream_read_at(ctx, off, dst, cap, n);
}

static cn_status stream_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct tmp_stream *)ctx)->length;
    return CN_OK;
}

/* The long stream's row i: its id is i, its text "r" and i, and the row LONG_STRING_ROW a 5 MB text of 26 letters. */
static bool long_row(struct io_test *test, const struct exec_batch *batch, uint32_t row, uint64_t want)
{
    val_ref id = {0}, text = {0};
    exec_cell_get(batch, 1, row, &id);
    exec_cell_get(batch, 2, row, &text);
    if (id.tag != FMT_TAG_INTEGER || id.u.i != (int64_t)want) return false;
    if (want != LONG_STRING_ROW) {
        char expect[32];
        int n = snprintf(expect, sizeof expect, "r%llu", (unsigned long long)want);
        return text.tag == FMT_TAG_STRING && text.u.s.len == (uint64_t)n && memcmp(text.u.s.ptr, expect, (size_t)n) == 0;
    }
    if (text.tag != FMT_TAG_LOB_REF || val_reader_open(&g_reader, &text, &test->base.ctx) != CN_OK) return false;
    uint64_t done = 0;
    for (;;) {
        uint32_t n = 0;
        cn_status status = val_reader_read(&g_reader, g_chunk, CHUNK, &n);
        if (status == CN_EOF) break;
        if (status != CN_OK) return false;
        for (uint32_t j = 0; j < n; j++, done++)
            if (g_chunk[j] != 'a' + done % 26) return false;
    }
    return done == LONG_STRING_BYTES;
}

static void long_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct tmp_stream stream;
    CN_CHECK(long_stream_build(&test->base.ctx, &stream) == CN_OK);
    struct io_source src = {.read_at = stream_read_at, .size = stream_size, .ctx = &stream, .ordinal = SOURCE_ORDINAL};
    struct fixture fix;
    fixture_open(&fix, test);
    struct io_options options = {0};
    struct io_reader reader;
    uint32_t base = tmp_test_slabs(&test->base), peak = 0;
    uint64_t row = 0;
    cn_status status = io_reader_open(&reader, &fix.ctx, IO_FMT_ARROW_STREAM, &options, &src, nullptr);
    bool same = status == CN_OK;
    while (same && (status = io_reader_next(&reader, fix.batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix.batch.ptr;
        uint32_t slabs = tmp_test_slabs(&test->base) - base;
        if (slabs > peak) peak = slabs;
        for (uint32_t r = 0; r < batch->rows && same; r++, row++) same = long_row(test, batch, r, row);
        exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  status %d %s\n", status, test->base.error.message);
    printf("  %llu rows, peak %u slabs\n", (unsigned long long)row, peak);
    fixture_close(&fix);
    tmp_stream_drop(&stream);
    *failed |= !(same && status == CN_EOF && row == LONG_ROWS && peak <= 8);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_arrow_ipc_long)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, long_body, &test));
    io_test_stop(&test);
}

/* A column of list nested DEEP_DEPTH times over an int64: one field per level, each list's child the next field. */
static void deep_schema_meta(struct fbw *f)
{
    fb_reset(f);
    const uint32_t root = fb_label(f), schema_label = fb_label(f), fields_label = fb_label(f);
    const uint32_t name = fb_label(f), list_type = fb_label(f), int_type = fb_label(f);
    fb_ref(f, root);
    struct fb_table m = tbl_begin(f, 4);
    f->label_at[root] = m.at;
    tbl_scalar(f, &m, 0, 4, 2);
    tbl_scalar(f, &m, 1, MSG_SCHEMA, 1);
    tbl_ref(f, &m, 2, schema_label);
    tbl_end(f, &m);
    struct fb_table s = tbl_begin(f, 2);
    f->label_at[schema_label] = s.at;
    tbl_ref(f, &s, 1, fields_label);
    tbl_end(f, &s);
    vec_count(f, fields_label, 1, false);
    uint32_t field = fb_label(f);
    fb_ref(f, field);
    for (uint32_t level = 0; level < DEEP_DEPTH; level++) {
        const uint32_t child = fb_label(f), kids = fb_label(f);
        struct fb_table t = tbl_begin(f, 6);
        f->label_at[field] = t.at;
        tbl_ref(f, &t, 0, name);
        tbl_scalar(f, &t, 2, TY_LIST, 1);
        tbl_ref(f, &t, 3, list_type);
        tbl_ref(f, &t, 5, kids);
        tbl_end(f, &t);
        vec_count(f, kids, 1, false);
        fb_ref(f, child);
        field = child;
    }
    struct fb_table leaf = tbl_begin(f, 4);
    f->label_at[field] = leaf.at;
    tbl_ref(f, &leaf, 0, name);
    tbl_scalar(f, &leaf, 2, TY_INT, 1);
    tbl_ref(f, &leaf, 3, int_type);
    tbl_end(f, &leaf);
    str_put(f, name, "v");
    struct fb_table lt = tbl_begin(f, 0);
    f->label_at[list_type] = lt.at;
    tbl_end(f, &lt);
    struct fb_table it = tbl_begin(f, 2);
    f->label_at[int_type] = it.at;
    tbl_scalar(f, &it, 0, 64, 4);
    tbl_scalar(f, &it, 1, 1, 1);
    tbl_end(f, &it);
    fb_finish(f);
    while (f->len % 8 != 0) fb_put(f, 0, 1);
}

/* The record batch of one row: a node per level and two buffers each. Buffer 2i is the level's validity (absent), buffer
 * 2i + 1 its offsets, or the int64's values at the last level. */
static void deep_batch_meta(struct fbw *f, uint64_t body_len)
{
    fb_reset(f);
    const uint32_t root = fb_label(f), rb_label = fb_label(f), nodes = fb_label(f), buffers = fb_label(f);
    fb_ref(f, root);
    struct fb_table m = tbl_begin(f, 4);
    f->label_at[root] = m.at;
    tbl_scalar(f, &m, 0, 4, 2);
    tbl_scalar(f, &m, 1, MSG_BATCH, 1);
    tbl_ref(f, &m, 2, rb_label);
    tbl_scalar(f, &m, 3, body_len, 8);
    tbl_end(f, &m);
    struct fb_table r = tbl_begin(f, 5);
    f->label_at[rb_label] = r.at;
    tbl_scalar(f, &r, 0, 1, 8);
    tbl_ref(f, &r, 1, nodes);
    tbl_ref(f, &r, 2, buffers);
    tbl_end(f, &r);
    const uint32_t n_nodes = DEEP_DEPTH + 1, n_bufs = 2 * n_nodes;
    vec_count(f, nodes, n_nodes, true);
    for (uint32_t n = 0; n < n_nodes; n++) {
        fb_put(f, 1, 8);
        fb_put(f, 0, 8);
    }
    vec_count(f, buffers, n_bufs, true);
    for (uint32_t b = 0; b < n_bufs; b++) {
        const bool data = (b & 1) != 0;
        fb_put(f, data ? 8 * (uint64_t)(b / 2) : 0, 8);
        fb_put(f, data ? 8 : 0, 8);
    }
    fb_finish(f);
    while (f->len % 8 != 0) fb_put(f, 0, 1);
}

/* The stream of the deep column: schema, one batch whose offsets are [0, 1] at every level and whose leaf is 7. */
static cn_status deep_stream_build(struct run_ctx *ctx, struct tmp_stream *s)
{
    CN_TRY(tmp_stream_create(ctx, TMP_REWINDABLE, s));
    deep_schema_meta(&g_fb);
    CN_TRY(message_put(s, g_fb.buf, g_fb.len));
    deep_batch_meta(&g_fb, 8 * (uint64_t)DEEP_DEPTH + 8);
    CN_TRY(message_put(s, g_fb.buf, g_fb.len));
    g_body_len = 0;
    const uint8_t offsets[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    for (uint32_t i = 0; i < DEEP_DEPTH; i++) CN_TRY(body_put(s, offsets, 8));
    const uint8_t seven[8] = {7, 0, 0, 0, 0, 0, 0, 0};
    CN_TRY(body_put(s, seven, 8));
    CN_TRY(body_flush(s));
    const uint8_t eos[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
    CN_TRY(tmp_stream_append(s, (cn_slice){eos, 8}));
    return tmp_stream_seal(s);
}

static void deep_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    static struct tmp_stream stream;
    CN_CHECK(deep_stream_build(&test->base.ctx, &stream) == CN_OK);
    struct io_source src = {.read_at = stream_read_at, .size = stream_size, .ctx = &stream, .ordinal = SOURCE_ORDINAL};
    struct fixture fix;
    fixture_open(&fix, test);
    struct io_options options = {0};
    struct io_reader reader;
    uint64_t rows = 0;
    cn_status status = io_reader_open(&reader, &fix.ctx, IO_FMT_ARROW_STREAM, &options, &src, nullptr);
    bool same = status == CN_OK;
    while (same && (status = io_reader_next(&reader, fix.batch.ptr)) == CN_OK) {
        const struct exec_batch *batch = fix.batch.ptr;
        rows += batch->rows;
        exec_batch_unref(fix.ctx.lobs, fix.batch.ptr);
    }
    io_reader_close(&reader);
    if (status != CN_EOF) printf("  status %d %s\n", status, test->base.error.message);
    printf("  %llu rows, list nested %u deep\n", (unsigned long long)rows, (unsigned)DEEP_DEPTH);
    fixture_close(&fix);
    tmp_stream_drop(&stream);
    *failed |= !(same && status == CN_EOF && rows == 1);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_arrow_ipc_deep)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, deep_body, &test));
    io_test_stop(&test);
}
