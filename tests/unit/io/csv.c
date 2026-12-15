/* CSV records: where each ends, its fields decoded in place, the refusals; and the splitter's ranges against one
 * sequential scan. */
#include "io_csv.h"
#include "io_test.h"

struct field_log {
    const struct io_csv_dialect *dialect;
    char text[256];
    uint32_t len;
};

/* Logs each field unescaped, as [content] or "content" when quoted. */
static cn_status log_field(void *ctx, cn_slice content, uint32_t decoded_len, bool quoted)
{
    struct field_log *log = ctx;
    uint8_t decoded[256];
    if (quoted)
        io_csv_unescape(log->dialect, content, decoded);
    else if (decoded_len != content.len)
        return CN_ERR_INTERNAL;
    else
        memcpy(decoded, content.ptr, content.len);
    int n = snprintf(log->text + log->len, sizeof(log->text) - log->len, quoted ? "\"%.*s\"" : "[%.*s]",
                     (int)decoded_len, (const char *)decoded);
    log->len += (uint32_t)n;
    return CN_OK;
}

/* The first record of text: its kind, length and fields. */
static bool record_is(const struct io_csv_dialect *dialect, const char *text, bool at_end, uint8_t kind,
                      uint32_t want_len, const char *fields)
{
    const uint8_t *bytes = (const uint8_t *)text;
    uint32_t n = (uint32_t)strlen(text);
    uint32_t len = 0;
    const char *reason = nullptr;
    uint8_t found = io_csv_find(dialect, bytes, n, at_end, &len, &reason);
    struct field_log log = {.dialect = dialect};
    if (found == IO_CSV_RECORD && io_csv_fields(dialect, bytes, len, log_field, &log) != CN_OK) return false;
    bool ok = found == kind && (kind == IO_CSV_MORE || len == want_len) &&
              (fields == nullptr || strcmp(log.text, fields) == 0);
    if (!ok) printf("  %s: got %u len %u fields %s\n", text, found, len, log.text);
    return ok;
}

static cn_status raw_length(void *ctx, cn_slice content, uint32_t decoded_len, bool quoted)
{
    *(uint32_t *)ctx = quoted && decoded_len == 3 ? (uint32_t)content.len : 0;
    return CN_OK;
}

CN_TEST(u_io_csv_records)
{
    struct base_error error = {0};
    struct io_options options = {0};
    struct io_csv_dialect csv;
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &csv, &error) == CN_OK);
    CN_CHECK(record_is(&csv, "a,b\nc", false, IO_CSV_RECORD, 4, "[a][b]"));
    CN_CHECK(record_is(&csv, "a,b\r\nc", false, IO_CSV_RECORD, 5, "[a][b]"));
    CN_CHECK(record_is(&csv, "a\rb", false, IO_CSV_RECORD, 2, "[a]"));
    CN_CHECK(record_is(&csv, "a,b\r", false, IO_CSV_MORE, 0, nullptr)); // the next byte may be the LF
    CN_CHECK(record_is(&csv, "a,b\r", true, IO_CSV_RECORD, 4, "[a][b]"));
    CN_CHECK(record_is(&csv, "\"x\"\"y\",\"\",,\"l1\nl2\"\n", false, IO_CSV_RECORD, 19, "\"x\"y\"\"\"[]\"l1\nl2\""));
    CN_CHECK(record_is(&csv, "\"a\rb\",c\nd", false, IO_CSV_RECORD, 8, "\"a\rb\"[c]"));
    CN_CHECK(record_is(&csv, "\n", false, IO_CSV_RECORD, 1, "[]"));
    CN_CHECK(record_is(&csv, "a,b", false, IO_CSV_MORE, 0, nullptr));
    CN_CHECK(record_is(&csv, "a,b", true, IO_CSV_RECORD, 3, "[a][b]"));
    CN_CHECK(record_is(&csv, "\"a\"\"", false, IO_CSV_MORE, 0, nullptr)); // a doubled quote or the closing one
    CN_CHECK(record_is(&csv, "ab\"c\n", false, IO_CSV_BAD, 2, nullptr));
    CN_CHECK(record_is(&csv, "\"ab\"c\n", false, IO_CSV_BAD, 4, nullptr));
    CN_CHECK(record_is(&csv, "\"ab\n", true, IO_CSV_BAD, 4, nullptr));
    // A quoted field's raw bytes are those inside the quotes.
    uint32_t raw_len = 0;
    CN_CHECK(io_csv_fields(&csv, (const uint8_t *)"\"x\"\"y\"\n", 7, raw_length, &raw_len) == CN_OK && raw_len == 4);

    // A backslash escape, a semicolon and comment lines.
    options = (struct io_options){.delimiter = ';', .escape = '\\', .comment = '#'};
    struct io_csv_dialect other;
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &other, &error) == CN_OK);
    CN_CHECK(record_is(&other, "\"a\\\"b\\\\\";c\n", false, IO_CSV_RECORD, 11, "\"a\"b\\\"[c]"));
    CN_CHECK(record_is(&other, "# note, \"x\r\nnext", false, IO_CSV_COMMENT, 12, nullptr));
    CN_CHECK(record_is(&other, "a#b;c\n", false, IO_CSV_RECORD, 6, "[a#b][c]"));
    // TSV: a tab and no quote, so quotes are content.
    struct io_csv_dialect tsv;
    options = (struct io_options){0};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_TSV, &tsv, &error) == CN_OK);
    CN_CHECK(record_is(&tsv, "a\"b\t\"c\"\n", false, IO_CSV_RECORD, 8, "[a\"b][\"c\"]"));
    // Refused options: two roles on one byte, a delimiter above ASCII.
    options = (struct io_options){.delimiter = '"'};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &other, &error) == CN_ERR_ARGUMENT);
    options = (struct io_options){.delimiter = 0xE9};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &other, &error) == CN_ERR_ARGUMENT);
}

