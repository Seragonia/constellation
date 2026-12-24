/* The COPY (query) TO and COPY GRAPH TO operators. FileWrite gives the columns of the query to the writer of the
 * format, which writes to a file under the write grant or to a host sink. ParquetWrite is the same operator over the
 * rows of a ParquetTranspose and a Sort, for Parquet and Arrow IPC. The relationships of a CSV pair go to a second
 * target. A host sink takes its bytes on the host thread, one slab per handoff, and the writer cannot wait for that in
 * the middle of a value. So the writer fills a temp stream, and when the input ends the operator hands each stream to
 * its host and then finishes the sinks. ParquetTranspose cuts the rows into row groups. It gives each non-null cell as
 * a row (group, column, row, value) and the size of each group as (group, -1, rows, null), so that the Sort above makes
 * them column-major. */
#include <stdio.h>
#include <string.h>

#include "exec_internal.h"
#include "io.h"
#include "ld_internal.h"

enum : uint32_t { EXPORT_TEXT_BYTES = 32768, EXPORT_NAME_BYTES = 16384, EXPORT_MESSAGE_MAX = 160 };

enum export_stage : uint8_t { EX_START, EX_WRITE, EX_DRAIN, EX_FINISH, EX_EMIT, EX_DONE };

struct export_word {
    const char *word;
    uint8_t value;
};

static const struct export_word export_formats[] = {
    {"csv", IO_FMT_CSV},
    {"tsv", IO_FMT_TSV},
    {"edges", IO_FMT_EDGES},
    {"jsonl", IO_FMT_JSONL},
    {"json", IO_FMT_JSON},
    {"parquet", IO_FMT_PARQUET},
    {"ntriples", IO_FMT_NTRIPLES},
    {"nquads", IO_FMT_NQUADS},
    {"turtle", IO_FMT_TURTLE},
    {"trig", IO_FMT_TRIG},
    {"arrow_c", IO_FMT_ARROW_C},
    {"arrow_stream", IO_FMT_ARROW_STREAM},
    {"arrow_file", IO_FMT_ARROW_FILE},
    {"graphml", IO_FMT_GRAPHML},
    {"rdfxml", IO_FMT_RDFXML},
    {"jsonld", IO_FMT_JSONLD},
};
static const struct export_word export_codecs[] = {
    {"none", IO_CODEC_NONE}, {"gzip", IO_CODEC_GZIP}, {"snappy", IO_CODEC_SNAPPY}};

/* A target: the writer's sink, which is the file or the spool of a host sink. */
struct export_out {
    struct io_file file;
    struct io_sink sink;
    struct io_sink path_sink; /* the file's own, finished once every target has its bytes */
    struct io_sink host;
    struct tmp_stream spool;
    cn_slice path;
    bool to_host, spool_open, written;
};

struct export_state {
    struct exec_ctx *ctx;
    struct io_writer writer;
    struct export_out out[2]; /* a CSV pair's relationships go to the second */
    struct io_options options;
    struct io_schema schema;
    struct val_items items;
    struct val_reader null_reader;
    val_ref null_lob;
    struct tmp_reader spool_reader;
    mem_slab piece; /* the spool's next bytes for the host */
    plan_ref names;
    plan_ref columns; /* the input's */
    uint64_t rows;
    uint32_t piece_len;
    uint32_t text_used;
    uint8_t format;
    bool format_named;
    uint8_t stage;
    uint8_t n_out, out_at; /* the targets, and the one being drained or finished */
    bool writer_open, reader_open;
    uint8_t name[EXPORT_NAME_BYTES];
    uint8_t text[EXPORT_TEXT_BYTES]; /* the path and the option strings, for the whole write */
};
static_assert(sizeof(struct export_state) <= MEM_SLAB_BYTES);

struct export_priv {
    mem_slab state;
};
static_assert(sizeof(struct export_priv) <= sizeof(((exec_op *)nullptr)->priv));

static struct export_state *state_of(exec_op *oper)
{
    return ((struct export_priv *)(void *)oper->priv)->state.ptr;
}

