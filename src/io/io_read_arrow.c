/* The arrow reader: the byte form of io_arrow.h, read by position from the source bound with cn_bind_arrow_source, or
 * from the arrow_c byte form an Arrow IPC stream or file converts into at open. */
#include "io_arrow.h"
#include "io_conv.h"
#include "io_read.h"

#include <stdio.h>

enum : uint32_t {
    AR_WIN_BUF = 0,
    AR_BUF_BYTES = 57344,
    AR_WIN_TEXT = AR_BUF_BYTES, /* a column name or a reason, NUL-terminated */
    AR_WIN_DEFS = MEM_SLAB_BYTES - EXEC_COLS_MAX * sizeof(struct exec_col_def),
    AR_HEAD_BYTES = IO_ARROW_MAGIC_BYTES + 4,
};
static_assert(AR_WIN_TEXT + IO_ARROW_NAME_MAX + 1 <= AR_WIN_DEFS);

static struct io_read_arrow *ar_of(struct io_reader_state *reader)
{
    return &reader->u.arrow;
}

static uint8_t *win(const struct io_reader_state *reader, uint32_t at)
{
    return (uint8_t *)reader->window.ptr + at;
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static cn_status corrupt(struct io_reader_state *reader, uint64_t offset)
{
    return io_source_error(reader, CN_ERR_IMPORT_CORRUPT, offset,
                           "not an Arrow stream bound with cn_bind_arrow_source");
}

static bool is_stream_format(uint8_t format)
{
    return format == IO_FMT_ARROW_STREAM || format == IO_FMT_ARROW_FILE;
}

static cn_status stream_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    return tmp_stream_read_at(ctx, off, dst, cap, n);
}

static cn_status stream_size(void *ctx, uint64_t *bytes)
{
    *bytes = ((struct tmp_stream *)ctx)->length;
    return CN_OK;
}

static void stream_close(void *ctx)
{
    (void)ctx;
}

/* n bytes at pos, read into the buffer when they are not all in it. */
static cn_status bytes_at(struct io_reader_state *reader, uint64_t pos, uint32_t n, const uint8_t **out)
{
    struct io_read_arrow *a = ar_of(reader);
    if (pos < a->buf_off || pos - a->buf_off + n > a->buf_len) {
        uint8_t *buf = win(reader, AR_WIN_BUF);
        const struct io_source *in = a->converted ? &a->over : reader->src;
        uint32_t len = 0;
        while (len < AR_BUF_BYTES) {
            uint32_t got = 0;
            cn_status status = in->read_at(in->ctx, pos + len, buf + len, AR_BUF_BYTES - len, &got);
            if (status == CN_EOF || (status == CN_OK && got == 0)) break;
            CN_TRY(status);
            len += got;
        }
        a->buf_off = pos;
        a->buf_len = len;
        if (n > len) return corrupt(reader, pos + len);
    }
    *out = win(reader, AR_WIN_BUF) + (pos - a->buf_off);
    return CN_OK;
}

/* The name of the column whose header starts at *pos, into the text area; *pos moves past the header. */
static cn_status column_at(struct io_reader_state *reader, uint64_t *pos, struct io_column *out)
{
    const uint8_t *p = nullptr;
    CN_TRY(bytes_at(reader, *pos, 4, &p));
    const uint32_t len = rd_u32(p);
    if (len > IO_ARROW_NAME_MAX)
        return io_source_error(reader, CN_ERR_IMPORT_LIMIT, *pos, "Arrow column name above 1,024 bytes");
    CN_TRY(bytes_at(reader, *pos + 4, len + 2, &p));
    uint8_t *name = win(reader, AR_WIN_TEXT);
    memcpy(name, p, len);
    *out = (struct io_column){.name = {name, len}, .tag = p[len], .flags = p[len + 1]};
    *pos += 4 + len + 2;
    return CN_OK;
}