enum : uint32_t { CSV_TEXT_MAX = 400000 };
static uint8_t g_text[CSV_TEXT_MAX];

struct memory_source {
    const uint8_t *bytes;
    uint64_t len;
};

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status memory_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct memory_source *src = ctx;
    *n = 0;
    if (off >= src->len) return CN_EOF;
    // Short reads, so the splitter's refill loop runs.
    uint32_t give = cap < 1000 ? cap : 1000;
    *n = src->len - off < give ? (uint32_t)(src->len - off) : give;
    memcpy(dst, src->bytes + off, *n);
    return CN_OK;
}

// cppcheck-suppress constParameterCallback ; io_source fixes the signature
static cn_status memory_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((const struct memory_source *)ctx)->len;
    return CN_OK;
}

/* Record starts of the whole text by one sequential scan; returns how many. */
static uint32_t record_starts(const struct io_csv_dialect *dialect, uint32_t len, uint32_t *starts, uint32_t max)
{
    uint32_t count = 0;
    uint32_t first = len >= 3 && !memcmp(g_text, "\xEF\xBB\xBF", 3) ? 3 : 0;
    for (uint32_t pos = first; pos < len && count < max;) {
        uint32_t rec = 0;
        const char *reason = nullptr;
        uint8_t found = io_csv_find(dialect, g_text + pos, len - pos, true, &rec, &reason);
        if (found == IO_CSV_RECORD) starts[count++] = pos;
        pos += rec;
    }
    return count;
}

