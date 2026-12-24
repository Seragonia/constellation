/* CSV and TSV records: where a record ends, and its fields decoded in place. */
#include "io_csv.h"

cn_status io_csv_match(const struct base_src *marker, uint64_t off, cn_slice bytes, bool *same)
{
    uint8_t buf[512];
    *same = off <= marker->len && bytes.len <= marker->len - off;
    for (uint64_t i = 0; *same && i < bytes.len;) {
        uint32_t got = 0;
        uint32_t n = bytes.len - i < sizeof buf ? (uint32_t)(bytes.len - i) : (uint32_t)sizeof buf;
        CN_TRY(marker->read_at(marker, off + i, buf, n, &got));
        if (got == 0) return CN_ERR_INTERNAL;
        *same = memcmp(bytes.ptr + i, buf, got) == 0;
        i += got;
    }
    return CN_OK;
}

enum csv_state : uint8_t {
    CSV_FIELD_START,
    CSV_UNQUOTED,
    CSV_QUOTED,
    CSV_ESCAPED,
    CSV_QUOTE_SEEN, /* a quote inside quotes, when a doubled quote is the escape */
    CSV_AFTER_QUOTE,
};

cn_status io_csv_dialect_from(const struct io_options *options, uint8_t format, struct io_csv_dialect *out,
                              struct base_error *err)
{
    bool tsv = format == IO_FMT_TSV || format == IO_FMT_EDGES;
    uint32_t delimiter = options->delimiter != 0 ? options->delimiter : tsv ? '\t' : ',';
    uint32_t quote = options->quote != 0 ? options->quote : delimiter == '\t' ? 0 : '"';
    uint32_t escape = options->escape != 0 ? options->escape : quote;
    uint32_t comment = options->comment != 0 ? options->comment : format == IO_FMT_EDGES ? '#' : 0;
    if (delimiter > 0x7F || quote > 0x7F || escape > 0x7F || comment > 0x7F)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "CSV delimiter, quote, escape and comment must be ASCII");
    bool clash = delimiter == quote || delimiter == escape || delimiter == comment || delimiter == '\n' ||
                 delimiter == '\r' || (quote != 0 && quote == comment) || (escape != 0 && escape == comment);
    if (clash) return base_error_set(err, CN_ERR_ARGUMENT, 0, "CSV options give one character two roles");
    *out = (struct io_csv_dialect){.delimiter = (uint8_t)delimiter,
                                   .quote = (uint8_t)quote,
                                   .escape = (uint8_t)escape,
                                   .comment = (uint8_t)comment};
    return CN_OK;
}

/* A line end at bytes[pos]: its length, or 0 when a CR is the last byte given and more may follow. */
static uint32_t line_end(const uint8_t *bytes, uint32_t n, uint32_t pos, bool at_end)
{
    if (bytes[pos] == '\n') return 1;
    if (pos + 1 < n) return bytes[pos + 1] == '\n' ? 2 : 1;
    return at_end ? 1 : 0;
}

static uint8_t comment_line(const uint8_t *bytes, uint32_t n, bool at_end, uint32_t *len)
{
    for (uint32_t i = 0; i < n; i++) {
        if (bytes[i] != '\n' && bytes[i] != '\r') continue;
        uint32_t end = line_end(bytes, n, i, at_end);
        if (end == 0) return IO_CSV_MORE;
        *len = i + end;
        return IO_CSV_COMMENT;
    }
    *len = n;
    return at_end ? IO_CSV_COMMENT : IO_CSV_MORE;
}