static cn_status export_fail(struct export_state *st, cn_status code, const char *message)
{
    return base_error_set(st->ctx->run.error, code, 0, message);
}

static cn_status key_error(struct export_state *st, cn_slice key, const char *why)
{
    char message[EXPORT_MESSAGE_MAX];
    const int shown = key.len < 64 ? (int)key.len : 64;
    (void)snprintf(message, sizeof message, "COPY TO key '%.*s' %s", shown, (const char *)key.ptr, why);
    return base_error_set(st->ctx->run.error, CN_ERR_ARGUMENT, 0, message);
}

static bool slice_is(cn_slice s, const char *word)
{
    const size_t n = strlen(word);
    return s.len == n && memcmp(s.ptr, word, n) == 0;
}

/* Takes len bytes of the text area, which keeps them for the whole write. */
static cn_status text_take(struct export_state *st, uint64_t len, uint8_t **out)
{
    if (len > EXPORT_TEXT_BYTES - st->text_used)
        return export_fail(st, CN_ERR_IMPORT_LIMIT, "COPY TO takes paths and options of up to 32 KiB together");
    *out = st->text + st->text_used;
    st->text_used += (uint32_t)len;
    return CN_OK;
}

/* A string value's bytes into the text area: inline, an item of the options map read through it, or a large value. */
static cn_status text_of(struct export_state *st, const val_ref *value, bool key, bool in_items, cn_slice *out)
{
    const bool lob = value->tag == FMT_TAG_LOB_REF;
    uint64_t len = lob ? ((const lob_loc *)(const void *)value->u.raw)->lob.len : value->u.s.len;
    uint8_t *dst = nullptr;
    CN_TRY(text_take(st, len, &dst));
    *out = (cn_slice){dst, len};
    if (!lob && (value->u.s.ptr != nullptr || len == 0)) {
        if (len > 0) memcpy(dst, value->u.s.ptr, (size_t)len);
        return CN_OK;
    }
    for (uint64_t off = 0; off < len && in_items;) {
        uint32_t n = 0;
        CN_TRY(val_items_read(&st->items, key, off, dst + off, (uint32_t)(len - off), &n));
        if (n == 0) return CN_ERR_INTERNAL;
        off += n;
    }
    if (in_items) return CN_OK;
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, value, &st->ctx->run));
    for (uint64_t off = 0; off < len;) {
        uint32_t n = 0;
        const cn_status status = val_reader_read(&reader, dst + off, (uint32_t)(len - off), &n);
        off += n;
        if (status == CN_EOF && off < len) return CN_ERR_INTERNAL;
        if (status != CN_EOF) CN_TRY(status);
    }
    return CN_OK;
}

static bool is_string(const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF)
        return ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag == FMT_TAG_STRING;
    return value->tag == FMT_TAG_STRING;
}

static cn_status option_word(struct export_state *st, cn_slice key, const val_ref *value,
                             const struct export_word *words, size_t n, uint8_t *out)
{
    cn_slice text = {nullptr, 0};
    if (!is_string(value)) return key_error(st, key, "takes a string");
    CN_TRY(text_of(st, value, false, true, &text));
    for (size_t i = 0; i < n; i++)
        if (slice_is(text, words[i].word)) {
            *out = words[i].value;
            return CN_OK;
        }
    return key_error(st, key, "has a value it does not take");
}

static cn_status option_char(struct export_state *st, cn_slice key, const val_ref *value, uint32_t *out)
{
    cn_slice text = {nullptr, 0};
    if (!is_string(value)) return key_error(st, key, "takes a string");
    CN_TRY(text_of(st, value, false, true, &text));
    if (text.len != 1 || text.ptr[0] >= 0x80) return key_error(st, key, "takes one ASCII character");
    *out = text.ptr[0];
    return CN_OK;
}