/* An Arrow IPC source, made seekable in the window's first bytes, converted into a temp stream of arrow_c bytes. */
static cn_status convert_stream(struct io_reader_state *reader)
{
    struct io_read_arrow *a = ar_of(reader);
    struct run_ctx *run = &reader->ctx->run;
    struct io_seekable *seekable = (struct io_seekable *)(void *)win(reader, AR_WIN_BUF);
    cn_status status = io_seekable_open(seekable, run, reader->src);
    bool done = status != CN_OK;
    while (!done && status == CN_OK) status = io_seekable_step(seekable, &done);
    if (status == CN_OK) status = tmp_stream_create(run, TMP_REWINDABLE, &a->stream);
    if (status == CN_OK) {
        a->stream_open = true;
        struct io_source in;
        io_seekable_source(seekable, &in);
        struct io_conv_error err = {0};
        status = io_conv_arrow_ipc(run, &in, reader->format == IO_FMT_ARROW_FILE, &a->stream, &err);
        if (status != CN_OK && err.reason != nullptr) status = io_source_error(reader, status, err.offset, err.reason);
    }
    if (status == CN_OK) status = tmp_stream_seal(&a->stream);
    io_seekable_close(seekable);
    if (status != CN_OK) {
        if (a->stream_open) tmp_stream_drop(&a->stream);
        a->stream_open = false;
        return status;
    }
    a->converted = true;
    a->over = (struct io_source){.read_at = stream_read_at,
                                 .size = stream_size,
                                 .close = stream_close,
                                 .ctx = &a->stream,
                                 .ordinal = reader->src->ordinal};
    return CN_OK;
}

cn_status io_arrow_open(struct io_reader_state *reader)
{
    struct io_read_arrow *a = ar_of(reader);
    *a = (struct io_read_arrow){0};
    if (is_stream_format(reader->format)) {
        CN_TRY(convert_stream(reader));
    } else if (reader->src->read_at == nullptr) {
        return corrupt(reader, 0);
    }
    const uint8_t *p = nullptr;
    CN_TRY(bytes_at(reader, 0, AR_HEAD_BYTES, &p));
    if (memcmp(p, IO_ARROW_MAGIC, IO_ARROW_MAGIC_BYTES) != 0) return corrupt(reader, 0);
    a->n_cols = rd_u32(p + IO_ARROW_MAGIC_BYTES);
    a->pos = AR_HEAD_BYTES;
    for (uint32_t i = 0; i < a->n_cols; i++) {
        struct io_column column;
        CN_TRY(column_at(reader, &a->pos, &column));
    }
    return CN_OK;
}

/* status u32, column u32, reason: the reason NUL-terminated in the text area. */
static cn_status failure_at(struct io_reader_state *reader, cn_status *status, uint32_t *column, const char **reason)
{
    struct io_read_arrow *a = ar_of(reader);
    const uint8_t *p = nullptr;
    CN_TRY(bytes_at(reader, a->pos, 11, &p));
    *status = (cn_status)rd_u32(p + 1);
    *column = rd_u32(p + 5);
    const uint32_t len = (uint32_t)p[9] | (uint32_t)p[10] << 8;
    if (len > IO_ARROW_REASON_MAX || *status == CN_OK) return corrupt(reader, a->pos);
    CN_TRY(bytes_at(reader, a->pos + 11, len, &p));
    char *text = (char *)win(reader, AR_WIN_TEXT);
    memcpy(text, p, len);
    text[len] = 0;
    *reason = text;
    a->pos += 11 + len;
    return CN_OK;
}

