/* The writers: one entry for every format, the output buffer, and gzip around a text format. A writer's sink is
 * synchronous; a host sink is fed by the operator from what the writer gave it. */
#include <stdio.h>
#include <string.h>

#include "io_write.h"

static struct io_write_state *state_of(struct io_writer *writer)
{
    return (struct io_write_state *)(void *)writer->state;
}

uint32_t io_write_tags(uint8_t tag)
{
    if (tag == FMT_TAG_NULL) return 0;
    if (tag == FMT_TAG_TRUE || tag == FMT_TAG_FALSE) return 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE;
    return 1u << tag;
}

void io_write_column_name(const struct io_schema *schema, uint64_t index, char *out, uint32_t cap)
{
    struct io_column column = {0};
    out[0] = '\0';
    if (schema->column(schema->ctx, index, &column) != CN_OK) return;
    uint64_t n = column.name.len < cap - 1 ? column.name.len : cap - 1;
    memcpy(out, column.name.ptr, n);
    out[n] = '\0';
}

static cn_status lossy(struct base_error *err, const struct io_schema *schema, uint64_t index, const char *why)
{
    char name[65];
    char message[200];
    io_write_column_name(schema, index, name, sizeof name);
    (void)snprintf(message, sizeof message, "column '%s' %s", name, why);
    return base_error_set(err, CN_ERR_EXPORT_LOSSY, 0, message);
}

cn_status io_write_lossy(struct io_write_state *w, const char *why)
{
    return lossy(w->ctx->run.error, w->schema, w->col, why);
}

static uint32_t format_tags(uint8_t format)
{
    return format == IO_FMT_PARQUET ? io_write_pq_tags() : io_write_text_tags(format);
}

static bool format_written(uint8_t format)
{
    return format == IO_FMT_CSV || format == IO_FMT_TSV || format == IO_FMT_NTRIPLES || format == IO_FMT_NQUADS ||
           format == IO_FMT_PARQUET;
}

cn_status io_writer_check(uint8_t format, const struct io_options *options, const struct io_schema *schema,
                          struct base_error *err)
{
    if (!format_written(format)) return base_error_set(err, CN_ERR_UNSUPPORTED, 0, "this export format is not available yet");
    uint8_t codec = options->outer_codec;
    bool text = format != IO_FMT_PARQUET;
    if (text ? codec != IO_CODEC_NONE && codec != IO_CODEC_GZIP
             : codec != IO_CODEC_NONE && codec != IO_CODEC_SNAPPY && codec != IO_CODEC_GZIP)
        return base_error_set(err, CN_ERR_UNSUPPORTED, 0,
                              text ? "a text export is compressed with gzip only"
                                   : "a Parquet export is compressed with snappy or gzip only");
    uint64_t want = format == IO_FMT_NTRIPLES ? 3 : format == IO_FMT_NQUADS ? 4 : 0;
    if (want != 0 && schema->n_columns != want)
        return base_error_set(err, CN_ERR_EXPORT_LOSSY, 0,
                              want == 3 ? "N-Triples takes three columns: subject, predicate and object"
                                        : "N-Quads takes four columns: subject, predicate, object and graph");
    if (schema->n_columns == 0) return base_error_set(err, CN_ERR_EXPORT_LOSSY, 0, "an export needs a column");
    const uint32_t allowed = format_tags(format) | 1u << FMT_TAG_NULL;
    for (uint64_t i = 0; i < schema->n_columns; i++) {
        struct io_column column = {0};
        CN_TRY(schema->column(schema->ctx, i, &column));
        if ((io_write_tags(column.tag) & ~allowed) != 0) return lossy(err, schema, i, "has no exact form in this format");
    }
    return CN_OK;
}

static cn_status writer_start(struct io_write_state *w, const struct io_options *options)
{
    struct exec_ctx *ctx = w->ctx;
    uint8_t format = w->format;
    CN_TRY(io_writer_check(format, options, w->schema, ctx->run.error));
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &w->work));
    if (format == IO_FMT_PARQUET) return io_write_pq_open(w, options->outer_codec);
    w->codec = options->outer_codec;
    if (w->codec != IO_CODEC_NONE) {
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &w->zout));
        CN_TRY(io_codec_open((struct io_codec *)w->work.ptr, &ctx->run, w->codec, false, UINT64_MAX));
        w->codec_open = true;
    }
    if (format == IO_FMT_CSV || format == IO_FMT_TSV)
        CN_TRY(io_csv_dialect_from(options, format == IO_FMT_TSV, &w->dialect, ctx->run.error));
    return io_write_text_open(w);
}