static cn_status option_key(struct export_state *st, cn_slice key, const val_ref *value)
{
    struct io_options *options = &st->options;
    if (slice_is(key, "format")) {
        st->format_named = true;
        return option_word(st, key, value, export_formats, sizeof export_formats / sizeof export_formats[0],
                           &st->format);
    }
    if (slice_is(key, "outer_codec"))
        return option_word(st, key, value, export_codecs, sizeof export_codecs / sizeof export_codecs[0],
                           &options->outer_codec);
    if (slice_is(key, "header")) {
        if (value->tag != FMT_TAG_TRUE && value->tag != FMT_TAG_FALSE) return key_error(st, key, "takes a boolean");
        options->header = value->tag == FMT_TAG_TRUE;
        return CN_OK;
    }
    if (slice_is(key, "delimiter")) return option_char(st, key, value, &options->delimiter);
    if (slice_is(key, "quote")) return option_char(st, key, value, &options->quote);
    if (slice_is(key, "escape")) return option_char(st, key, value, &options->escape);
    if (slice_is(key, "null_text")) {
        if (!is_string(value)) return key_error(st, key, "takes a string");
        if (value->u.s.len > FMT_INLINE_VALUE_MAX) {
            CN_TRY(ld_text_build(&st->ctx->run, value->u.s.ptr, &st->items, false, value->u.s.len, &st->null_lob));
            return val_src_open(&options->null_text, &st->null_reader, &st->null_lob, &st->ctx->run);
        }
        cn_slice text;
        CN_TRY(text_of(st, value, false, true, &text));
        options->null_text = base_src_slice(&text);
        return CN_OK;
    }
    return key_error(st, key, "is not a key of COPY TO");
}

static cn_status expr_eval(struct export_state *st, plan_ref expr, struct exec_expr *program, val_ref *out)
{
    CN_TRY(exec_expr_open(program, st->ctx, expr));
    const cn_status status = exec_expr_eval(program, nullptr, 0, out);
    if (status != CN_OK) exec_expr_close(program);
    return status;
}

static cn_status options_read(struct export_state *st, plan_ref expr)
{
    struct exec_expr program;
    val_ref map = {.tag = FMT_TAG_NULL};
    CN_TRY(expr_eval(st, expr, &program, &map));
    cn_status status = ld_value_tag(&map) == FMT_TAG_MAP
                           ? val_items_open(&st->items, &map, st->ctx->run.pool)
                           : export_fail(st, CN_ERR_ARGUMENT, "COPY TO takes a map of options");
    while (status == CN_OK) {
        val_ref key_value, value;
        status = val_items_next(&st->items, &key_value, &value);
        if (status == CN_EOF) {
            status = CN_OK;
            break;
        }
        cn_slice key = {nullptr, 0};
        if (status == CN_OK) status = text_of(st, &key_value, true, true, &key);
        if (status == CN_OK && value.tag != FMT_TAG_NULL) status = option_key(st, key, &value);
    }
    exec_expr_close(&program);
    return status;
}

/* The spool: what the writer gives a host sink, held until the input ends. */
static cn_status spool_write(void *ctx, const uint8_t *src, uint32_t n)
{
    return n == 0 ? CN_OK : tmp_stream_append(ctx, (cn_slice){src, n});
}

static cn_status spool_finish(void *ctx, bool commit)
{
    return commit ? tmp_stream_seal(ctx) : CN_OK;
}

struct io_sink ld_spool_sink(struct tmp_stream *spool)
{
    return (struct io_sink){.write = spool_write, .finish = spool_finish, .ctx = spool};
}

static cn_status path_write(void *ctx, const uint8_t *src, uint32_t n)
{
    const struct export_out *out = ctx;
    return out->path_sink.write(out->path_sink.ctx, src, n);
}

static cn_status path_finish(void *ctx, bool commit)
{
    struct export_out *out = ctx;
    out->written = commit;
    return commit ? CN_OK : out->path_sink.finish(out->path_sink.ctx, false);
}

