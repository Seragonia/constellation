/* io_reader: the format dispatch, row errors and rejects. */
#include "io_read.h"

#include <stdio.h>

static struct io_reader_state *reader_state(struct io_reader *reader)
{
    return (struct io_reader_state *)reader->state;
}

static const char *format_name(uint8_t format)
{
    static const char *const names[] = {
        "",       "CSV",  "TSV",     "edge list",        "JSON Lines",     "JSON",    "Parquet", "N-Triples", "N-Quads",
        "Turtle", "TriG", "Arrow C", "Arrow IPC stream", "Arrow IPC file", "GraphML", "RDF/XML", "JSON-LD"};
    return format < sizeof(names) / sizeof(names[0]) ? names[format] : "unknown";
}

static bool is_arrow(uint8_t format)
{
    return format == IO_FMT_ARROW_C || format == IO_FMT_ARROW_STREAM || format == IO_FMT_ARROW_FILE;
}

/* The text formats the CSV reader frames: JSON Lines and N-Quads as one field per line, Turtle and TriG by statement;
 * JSON and GraphML documents staged as JSON Lines, RDF/XML and JSON-LD staged as N-Quads. */
static bool is_csv(uint8_t format)
{
    return format == IO_FMT_CSV || format == IO_FMT_TSV || format == IO_FMT_EDGES || format == IO_FMT_JSONL ||
           format == IO_FMT_JSON || format == IO_FMT_GRAPHML || format == IO_FMT_NTRIPLES || format == IO_FMT_NQUADS ||
           format == IO_FMT_TURTLE || format == IO_FMT_TRIG || format == IO_FMT_JSONLD || format == IO_FMT_RDFXML;
}

cn_status io_reader_open(struct io_reader *reader, struct exec_ctx *ctx, uint8_t format,
                         const struct io_options *options, struct io_source *src, const struct io_range *range)
{
    struct io_reader_state *state = reader_state(reader);
    *state = (struct io_reader_state){.ctx = ctx,
                                      .options = options,
                                      .src = src,
                                      .format = format,
                                      .range = range != nullptr ? *range : (struct io_range){.end = UINT64_MAX}};
    if (!is_csv(format) && format != IO_FMT_PARQUET && !is_arrow(format)) {
        char message[96];
        snprintf(message, sizeof(message), "format %s is not available in this build for reading", format_name(format));
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, message);
    }
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &state->window));
    if (is_arrow(format)) return io_arrow_open(state);
    return is_csv(format) ? io_csv_open(state) : io_parquet_open(state);
}

cn_status io_reader_next(struct io_reader *reader, struct exec_batch *out)
{
    struct io_reader_state *state = reader_state(reader);
    if (is_arrow(state->format)) return io_arrow_next(state, out);
    return is_csv(state->format) ? io_csv_next(state, out) : io_parquet_next(state, out);
}

cn_status io_reader_schema(struct io_reader *reader, struct io_schema *out)
{
    struct io_reader_state *state = reader_state(reader);
    if (is_arrow(state->format)) return io_arrow_schema(state, out);
    return is_csv(state->format) ? io_csv_schema(state, out) : io_parquet_schema(state, out);
}

void io_reader_counts(const struct io_reader *reader, struct io_counts *out)
{
    *out = ((const struct io_reader_state *)reader->state)->counts;
}

/* A parked reader holds nothing but its handle: what it needs again is in temp or read again from the source. */
cn_status io_reader_park(struct io_reader *reader)
{
    struct io_reader_state *state = reader_state(reader);
    if (state->window.ptr == nullptr) return CN_OK;
    CN_TRY(is_arrow(state->format) ? io_arrow_park(state)
           : is_csv(state->format) ? io_csv_park(state)
                                   : io_parquet_park(state));
    mem_slab_put(state->ctx->run.runtime, state->ctx->run.account, state->window);
    state->window = (mem_slab){0};
    return CN_OK;
}

cn_status io_reader_unpark(struct io_reader *reader)
{
    struct io_reader_state *state = reader_state(reader);
    if (state->window.ptr != nullptr) return CN_OK;
    CN_TRY(mem_slab_get(state->ctx->run.runtime, state->ctx->run.account, &state->window));
    if (is_arrow(state->format)) return io_arrow_unpark(state);
    return is_csv(state->format) ? io_csv_unpark(state) : io_parquet_unpark(state);
}

void io_reader_close(struct io_reader *reader)
{
    struct io_reader_state *state = reader_state(reader);
    if (state->ctx == nullptr) return;
    if (is_csv(state->format)) io_csv_close(state);
    if (state->format == IO_FMT_PARQUET) io_parquet_close(state);
    if (is_arrow(state->format)) io_arrow_close(state);
    if (state->window.ptr != nullptr) mem_slab_put(state->ctx->run.runtime, state->ctx->run.account, state->window);
    *state = (struct io_reader_state){0};
}

/* sample escaped: printable ASCII as is, '"' and '\' escaped, other bytes as \xHH; cut at max bytes. */
static uint32_t escape_sample(cn_slice sample, char *out, uint32_t max)
{
    uint32_t len = 0;
    for (uint64_t i = 0; i < sample.len; i++) {
        uint8_t byte = sample.ptr[i];
        char piece[5];
        uint32_t n = byte == '"' || byte == '\\'   ? (uint32_t)snprintf(piece, sizeof(piece), "\\%c", byte)
                     : byte >= 0x20 && byte < 0x7F ? (uint32_t)snprintf(piece, sizeof(piece), "%c", byte)
                                                   : (uint32_t)snprintf(piece, sizeof(piece), "\\x%02X", byte);
        if (len + n > max) break;
        memcpy(out + len, piece, n);
        len += n;
    }
    out[len] = '\0';
    return len;
}