cn_status io_writer_open(struct io_writer *writer, struct exec_ctx *ctx, uint8_t format,
                         const struct io_options *options, struct io_sink *sink, const struct io_schema *schema)
{
    struct io_write_state *w = state_of(writer);
    *w = (struct io_write_state){.ctx = ctx,
                                 .sink = sink,
                                 .schema = schema,
                                 .n_cols = (uint32_t)schema->n_columns,
                                 .null_text = options->null_text,
                                 .format = format,
                                 .header = options->header};
    cn_status status = writer_start(w, options);
    w->failed = status != CN_OK;
    return status;
}

/* The buffer through the codec: every input byte taken, and at the end every output byte given. */
static cn_status codec_feed(struct io_write_state *w, bool end)
{
    const uint8_t *in = (const uint8_t *)w->work.ptr + IO_WRITE_BUF_AT;
    uint32_t pos = 0;
    for (bool done = false;;) {
        uint32_t used = 0, out_len = 0;
        CN_TRY(io_codec_run((struct io_codec *)w->work.ptr, (cn_slice){in + pos, w->len - pos}, end, w->zout.ptr,
                            MEM_SLAB_BYTES, &used, &out_len, &done));
        pos += used;
        if (out_len > 0) CN_TRY(w->sink->write(w->sink->ctx, w->zout.ptr, out_len));
        if (end ? done : pos == w->len && out_len == 0) break;
        if (used == 0 && out_len == 0) return CN_ERR_INTERNAL;
    }
    w->len = 0;
    return CN_OK;
}

cn_status io_write_flush(struct io_write_state *w, bool end)
{
    if (w->codec_open) return codec_feed(w, end);
    if (w->len == 0) return CN_OK;
    uint32_t n = w->len;
    w->len = 0;
    return w->sink->write(w->sink->ctx, (const uint8_t *)w->work.ptr + IO_WRITE_BUF_AT, n);
}

cn_status io_write_put(struct io_write_state *w, const uint8_t *bytes, uint64_t n)
{
    while (n > 0) {
        if (w->len == IO_WRITE_BUF_BYTES) CN_TRY(io_write_flush(w, false));
        uint32_t room = IO_WRITE_BUF_BYTES - w->len;
        uint32_t take = n < room ? (uint32_t)n : room;
        memcpy((uint8_t *)w->work.ptr + IO_WRITE_BUF_AT + w->len, bytes, take);
        w->len += take;
        bytes += take;
        n -= take;
    }
    return CN_OK;
}

cn_status io_writer_push(struct io_writer *writer, const struct exec_batch *batch)
{
    struct io_write_state *w = state_of(writer);
    if (w->failed) return CN_ERR_INTERNAL;
    const uint16_t *sel = batch->has_sel ? exec_batch_sel((struct exec_batch *)batch) : nullptr;
    const uint32_t n = batch->has_sel ? batch->n_sel : batch->rows;
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < n && status == CN_OK; i++) {
        uint32_t row = sel != nullptr ? sel[i] : i;
        status = w->format == IO_FMT_PARQUET ? io_write_pq_row(w, batch, row) : io_write_text_row(w, batch, row);
        if (status == CN_OK) w->rows++;
    }
    if (status == CN_OK && w->ctx->run.cancel != nullptr && atomic_load(w->ctx->run.cancel) != 0)
        status = CN_ERR_CANCELLED;
    w->failed = status != CN_OK;
    return status;
}

cn_status io_writer_park(struct io_writer *)
{
    return CN_OK;
}

cn_status io_writer_unpark(struct io_writer *)
{
    return CN_OK;
}

uint64_t io_writer_rows(const struct io_writer *writer)
{
    return ((const struct io_write_state *)(const void *)writer->state)->rows;
}

cn_status io_writer_close(struct io_writer *writer, bool commit)
{
    struct io_write_state *w = state_of(writer);
    if (w->ctx == nullptr) return CN_OK;
    const bool keep = commit && !w->failed;
    cn_status status = CN_OK;
    if (keep) status = w->format == IO_FMT_PARQUET ? io_write_pq_finish(w) : io_write_flush(w, true);
    if (w->format == IO_FMT_PARQUET) io_write_pq_close(w);
    if (w->codec_open) io_codec_close((struct io_codec *)w->work.ptr);
    struct run_ctx *run = &w->ctx->run;
    if (w->zout.ptr != nullptr) mem_slab_put(run->runtime, run->account, w->zout);
    if (w->work.ptr != nullptr) mem_slab_put(run->runtime, run->account, w->work);
    cn_status finished = w->sink->finish(w->sink->ctx, keep && status == CN_OK);
    *w = (struct io_write_state){0};
    if (!keep) return CN_OK;
    return status != CN_OK ? status : finished;
}