/* The target: a parameter bound to a host sink, else a path. */
static cn_status target_open(struct export_state *st, plan_ref expr, struct export_out *out)
{
    struct plan_expr node;
    CN_TRY(exec_object_get(st->ctx, expr, &node, sizeof node));
    st->n_out++;
    if (node.kind == PLAN_EXPR_PARAM && st->ctx->host_sink != nullptr &&
        st->ctx->host_sink(st->ctx->param_ctx, (uint32_t)node.arg, &out->host) == CN_OK) {
        out->to_host = true;
        CN_TRY(tmp_stream_create(&st->ctx->run, TMP_FORWARD, &out->spool));
        out->spool_open = true;
        out->sink = ld_spool_sink(&out->spool);
        return CN_OK;
    }
    struct exec_expr program;
    val_ref value = {.tag = FMT_TAG_NULL};
    CN_TRY(expr_eval(st, expr, &program, &value));
    cn_status status = is_string(&value) ? text_of(st, &value, false, false, &out->path)
                                         : export_fail(st, CN_ERR_ARGUMENT,
                                                       "COPY TO takes a path or a parameter bound to a host sink");
    exec_expr_close(&program);
    CN_TRY(status);
    if (!st->format_named) CN_TRY(io_path_format_check(st->ctx, out->path));
    out->sink = (struct io_sink){.write = path_write, .finish = path_finish, .ctx = out};
    return io_sink_open_path(st->ctx, out->path, &out->file, &out->path_sink);
}

/* Column i of the input: its name from the query and, when the plan knows it, its single type; otherwise any type. */
static cn_status export_column(void *ctx, uint64_t index, struct io_column *out)
{
    struct export_state *st = ctx;
    struct exec_ctx *ectx = st->ctx;
    plan_ref ref = 0;
    struct plan_name name;
    CN_TRY(plan_list_get(ectx->arena, st->names, index, &ref));
    CN_TRY(exec_object_get(ectx, ref, &name, sizeof name));
    if (name.len > EXPORT_NAME_BYTES)
        return export_fail(st, CN_ERR_IMPORT_LIMIT, "COPY TO takes column names of up to 16 KiB");
    if (name.is_lob) {
        val_ref value = {.tag = FMT_TAG_LOB_REF};
        struct val_reader reader;
        CN_TRY(exec_object_get(ectx, name.bytes, value.u.raw, sizeof(lob_loc)));
        CN_TRY(val_reader_open(&reader, &value, &ectx->run));
        for (uint64_t off = 0; off < name.len;) {
            uint32_t n = 0;
            const cn_status status = val_reader_read(&reader, st->name + off, (uint32_t)(name.len - off), &n);
            off += n;
            if (status == CN_EOF && off < name.len) return CN_ERR_INTERNAL;
            if (status != CN_EOF) CN_TRY(status);
        }
    } else if (name.len > 0) {
        CN_TRY(exec_object_get(ectx, name.bytes, st->name, (uint32_t)name.len));
    }
    *out = (struct io_column){.name = {st->name, name.len}, .tag = FMT_TAG_NULL};
    plan_ref col_ref = 0;
    uint64_t n_cols = 0;
    struct plan_column column;
    if (st->columns != 0) CN_TRY(plan_list_count(ectx->arena, st->columns, &n_cols));
    if (index >= n_cols) return CN_OK;
    CN_TRY(plan_list_get(ectx->arena, st->columns, index, &col_ref));
    CN_TRY(exec_object_get(ectx, col_ref, &column, sizeof column));
    const uint32_t tags = column.type.tags & ~(UINT32_C(1) << FMT_TAG_NULL);
    const uint32_t boolean = UINT32_C(1) << FMT_TAG_TRUE | UINT32_C(1) << FMT_TAG_FALSE;
    if (column.type.tags == PLAN_TYPE_ANY_TAGS || tags == 0) return CN_OK;
    if ((tags & ~boolean) == 0)
        out->tag = FMT_TAG_TRUE;
    else if ((tags & (tags - 1)) == 0)
        out->tag = (uint8_t)__builtin_ctz(tags);
    return CN_OK;
}