static cn_status row_failure(struct io_reader_state *reader, uint64_t row, cn_status status, uint32_t column,
                             const char *reason)
{
    if (reader->options->on_error == IO_ON_ERROR_SKIP && reader->options->reject != nullptr)
        return io_row_reject(reader, status, row, column, 0, reason, (cn_slice){nullptr, 0});
    char message[400];
    if (column != 0)
        snprintf(message, sizeof message, "source #%u:%llu:%u: %s", reader->src->ordinal, (unsigned long long)row,
                 column, reason);
    else
        snprintf(message, sizeof message, "source #%u:%llu: %s", reader->src->ordinal, (unsigned long long)row, reason);
    return base_error_set(reader->ctx->run.error, status, 0, message);
}

/* A large value's body into a temp large value the batch takes a reference to. */
static cn_status long_cell(struct io_reader_state *reader, struct exec_batch *out, uint32_t col, uint8_t tag,
                           uint64_t len)
{
    struct io_read_arrow *a = ar_of(reader);
    struct exec_ctx *exec = reader->ctx;
    struct lob_writer lob = {0};
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    lob_loc *loc = (lob_loc *)(void *)value.u.raw;
    cn_status status = lob_write_begin(&lob, &(struct lob_target){.ctx = &exec->run}, tag);
    for (uint64_t done = 0; status == CN_OK && done < len;) {
        const uint32_t n = len - done < AR_BUF_BYTES ? (uint32_t)(len - done) : AR_BUF_BYTES;
        const uint8_t *bytes = nullptr;
        status = bytes_at(reader, a->pos + done, n, &bytes);
        if (status == CN_OK) status = lob_write(&lob, (cn_slice){bytes, n});
        done += n;
    }
    if (status == CN_OK) status = lob_write_end(&lob, loc);
    if (status != CN_OK) {
        lob_write_abort(&lob);
        return status;
    }
    a->pos += len;
    status = exec_lob_ref(exec->lobs, loc);
    if (status != CN_OK) {
        lob_drop_temp(&exec->run, loc);
        return status;
    }
    status = exec_batch_cell_set(exec, out, col, &value);
    exec_lob_unref(exec->lobs, loc);
    return status;
}

static cn_status cell(struct io_reader_state *reader, struct exec_batch *out, uint32_t col)
{
    struct io_read_arrow *a = ar_of(reader);
    const uint64_t start = a->pos;
    const uint8_t *p = nullptr;
    CN_TRY(bytes_at(reader, a->pos, 3, &p));
    if (p[0] == IO_ARROW_LONG) {
        CN_TRY(bytes_at(reader, a->pos, 10, &p));
        const uint8_t tag = p[1];
        uint64_t len = 0;
        for (uint32_t i = 0; i < 8; i++) len |= (uint64_t)p[2 + i] << (8 * i);
        if (len <= FMT_INLINE_VALUE_MAX) return corrupt(reader, start);
        a->pos += 10;
        return long_cell(reader, out, col, tag, len);
    }
    const uint32_t len = (uint32_t)p[1] | (uint32_t)p[2] << 8;
    if (p[0] != IO_ARROW_INLINE || len == 0 || len > FMT_INLINE_VALUE_MAX) return corrupt(reader, start);
    CN_TRY(bytes_at(reader, a->pos + 3, len, &p));
    base_cursor cur = {p, p + len};
    val_ref value;
    if (!val_decode(&cur, &value) || cur.p != cur.end) return corrupt(reader, start);
    a->pos += 3 + len;
    return exec_batch_cell_set(reader->ctx, out, col, &value);
}

