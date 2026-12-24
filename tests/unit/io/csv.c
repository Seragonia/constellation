/* CSV: where each field ends, decode in place each fields, refusals. */
#include "io_csv.h"
#include "io_test.h"

struct field_log {
    const struct io_csv_dialect *dialect;
    char text[256];
    uint32_t len;
};

/* Logs each field unescaped, as [content], or as "content" when quoted. */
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
    // The raw bytes of a quoted field are those inside the quotes.
    uint32_t raw_len = 0;
    CN_CHECK(io_csv_fields(&csv, (const uint8_t *)"\"x\"\"y\"\n", 7, raw_length, &raw_len) == CN_OK && raw_len == 4);

    // Backslash escape, semicolon and comment lines.
    options = (struct io_options){.delimiter = ';', .escape = '\\', .comment = '#'};
    struct io_csv_dialect other;
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &other, &error) == CN_OK);
    CN_CHECK(record_is(&other, "\"a\\\"b\\\\\";c\n", false, IO_CSV_RECORD, 11, "\"a\"b\\\"[c]"));
    CN_CHECK(record_is(&other, "# note, \"x\r\nnext", false, IO_CSV_COMMENT, 12, nullptr));
    CN_CHECK(record_is(&other, "a#b;c\n", false, IO_CSV_RECORD, 6, "[a#b][c]"));
    // TSV: a tab and no quote character, so quotes are content.
    struct io_csv_dialect tsv;
    options = (struct io_options){0};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_TSV, &tsv, &error) == CN_OK);
    CN_CHECK(record_is(&tsv, "a\"b\t\"c\"\n", false, IO_CSV_RECORD, 8, "[a\"b][\"c\"]"));
    // Refused options: two roles on one byte, and a delimiter above ASCII.
    options = (struct io_options){.delimiter = '"'};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &other, &error) == CN_ERR_ARGUMENT);
    options = (struct io_options){.delimiter = 0xE9};
    CN_CHECK(io_csv_dialect_from(&options, IO_FMT_CSV, &other, &error) == CN_ERR_ARGUMENT);
}