static cn_status export_start(exec_op *oper, struct export_state *st)
{
    struct plan_node node, child;
    struct plan_file_write rec;
    plan_ref child_ref = 0;
    CN_TRY(exec_node_get(st->ctx, oper->node, &node));
    CN_TRY(exec_object_get(st->ctx, node.params, &rec, sizeof rec));
    child_ref = oper->node;
    // The query is the child or, under a ParquetWrite, the child of the ParquetTranspose under the Sort.
    for (uint32_t depth = oper->kind == PLAN_OP_PARQUET_WRITE ? 3 : 1; depth > 0; depth--) {
        CN_TRY(exec_node_get(st->ctx, child_ref, &child));
        CN_TRY(plan_list_get(st->ctx->arena, child.children, 0, &child_ref));
    }
    CN_TRY(exec_node_get(st->ctx, child_ref, &child));
    st->names = rec.names;
    st->columns = child.columns;
    st->format = IO_FMT_CSV;
    st->options.header = true;
    if (rec.options != 0) CN_TRY(options_read(st, rec.options));
    if (st->format == IO_FMT_ARROW_C)
        return export_fail(st, CN_ERR_UNSUPPORTED,
                           "format 'arrow_c' is the result's own Arrow stream: read it with cn_result_arrow_stream");
    const bool columnar =
        st->format == IO_FMT_PARQUET || st->format == IO_FMT_ARROW_STREAM || st->format == IO_FMT_ARROW_FILE;
    if (columnar != (oper->kind == PLAN_OP_PARQUET_WRITE))
        return export_fail(st, CN_ERR_ARGUMENT,
                           "COPY TO takes the formats 'parquet', 'arrow_stream' and 'arrow_file' as a string literal");
    if (rec.graph != 0 && st->format != IO_FMT_CSV && st->format != IO_FMT_GRAPHML) return CN_ERR_INTERNAL;
    if (rec.graph == 0 && st->format == IO_FMT_GRAPHML)
        return export_fail(st, CN_ERR_UNSUPPORTED, "format 'graphml' writes a whole graph: use COPY GRAPH ... TO");
    if (rec.graph != 0 && st->format == IO_FMT_CSV) st->format = IO_FMT_CSV_PAIR;
    if ((rec.relationships != 0) != (st->format == IO_FMT_CSV_PAIR))
        return export_fail(st, CN_ERR_ARGUMENT,
                           rec.relationships != 0 ? "COPY TO key 'relationships' applies to COPY GRAPH in CSV only"
                                                  : "COPY GRAPH in CSV takes the relationships file's target in the "
                                                    "key 'relationships'");
    uint64_t n_cols = 0;
    if (rec.names != 0) CN_TRY(plan_list_count(st->ctx->arena, rec.names, &n_cols));
    st->schema = (struct io_schema){.n_columns = n_cols, .column = export_column, .ctx = st};
    // The writer checks the columns before its first byte. If it refuses them, a sink that was taken first gets its
    // finish(false) then.
    static const char two_targets[] = "COPY GRAPH writes the nodes and the relationships to two targets";
    if (rec.relationships != 0) {
        struct plan_expr first, second;
        CN_TRY(exec_object_get(st->ctx, rec.target, &first, sizeof first));
        CN_TRY(exec_object_get(st->ctx, rec.relationships, &second, sizeof second));
        if (first.kind == PLAN_EXPR_PARAM && second.kind == PLAN_EXPR_PARAM && first.arg == second.arg)
            return export_fail(st, CN_ERR_ARGUMENT, two_targets);
    }
    CN_TRY(target_open(st, rec.target, &st->out[0]));
    st->writer_open = true;
    CN_TRY(io_writer_open(&st->writer, st->ctx, st->format, &st->options, &st->out[0].sink, &st->schema));
    if (rec.relationships == 0) return CN_OK;
    CN_TRY(target_open(st, rec.relationships, &st->out[1]));
    io_writer_pair(&st->writer, &st->out[1].sink);
    // One path for both would publish the nodes, then fail on the relationships.
    const cn_slice nodes = st->out[0].path, rels = st->out[1].path;
    if (nodes.len != 0 && nodes.len == rels.len && memcmp(nodes.ptr, rels.ptr, nodes.len) == 0)
        return export_fail(st, CN_ERR_ARGUMENT, two_targets);
    return CN_OK;
}