static void split_body(void *arg, uint32_t, int *failed)
{
    struct io_test *test = arg;
    // Records with quoted line ends, doubled quotes, CRLF and comment lines; a BOM first.
    uint32_t len = 3;
    static const uint8_t bom[] = {0xEF, 0xBB, 0xBF};
    memcpy(g_text, bom, sizeof(bom));
    for (uint32_t row = 0; len < 300000; row++) {
        int n = row % 7 == 3 ? snprintf((char *)g_text + len, CSV_TEXT_MAX - len, "# comment %u, \"\n", row)
                : row % 5 == 0
                    ? snprintf((char *)g_text + len, CSV_TEXT_MAX - len, "%u,\"multi\nline, \"\"%u\"\"\"\r\n", row, row)
                    : snprintf((char *)g_text + len, CSV_TEXT_MAX - len, "%u,plain %u\n", row, row * 31);
        len += (uint32_t)n;
    }
    static uint32_t starts[40000];
    struct io_options options = {.comment = '#'};
    struct io_csv_dialect dialect;
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &dialect, &test->base.error) == CN_OK);
    uint32_t n_records = record_starts(&dialect, len, starts, 40000);
    struct memory_source memory = {g_text, len};
    struct io_source src = {.read_at = memory_read_at, .size = memory_size, .ctx = &memory};
    struct io_splitter splitter;
    for (uint32_t range_bytes = 1; range_bytes <= 100000; range_bytes *= 10) {
        CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_CSV, &options, &src, range_bytes) == CN_OK);
        struct io_range range;
        uint64_t expect_begin = 0;
        uint64_t records = 0;
        cn_status status;
        while ((status = io_split_next(&splitter, &range)) == CN_OK) {
            CN_CHECK(range.begin == expect_begin && range.end > range.begin && range.first_record == records);
            // Every range after the first starts at a record or a comment line found by the sequential scan.
            if (range.begin > 0 && records < n_records) CN_CHECK(starts[records] >= range.begin);
            while (records < n_records && starts[records] < range.end) records++;
            expect_begin = range.end;
        }
        CN_CHECK(status == CN_EOF && expect_begin == len && records == n_records);
        io_split_close(&splitter);
    }
    static const char tabs[] = "a\tsay \"hi\"\nb\t\"two\nc\t3\n";
    memcpy(g_text, tabs, sizeof tabs - 1);
    memory.len = sizeof tabs - 1;
    options = (struct io_options){0};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_TSV, &dialect, &test->base.error) == CN_OK);
    n_records = record_starts(&dialect, (uint32_t)memory.len, starts, 40000);
    CN_CHECK(n_records == 3);
    for (uint32_t size = 1; size <= 100; size++) {
        struct io_range part;
        CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_TSV, &options, &src, size) == CN_OK);
        uint32_t seen = 0;
        cn_status status;
        while ((status = io_split_next(&splitter, &part)) == CN_OK) {
            CN_CHECK(seen < n_records && part.first_record == seen && part.begin == starts[seen]);
            while (seen < n_records && starts[seen] < part.end) seen++;
        }
        io_split_close(&splitter);
        CN_CHECK(status == CN_EOF && seen == n_records);
    }
    static const char edges[] = "# graph\n1\t2\n2\t3\n";
    memcpy(g_text, edges, sizeof edges - 1);
    memory.len = sizeof edges - 1;
    struct io_range edge;
    CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_EDGES, &options, &src, 1) == CN_OK);
    CN_CHECK(io_split_next(&splitter, &edge) == CN_OK && edge.end == 8);
    CN_CHECK(io_split_next(&splitter, &edge) == CN_OK && edge.first_record == 0);
    CN_CHECK(io_split_next(&splitter, &edge) == CN_OK && edge.first_record == 1);
    io_split_close(&splitter);
    // A record longer than the window: the rest of the source is one range.
    memset(g_text, 'x', CSV_TEXT_MAX);
    static const uint8_t two[] = {'a', '\n', 'b', '\n'};
    memcpy(g_text, two, sizeof(two));
    g_text[CSV_TEXT_MAX - 1] = '\n';
    memory.len = CSV_TEXT_MAX;
    struct io_range range;
    CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_CSV, &options, &src, 2) == CN_OK);
    CN_CHECK(io_split_next(&splitter, &range) == CN_OK && range.begin == 0 && range.end == 2);
    CN_CHECK(io_split_next(&splitter, &range) == CN_OK && range.begin == 2 && range.end == 4);
    CN_CHECK(io_split_next(&splitter, &range) == CN_OK && range.begin == 4 && range.end == CSV_TEXT_MAX);
    CN_CHECK(io_split_next(&splitter, &range) == CN_EOF);
    io_split_close(&splitter);
    // A quote left open fails with its offset.
    static const uint8_t open_quote[] = {'a', '\n', '"', 'b', '\n'};
    memcpy(g_text, open_quote, sizeof(open_quote));
    // cppcheck-suppress redundantAssignment ; the splitter reads memory through src
    memory.len = 5;
    CN_CHECK(io_split_open(&splitter, &test->base.ctx, IO_FMT_CSV, &options, &src, 1) == CN_OK);
    CN_CHECK(io_split_next(&splitter, &range) == CN_OK);
    CN_CHECK(io_split_next(&splitter, &range) == CN_ERR_IMPORT_CORRUPT && test->base.error.position == 5);
    io_split_close(&splitter);
    CN_CHECK(tmp_test_balanced(&test->base, 0));
}

CN_TEST(u_io_csv_split)
{
    static struct io_test test;
    CN_CHECK(io_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, split_body, &test));
    io_test_stop(&test);
}