uint8_t io_csv_find(const struct io_csv_dialect *dialect, const uint8_t *bytes, uint32_t n, bool at_end, uint32_t *len,
                    const char **reason)
{
    *reason = nullptr;
    if (dialect->comment != 0 && n > 0 && bytes[0] == dialect->comment) return comment_line(bytes, n, at_end, len);
    uint8_t state = CSV_FIELD_START;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t byte = bytes[i];
        if (state == CSV_QUOTED) {
            if (byte == dialect->quote)
                state = dialect->escape == dialect->quote ? CSV_QUOTE_SEEN : CSV_AFTER_QUOTE;
            else if (dialect->escape != 0 && byte == dialect->escape)
                state = CSV_ESCAPED;
            continue;
        }
        if (state == CSV_ESCAPED) {
            state = CSV_QUOTED;
            continue;
        }
        if (state == CSV_QUOTE_SEEN) {
            if (byte == dialect->quote) {
                state = CSV_QUOTED;
                continue;
            }
            state = CSV_AFTER_QUOTE;
        }
        if (byte == dialect->delimiter) {
            state = CSV_FIELD_START;
        } else if (byte == '\n' || byte == '\r') {
            uint32_t end = line_end(bytes, n, i, at_end);
            if (end == 0) return IO_CSV_MORE;
            *len = i + end;
            return IO_CSV_RECORD;
        } else if (state == CSV_AFTER_QUOTE) {
            *len = i;
            *reason = "text after a closing quote";
            return IO_CSV_BAD;
        } else if (dialect->quote != 0 && byte == dialect->quote) {
            if (state != CSV_FIELD_START) {
                *len = i;
                *reason = "quote inside an unquoted field";
                return IO_CSV_BAD;
            }
            state = CSV_QUOTED;
        } else {
            state = CSV_UNQUOTED;
        }
    }
    if (!at_end) return IO_CSV_MORE;
    if (state == CSV_QUOTED || state == CSV_ESCAPED) {
        *len = n;
        *reason = "quoted field not closed";
        return IO_CSV_BAD;
    }
    *len = n;
    return IO_CSV_RECORD;
}

cn_status io_csv_fields(const struct io_csv_dialect *dialect, const uint8_t *bytes, uint32_t len,
                        io_csv_field_fn *field, void *ctx)
{
    uint8_t state = CSV_FIELD_START;
    uint32_t begin = 0; /* the raw content, inside the quotes of a quoted field */
    uint32_t end = 0;
    uint32_t decoded = 0;
    bool quoted = false;
    for (uint32_t i = 0; i < len; i++) {
        uint8_t byte = bytes[i];
        if (state == CSV_QUOTED) {
            if (byte == dialect->quote) {
                end = i;
                state = dialect->escape == dialect->quote ? CSV_QUOTE_SEEN : CSV_AFTER_QUOTE;
            } else if (dialect->escape != 0 && byte == dialect->escape) {
                state = CSV_ESCAPED;
            } else {
                decoded++;
            }
        } else if (state == CSV_ESCAPED || (state == CSV_QUOTE_SEEN && byte == dialect->quote)) {
            decoded++;
            state = CSV_QUOTED;
        } else if (byte == dialect->delimiter || byte == '\n' || byte == '\r') {
            if (!quoted) end = i;
            CN_TRY(field(ctx, (cn_slice){bytes + begin, end - begin}, decoded, quoted));
            if (byte != dialect->delimiter) return CN_OK;
            begin = i + 1;
            decoded = 0;
            quoted = false;
            state = CSV_FIELD_START;
        } else if (state == CSV_FIELD_START && dialect->quote != 0 && byte == dialect->quote) {
            quoted = true;
            begin = i + 1;
            state = CSV_QUOTED;
        } else {
            decoded++;
            state = CSV_UNQUOTED;
        }
    }
    // A last record without a line end.
    if (!quoted) end = len;
    return field(ctx, (cn_slice){bytes + begin, end - begin}, decoded, quoted);
}

void io_csv_unescape(const struct io_csv_dialect *dialect, cn_slice raw, uint8_t *dst)
{
    // The record was found whole, so every escape or doubled quote has its byte after it.
    uint32_t out = 0;
    for (uint64_t i = 0; i < raw.len; i++) {
        uint8_t byte = raw.ptr[i];
        if (dialect->escape != 0 && byte == dialect->escape) byte = raw.ptr[++i];
        dst[out++] = byte;
    }
}

struct csv_feed {
    struct io_csv_stream *stream;
    const uint8_t *bytes;
    io_csv_piece_fn *piece;
    io_csv_end_fn *end;
    void *ctx;
    uint32_t run; /* first byte of the content run not yet given, UINT32_MAX for none */
};

static cn_status feed_flush(struct csv_feed *feed, uint32_t pos)
{
    if (feed->run == UINT32_MAX) return CN_OK;
    uint32_t begin = feed->run;
    feed->run = UINT32_MAX;
    uint32_t n = pos - begin;
    if ((uint64_t)feed->stream->decoded + n >= IO_CSV_QUOTED_BIT) return CN_ERR_IMPORT_LIMIT;
    feed->stream->decoded += n;
    return feed->piece(feed->ctx, (cn_slice){feed->bytes + begin, n});
}