static cn_status export_push(exec_op *oper, struct exec_batch *input)
{
    struct export_state *st = state_of(oper);
    if (st->stage == EX_START) {
        CN_TRY(export_start(oper, st));
        st->stage = EX_WRITE;
    }
    return io_writer_push(&st->writer, input);
}

cn_status ld_spool_send(struct tmp_stream *spool, const struct io_sink *host, struct tmp_reader *reader, bool *open,
                        const mem_slab *piece, uint32_t *piece_len)
{
    if (!*open) {
        CN_TRY(tmp_reader_open(spool, reader));
        *open = true;
    }
    for (;;) {
        if (*piece_len == 0) {
            const cn_status status = tmp_stream_read(reader, piece->ptr, MEM_SLAB_BYTES, piece_len);
            if (status == CN_EOF) break;
            CN_TRY(status);
        }
        CN_TRY(host->write(host->ctx, piece->ptr, *piece_len));
        *piece_len = 0;
    }
    tmp_reader_close(reader);
    *open = false;
    return CN_OK;
}

static cn_status export_drain(exec_op *oper, struct export_state *st)
{
    if (st->piece.ptr == nullptr) CN_TRY(exec_op_slab(oper, &st->piece));
    for (; st->out_at < st->n_out; st->out_at++) {
        struct export_out *out = &st->out[st->out_at];
        if (!out->to_host) continue;
        CN_TRY(ld_spool_send(&out->spool, &out->host, &st->spool_reader, &st->reader_open, &st->piece, &st->piece_len));
    }
    st->out_at = 0;
    return CN_OK;
}

/* A target finishes only once every one has all its bytes: a host sink that fails leaves no file. */
static cn_status export_finish_targets(struct export_state *st)
{
    for (uint32_t i = 0; i < st->n_out; i++) {
        struct export_out *out = &st->out[i];
        if (!out->written) continue;
        out->written = false;
        CN_TRY(out->path_sink.finish(out->path_sink.ctx, true));
    }
    for (; st->out_at < st->n_out; st->out_at++)
        if (st->out[st->out_at].to_host) CN_TRY(st->out[st->out_at].host.finish(st->out[st->out_at].host.ctx, true));
    return CN_OK;
}

static cn_status export_emit(exec_op *oper, struct export_state *st)
{
    struct exec_batch *out = exec_out(oper);
    const val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)st->rows};
    CN_TRY(exec_row_begin_or_emit(oper, out));
    const cn_status status = exec_batch_cell_set(st->ctx, out, 0, &value);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    CN_TRY(exec_row_end_or_emit(oper, out));
    st->stage = EX_DONE;
    return CN_OK;
}

static cn_status export_run(exec_op *oper, struct export_state *st)
{
    for (;;) {
        switch (st->stage) {
        case EX_START:
            CN_TRY(export_start(oper, st));
            st->stage = EX_WRITE;
            break;
        case EX_WRITE:
            st->rows = io_writer_rows(&st->writer);
            st->writer_open = false;
            CN_TRY(io_writer_close(&st->writer, true));
            st->stage = st->out[0].to_host || st->out[1].to_host ? EX_DRAIN : EX_FINISH;
            break;
        case EX_DRAIN:
            CN_TRY(export_drain(oper, st));
            st->stage = EX_FINISH;
            break;
        case EX_FINISH:
            CN_TRY(export_finish_targets(st));
            st->stage = EX_EMIT;
            break;
        case EX_EMIT: return export_emit(oper, st);
        default: return CN_EOF;
        }
    }
}

static cn_status export_finish_op(exec_op *oper)
{
    return export_run(oper, state_of(oper));
}