cn_status io_row_error(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column, uint64_t offset,
                       const char *reason, cn_slice sample)
{
    char escaped[IO_ERROR_SAMPLE_BYTES + 1];
    escape_sample(sample, escaped, IO_ERROR_SAMPLE_BYTES);
    char where[64];
    if (column != 0)
        snprintf(where, sizeof(where), "%llu:%u", (unsigned long long)row, column);
    else
        snprintf(where, sizeof(where), "%llu", (unsigned long long)row);
    char message[512];
    snprintf(message, sizeof(message), "source #%u:%s: %s at byte %llu: \"%s\"", reader->src->ordinal, where, reason,
             (unsigned long long)offset, escaped);
    base_error_set(reader->ctx->run.error, code, 0, message);
    reader->ctx->run.error->position = offset;
    return code;
}

cn_status io_source_error(struct io_reader_state *reader, cn_status code, uint64_t offset, const char *reason)
{
    char message[320];
    snprintf(message, sizeof(message), "source #%u: %s at byte %llu", reader->src->ordinal, reason,
             (unsigned long long)offset);
    base_error_set(reader->ctx->run.error, code, 0, message);
    reader->ctx->run.error->position = offset;
    return code;
}

void io_drop_saved(struct run_ctx *ctx, uint8_t saved[TMP_SAVED_BYTES])
{
    bool any = false;
    for (uint32_t i = 0; i < TMP_SAVED_BYTES; i++) any |= saved[i] != 0;
    struct tmp_stream stream;
    if (any && tmp_stream_load(ctx, saved, &stream) == CN_OK) tmp_stream_drop(&stream);
    memset(saved, 0, TMP_SAVED_BYTES);
}

static cn_status builder_piece(void *ctx, cn_slice piece)
{
    return val_builder_append(ctx, piece);
}

cn_status io_set_long(struct io_reader_state *reader, struct exec_batch *batch, uint32_t col, uint8_t tag,
                      io_pieces_fn *pieces, void *ctx)
{
    struct val_builder builder = {0};
    val_ref value = {0};
    cn_status status = val_builder_init(&builder, &reader->ctx->run, tag);
    if (status == CN_OK) status = pieces(ctx, builder_piece, &builder);
    if (status == CN_OK) status = val_builder_finish(&builder, &value);
    if (status == CN_OK) status = io_set_value(reader, batch, col, &value);
    val_builder_close(&builder);
    return status;
}

cn_status io_set_value(struct io_reader_state *reader, struct exec_batch *batch, uint32_t col, const val_ref *value)
{
    struct exec_ctx *exec = reader->ctx;
    if (value->tag != FMT_TAG_LOB_REF) return exec_batch_cell_set(exec, batch, col, value);
    lob_loc loc;
    memcpy(&loc, value->u.raw, sizeof(loc));
    cn_status status = exec_lob_ref(exec->lobs, &loc);
    if (status != CN_OK) {
        lob_drop_temp(&exec->run, &loc);
        return status;
    }
    status = exec_batch_cell_set(exec, batch, col, value);
    exec_lob_unref(exec->lobs, &loc);
    return status;
}

/* Text inside a quoted CSV field: each quote doubled. */
static cn_status write_doubled(void *ctx, cn_slice text)
{
    struct io_sink *sink = ctx;
    uint64_t start = 0;
    for (uint64_t i = 0; i <= text.len; i++) {
        if (i < text.len && text.ptr[i] != '"') continue;
        // Up to and with the quote, which then starts the next piece, so it is written twice.
        uint64_t end = i < text.len ? i + 1 : i;
        if (end > start) CN_TRY(sink->write(sink->ctx, text.ptr + start, (uint32_t)(end - start)));
        start = i;
    }
    return CN_OK;
}

static cn_status slice_pieces(void *ctx, io_piece_fn *piece, void *piece_ctx)
{
    return piece(piece_ctx, *(const cn_slice *)ctx);
}

cn_status io_row_reject_pieces(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column,
                               uint64_t offset, const char *reason, io_pieces_fn *raw, void *raw_ctx, cn_slice sample)
{
    const struct io_options *options = reader->options;
    if (options->on_error != IO_ON_ERROR_SKIP || options->reject == nullptr)
        return io_row_error(reader, code, row, column, offset, reason, sample);
    reader->counts.rows_rejected++;
    if (reader->counts.rows_rejected > options->reject_limit)
        return io_row_error(reader, CN_ERR_IMPORT_LIMIT, row, column, offset, "more rejected rows than the limit",
                            sample);
    struct io_sink *sink = options->reject;
    char head[96];
    int n = snprintf(head, sizeof(head), "%u,%llu,%llu,\"", reader->src->ordinal, (unsigned long long)row,
                     (unsigned long long)offset);
    CN_TRY(sink->write(sink->ctx, (const uint8_t *)head, (uint32_t)n));
    CN_TRY(write_doubled(sink, (cn_slice){(const uint8_t *)reason, strlen(reason)}));
    CN_TRY(sink->write(sink->ctx, (const uint8_t *)"\",\"", 3));
    CN_TRY(raw(raw_ctx, write_doubled, sink));
    return sink->write(sink->ctx, (const uint8_t *)"\"\n", 2);
}

cn_status io_row_reject(struct io_reader_state *reader, cn_status code, uint64_t row, uint32_t column, uint64_t offset,
                        const char *reason, cn_slice raw)
{
    return io_row_reject_pieces(reader, code, row, column, offset, reason, slice_pieces, &raw, raw);
}