cn_status io_arrow_next(struct io_reader_state *reader, struct exec_batch *out)
{
    struct io_read_arrow *a = ar_of(reader);
    const uint8_t *p = nullptr;
    if (a->ended) return CN_EOF;
    struct exec_col_def *defs = (struct exec_col_def *)(void *)win(reader, AR_WIN_DEFS);
    const uint32_t n_defs = a->n_cols + 1 > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : a->n_cols + 1;
    defs[0] = (struct exec_col_def){.kind = EXEC_COL_FIXED8, .flags = FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT};
    for (uint32_t i = 1; i < n_defs; i++) defs[i] = (struct exec_col_def){.kind = EXEC_COL_CELL, .group = (uint16_t)i};
    CN_TRY(exec_batch_init(out, defs, a->n_cols + 1, a->record, reader->batch_no));
    for (;;) {
        const uint64_t start = a->pos;
        CN_TRY(bytes_at(reader, start, 1, &p));
        const uint8_t kind = p[0];
        if (kind == IO_ARROW_END) {
            a->ended = true;
            break;
        }
        if (kind == IO_ARROW_ERROR || kind == IO_ARROW_REJECT) {
            cn_status status = CN_OK;
            uint32_t column = 0;
            const char *reason = nullptr;
            CN_TRY(failure_at(reader, &status, &column, &reason));
            if (kind == IO_ARROW_ERROR) {
                char message[320];
                snprintf(message, sizeof message, "source #%u: %s", reader->src->ordinal, reason);
                return base_error_set(reader->ctx->run.error, status, 0, message);
            }
            reader->counts.rows_read++;
            CN_TRY(row_failure(reader, ++a->record, status, column, reason));
            continue;
        }
        if (kind != IO_ARROW_ROW) return corrupt(reader, start);
        cn_status status = exec_batch_row_begin(out);
        if (status == CN_PENDING) break;
        CN_TRY(status);
        a->pos++;
        // Rows count from 1, as in messages and rejects: sequence 0 is an existing node's in the loader's sort.
        val_ref sequence = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)a->record + 1};
        CN_TRY(exec_batch_cell_set(reader->ctx, out, 0, &sequence));
        for (uint32_t col = 1; col <= a->n_cols; col++) CN_TRY(cell(reader, out, col));
        status = exec_batch_row_end(reader->ctx, out);
        if (status == CN_PENDING) {
            a->pos = start;
            if (out->rows == 0)
                return io_source_error(reader, CN_ERR_IMPORT_LIMIT, start, "Arrow row larger than a batch");
            break;
        }
        CN_TRY(status);
        a->record++;
        reader->counts.rows_read++;
        reader->counts.rows_emitted++;
    }
    if (out->rows == 0 && a->ended) return CN_EOF;
    reader->batch_no++;
    return CN_OK;
}

static cn_status arrow_column(void *ctx, uint64_t index, struct io_column *out)
{
    struct io_reader_state *reader = ctx;
    if (index >= ar_of(reader)->n_cols) return CN_ERR_ARGUMENT;
    uint64_t pos = AR_HEAD_BYTES;
    for (uint64_t i = 0; i < index; i++) CN_TRY(column_at(reader, &pos, out));
    return column_at(reader, &pos, out);
}

cn_status io_arrow_schema(struct io_reader_state *reader, struct io_schema *out)
{
    *out = (struct io_schema){.n_columns = ar_of(reader)->n_cols, .column = arrow_column, .ctx = reader};
    return CN_OK;
}

/* Parked, the reader keeps its position and the converted stream is saved; the buffer is read again. */
cn_status io_arrow_park(struct io_reader_state *reader)
{
    struct io_read_arrow *a = ar_of(reader);
    a->buf_len = 0;
    if (a->stream_open && !a->parked) {
        tmp_stream_save(&a->stream, a->saved);
        a->parked = true;
    }
    return CN_OK;
}

cn_status io_arrow_unpark(struct io_reader_state *reader)
{
    struct io_read_arrow *a = ar_of(reader);
    a->buf_len = 0;
    if (a->parked) {
        CN_TRY(tmp_stream_load(&reader->ctx->run, a->saved, &a->stream));
        a->parked = false;
    }
    return CN_OK;
}

void io_arrow_close(struct io_reader_state *reader)
{
    struct io_read_arrow *a = ar_of(reader);
    if (a->parked) io_drop_saved(&reader->ctx->run, a->saved);
    else if (a->stream_open) tmp_stream_drop(&a->stream);
    *a = (struct io_read_arrow){0};
}