static cn_status export_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct export_priv *priv = (struct export_priv *)(void *)oper->priv;
    mem_slab slab;
    CN_TRY(exec_op_slab(oper, &slab));
    priv->state = slab;
    memset(slab.ptr, 0, sizeof(struct export_state));
    struct export_state *st = slab.ptr;
    st->ctx = ctx;
    return CN_OK;
}

/* A writer that is still open was not finished, so its sink discards what it got. A host sink gets its finish(false)
 * from the host thread when the statement ends (20-c-api.md). */
static void export_close(exec_op *oper)
{
    struct export_priv *priv = (struct export_priv *)(void *)oper->priv;
    struct export_state *st = priv->state.ptr;
    if (st == nullptr) return;
    if (st->writer_open) (void)io_writer_close(&st->writer, false);
    if (st->null_lob.tag == FMT_TAG_LOB_REF)
        lob_drop_temp(&st->ctx->run, (const lob_loc *)(const void *)st->null_lob.u.raw);
    if (st->reader_open) tmp_reader_close(&st->spool_reader);
    for (uint32_t i = 0; i < 2; i++) {
        if (st->out[i].spool_open) tmp_stream_drop(&st->out[i].spool);
        if (st->out[i].written) (void)st->out[i].path_sink.finish(st->out[i].path_sink.ctx, false);
    }
    if (st->piece.ptr != nullptr) exec_op_slab_put(oper, st->piece);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

struct transpose_state {
    uint64_t group, group_rows, group_bytes;
    uint32_t n_cols;
    uint32_t pos;      /* the live row of the input being cut */
    uint32_t col;      /* its next column */
    uint32_t note_col; /* at the end, the next column whose note is given */
    bool header_due, notes_open;
    struct pc_array notes; /* io_columnar_note of each column */
};
static_assert(sizeof(struct transpose_state) <= sizeof(((exec_op *)nullptr)->priv));

static cn_status transpose_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct transpose_state *st = (struct transpose_state *)(void *)oper->priv;
    struct plan_node node;
    struct plan_file_write rec;
    uint64_t n = 0;
    *st = (struct transpose_state){0};
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &rec, sizeof rec));
    if (rec.names != 0) CN_TRY(plan_list_count(ctx->arena, rec.names, &n));
    if (n > UINT32_MAX) return CN_ERR_INTERNAL;
    st->n_cols = (uint32_t)n;
    CN_TRY(pc_array_open(&st->notes, &ctx->run, sizeof(uint64_t), n));
    st->notes_open = true;
    return CN_OK;
}

static cn_status transpose_row(exec_op *oper, int64_t group, int64_t col, uint64_t row, const val_ref *value)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    const val_ref head[3] = {{.tag = FMT_TAG_INTEGER, .u.i = group},
                             {.tag = FMT_TAG_INTEGER, .u.i = col},
                             {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)row}};
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < 3 && status == CN_OK; i++) status = exec_batch_cell_set(ctx, out, i, &head[i]);
    if (status == CN_OK) status = exec_batch_cell_set(ctx, out, 3, value);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* group's size row, the next group starts. */
static cn_status transpose_header(exec_op *oper, struct transpose_state *st)
{
    const val_ref null = {.tag = FMT_TAG_NULL};
    CN_TRY(transpose_row(oper, (int64_t)st->group, -1, st->group_rows, &null));
    st->group++;
    st->group_rows = st->group_bytes = 0;
    st->header_due = false;
    return CN_OK;
}

static uint64_t cell_bytes(const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF) return ((const lob_loc *)(const void *)value->u.raw)->lob.len;
    return exec_tag_body(value->tag) == EXEC_BODY_BYTES ? value->u.s.len : 16;
}