static void feed_keep(struct csv_feed *feed, uint32_t pos)
{
    if (feed->run == UINT32_MAX) feed->run = pos;
}

static cn_status feed_field_end(struct csv_feed *feed, uint32_t pos)
{
    CN_TRY(feed_flush(feed, pos));
    struct io_csv_stream *stream = feed->stream;
    CN_TRY(feed->end(feed->ctx, stream->decoded, stream->quoted));
    stream->decoded = 0;
    stream->quoted = false;
    stream->state = CSV_FIELD_START;
    return CN_OK;
}

cn_status io_csv_stream_feed(const struct io_csv_dialect *dialect, struct io_csv_stream *stream, const uint8_t *bytes,
                             uint32_t n, bool at_end, io_csv_piece_fn *piece, io_csv_end_fn *end, void *ctx,
                             uint32_t *used, uint8_t *found, const char **reason)
{
    struct csv_feed feed = {stream, bytes, piece, end, ctx, UINT32_MAX};
    *reason = nullptr;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t byte = bytes[i];
        if (!stream->started) {
            stream->started = true;
            stream->comment = dialect->comment != 0 && byte == dialect->comment;
        }
        bool at_line_end = byte == '\n' || byte == '\r';
        if (at_line_end && (stream->comment || (stream->state != CSV_QUOTED && stream->state != CSV_ESCAPED))) {
            uint32_t len = line_end(bytes, n, i, at_end);
            if (len == 0) {
                *used = i;
                *found = IO_CSV_MORE;
                return feed_flush(&feed, i);
            }
            if (!stream->comment) CN_TRY(feed_field_end(&feed, i));
            *used = i + len;
            *found = stream->comment ? IO_CSV_COMMENT : IO_CSV_RECORD;
            return CN_OK;
        }
        if (stream->comment) continue;
        if (stream->state == CSV_QUOTED) {
            if (byte == dialect->quote) {
                CN_TRY(feed_flush(&feed, i));
                stream->state = dialect->escape == dialect->quote ? CSV_QUOTE_SEEN : CSV_AFTER_QUOTE;
            } else if (dialect->escape != 0 && byte == dialect->escape) {
                CN_TRY(feed_flush(&feed, i));
                stream->state = CSV_ESCAPED;
            } else {
                feed_keep(&feed, i);
            }
            continue;
        }
        if (stream->state == CSV_ESCAPED || (stream->state == CSV_QUOTE_SEEN && byte == dialect->quote)) {
            feed_keep(&feed, i);
            stream->state = CSV_QUOTED;
            continue;
        }
        if (byte == dialect->delimiter) {
            CN_TRY(feed_field_end(&feed, i));
        } else if (stream->state == CSV_AFTER_QUOTE || stream->state == CSV_QUOTE_SEEN ||
                   (dialect->quote && byte == dialect->quote && stream->state != CSV_FIELD_START)) {
            const char *error =
                stream->state == CSV_UNQUOTED ? "quote inside an unquoted field" : "text after a closing quote";
            if (!stream->recover) {
                *used = i;
                *found = IO_CSV_BAD;
                *reason = error;
                return feed_flush(&feed, i);
            }
            if (!stream->rejected) stream->rejected = error;
            stream->state = CSV_UNQUOTED;
        } else if (dialect->quote != 0 && byte == dialect->quote) {
            stream->quoted = true;
            stream->state = CSV_QUOTED;
        } else {
            feed_keep(&feed, i);
            stream->state = CSV_UNQUOTED;
        }
    }
    *used = n;
    CN_TRY(feed_flush(&feed, n));
    if (!at_end) {
        *found = IO_CSV_MORE;
        return CN_OK;
    }
    if (stream->comment) {
        *found = IO_CSV_COMMENT;
        return CN_OK;
    }
    if (stream->state == CSV_QUOTED || stream->state == CSV_ESCAPED) {
        *found = IO_CSV_BAD;
        *reason = "quoted field not closed";
        return CN_OK;
    }
    *found = IO_CSV_RECORD;
    return feed_field_end(&feed, n);
}