static cn_status transpose_note(struct transpose_state *st, const val_ref *value)
{
    if (value->tag != FMT_TAG_DECIMAL && value->tag != FMT_TAG_LOCAL_TIME && value->tag != FMT_TAG_TIME &&
        value->tag != FMT_TAG_LOCAL_DATETIME && value->tag != FMT_TAG_DATETIME)
        return CN_OK;
    uint64_t note = 0;
    CN_TRY(pc_array_get(&st->notes, st->col, &note));
    const uint64_t next = io_columnar_note(note, value);
    return next == note ? CN_OK : pc_array_set(&st->notes, st->col, &next);
}

static cn_status transpose_push(exec_op *oper, struct exec_batch *input)
{
    struct transpose_state *st = (struct transpose_state *)(void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (; st->pos < exec_live_count(input); st->pos++) {
        const uint32_t row = exec_live_row(input, st->pos);
        if (!st->header_due) {
            for (; st->col < st->n_cols; st->col++) {
                uint8_t buf[FMT_INLINE_VALUE_MAX];
                val_ref value;
                CN_TRY(exec_cell_read(ctx, input, st->col, row, buf, &value));
                if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND) continue;
                CN_TRY(transpose_note(st, &value));
                CN_TRY(transpose_row(oper, (int64_t)st->group, st->col, st->group_rows, &value));
                st->group_bytes += cell_bytes(&value);
            }
            st->col = 0;
            st->group_rows++;
            st->header_due = st->group_rows == IO_PARQUET_GROUP_ROWS || st->group_bytes >= IO_PARQUET_GROUP_BYTES;
        }
        if (st->header_due) CN_TRY(transpose_header(oper, st));
    }
    st->pos = 0;
    return CN_OK;
}

static cn_status transpose_finish(exec_op *oper)
{
    struct transpose_state *st = (struct transpose_state *)(void *)oper->priv;
    if (st->group_rows > 0) CN_TRY(transpose_header(oper, st));
    for (; st->note_col < st->n_cols; st->note_col++) {
        uint64_t note = 0;
        CN_TRY(pc_array_get(&st->notes, st->note_col, &note));
        const val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)note};
        if (note != 0) CN_TRY(transpose_row(oper, -1, st->note_col, 0, &value));
    }
    return CN_EOF;
}

static cn_status transpose_park(exec_op *oper)
{
    struct transpose_state *st = (struct transpose_state *)(void *)oper->priv;
    return st->notes_open ? pc_array_park(&st->notes) : CN_OK;
}

static void transpose_close(exec_op *oper)
{
    struct transpose_state *st = (struct transpose_state *)(void *)oper->priv;
    if (st->notes_open) pc_array_close(&st->notes);
    st->notes_open = false;
}

cn_status ld_export_register(void)
{
    static const exec_vtab vtab = {export_open,  export_push,  export_finish_op,
                                   exec_no_park, exec_no_park, export_close};
    static const exec_vtab transpose_vtab = {transpose_open, transpose_push, transpose_finish,
                                             transpose_park, exec_no_park,   transpose_close};
    // A text writer holds the state, its buffer, the output of the codec and the tail of the spool and, for a whole
    // graph or JSON, its own state. The Parquet writer adds its own state, the output of the page codec, and the
    // values, packed page and footer streams. The Arrow writer adds its own state and its body, validity, values and
    // offsets streams. A transpose holds its output and the notes of its columns.
    const struct exec_op_decl text = {.min_slabs = 5, .want_slabs = 5, .flags = EXEC_OP_WRITES | EXEC_OP_BLOCKING};
    const struct exec_op_decl parquet = {.min_slabs = 8, .want_slabs = 8, .flags = EXEC_OP_WRITES | EXEC_OP_BLOCKING};
    const struct exec_op_decl transpose = {
        .min_slabs = 2, .want_slabs = 2, .flags = EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT};
    CN_TRY(exec_op_register(PLAN_OP_FILE_WRITE, &vtab, &text));
    CN_TRY(exec_op_register(PLAN_OP_PARQUET_WRITE, &vtab, &parquet));
    return exec_op_register(PLAN_OP_PARQUET_TRANSPOSE, &transpose_vtab, &transpose);
}
