/* The COPY ... FROM operator (PLAN_OP_COPY_FROM). Its items and OPTIONS become one ld_spec. A file's column names come
 * from its header, through a pre-pass of its reader, or from the columns key, and they give each column its role. The
 * bulk loader then runs the job turn by turn, and its one result row goes out. Everything the job reads stays in the
 * state until the operator closes. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "exec_internal.h"
#include "io.h"
#include "ld_internal.h"

enum : uint32_t {
    COPY_NAME_SHOWN = 64,
    COPY_MESSAGE_MAX = 160,
    COPY_CHUNK_HEAD = 16,
    COPY_CHUNK_DATA = MEM_SLAB_BYTES - COPY_CHUNK_HEAD,
};
static_assert(LD_TEXT_SHORT_MAX <= COPY_CHUNK_DATA);

#define COPY_COUNT(table) (sizeof(table) / sizeof((table)[0]))

enum copy_stage : uint8_t { CS_EVAL, CS_STAGE, CS_NAMES, CS_JOB, CS_REJECTS, CS_EMIT, CS_DONE };

enum copy_key : uint8_t {
    CK_UNKNOWN,
    CK_GRAPH,
    CK_BULK,
    CK_DUPLICATES,
    CK_MISSING,
    CK_ON_ERROR,
    CK_REJECT_LIMIT,
    CK_BATCH_ROWS,
    CK_FORMAT,
    CK_HEADER,
    CK_NULL_TEXT,
    CK_DELIMITER,
    CK_QUOTE,
    CK_ESCAPE,
    CK_COMMENT,
    CK_ENCODING,
    CK_OUTER_CODEC,
    CK_ALL_TEXT,
    CK_BASE_IRI,
    CK_COLUMNS,
    CK_TYPES,
    CK_PROPERTIES,
    CK_SKIP,
    CK_KEY,
    CK_KEY_LABEL,
    CK_LABEL_COLUMN,
    CK_FROM,
    CK_TO,
    CK_FROM_LABEL,
    CK_TO_LABEL,
    CK_TYPE_COLUMN,
    CK_RDF_GRAPH,
    CK_SILENT,
};

struct copy_key_name {
    const char *name;
    uint8_t id;
};

static const struct copy_key_name copy_key_names[] = {
    {"graph", CK_GRAPH},
    {"bulk", CK_BULK},
    {"duplicates", CK_DUPLICATES},
    {"missing", CK_MISSING},
    {"on_error", CK_ON_ERROR},
    {"reject_limit", CK_REJECT_LIMIT},
    {"batch_rows", CK_BATCH_ROWS},
    {"format", CK_FORMAT},
    {"header", CK_HEADER},
    {"null_text", CK_NULL_TEXT},
    {"delimiter", CK_DELIMITER},
    {"quote", CK_QUOTE},
    {"escape", CK_ESCAPE},
    {"comment", CK_COMMENT},
    {"encoding", CK_ENCODING},
    {"outer_codec", CK_OUTER_CODEC},
    {"all_text", CK_ALL_TEXT},
    {"base_iri", CK_BASE_IRI},
    {"columns", CK_COLUMNS},
    {"types", CK_TYPES},
    {"properties", CK_PROPERTIES},
    {"skip", CK_SKIP},
    {"key", CK_KEY},
    {"key_label", CK_KEY_LABEL},
    {"label_column", CK_LABEL_COLUMN},
    {"from", CK_FROM},
    {"to", CK_TO},
    {"from_label", CK_FROM_LABEL},
    {"to_label", CK_TO_LABEL},
    {"type_column", CK_TYPE_COLUMN},
    {"rdf_graph", CK_RDF_GRAPH},
    {"silent", CK_SILENT},
};

struct copy_word {
    const char *word;
    uint8_t value;
};

static const struct copy_word copy_formats[] = {{"csv", IO_FMT_CSV},
                                                {"tsv", IO_FMT_TSV},
                                                {"edges", IO_FMT_EDGES},
                                                {"parquet", IO_FMT_PARQUET},
                                                {"ntriples", IO_FMT_NTRIPLES},
                                                {"nquads", IO_FMT_NQUADS},
                                                {"turtle", IO_FMT_TURTLE},
                                                {"trig", IO_FMT_TRIG},
                                                {"arrow_c", IO_FMT_ARROW_C},
                                                {"jsonl", IO_FMT_JSONL},
                                                {"json", IO_FMT_JSON},
                                                {"jsonld", IO_FMT_JSONLD},
                                                {"graphml", IO_FMT_GRAPHML},
                                                {"rdfxml", IO_FMT_RDFXML},
                                                {"arrow_stream", IO_FMT_ARROW_STREAM},
                                                {"arrow_file", IO_FMT_ARROW_FILE}};
static const struct copy_word copy_encodings[] = {
    {"utf8", IO_ENC_UTF8},        {"utf-8", IO_ENC_UTF8},          {"utf16le", IO_ENC_UTF16LE},
    {"utf-16le", IO_ENC_UTF16LE}, {"utf16be", IO_ENC_UTF16BE},     {"utf-16be", IO_ENC_UTF16BE},
    {"latin1", IO_ENC_LATIN1},    {"windows-1252", IO_ENC_CP1252}, {"cp1252", IO_ENC_CP1252}};
static const struct copy_word copy_codecs[] = {
    {"none", IO_CODEC_NONE}, {"gzip", IO_CODEC_GZIP}, {"zstd", IO_CODEC_ZSTD}};

struct copy_type {
    const char *name;
    uint8_t tag;
};

static const struct copy_type copy_types[] = {{"BOOLEAN", FMT_TAG_TRUE},
                                              {"INTEGER", FMT_TAG_INTEGER},
                                              {"FLOAT", FMT_TAG_FLOAT},
                                              {"STRING", FMT_TAG_STRING},
                                              {"DATE", FMT_TAG_DATE},
                                              {"LOCAL TIME", FMT_TAG_LOCAL_TIME},
                                              {"ZONED TIME", FMT_TAG_TIME},
                                              {"LOCAL DATETIME", FMT_TAG_LOCAL_DATETIME},
                                              {"ZONED DATETIME", FMT_TAG_DATETIME},
                                              {"DURATION", FMT_TAG_DURATION}};

static const char copy_default_graph[] = "default";

struct copy_chunk {
    struct copy_chunk *next;
    uint64_t used;
};
static_assert(sizeof(struct copy_chunk) <= COPY_CHUNK_HEAD);

/* A long text that the operator made: a temp large value that it drops when it closes. */
struct copy_long {
    lob_loc loc;
    struct copy_long *next;
};

/* One item: its reader options, its kind and key labels, and the ranges of its name lists in the lists array. */
struct copy_item {
    struct io_options options;
    cn_slice key_label, type, src_label, dst_label, rdf_graph;
    uint64_t labels_at, labels_n, key_at, key_n, from_at, from_n, to_at, to_n;
    uint64_t skip_at, skip_n, props_at, props_n, columns_at, columns_n, types_at, types_n;
    uint64_t labcol_at, labcol_n, typecol_at, typecol_n;
    uint8_t kind, format;
    bool has_format, has_key, has_key_label, has_from, has_to, has_src, has_dst, has_columns, has_types;
};

/* One source: a path of an item. Its columns start at cols_at in the names and cols arrays. With types, options is that
 * of the item, with schema set to the declared columns of this source. */
struct copy_source {
    struct copy_state *st;
    struct copy_item *item;
    cn_slice path;
    uint64_t cols_at, n_cols;
    struct io_options options;
    struct io_schema schema;
    /* A host source (cn_bind_source): parameter param, first copied into temp. The prepass and the job then read it
     * from there, each from its start, through input. */
    struct io_seekable seek;
    struct io_source copied;
    struct io_source input;
    uint64_t pos;
    uint32_t param;
    bool host, seek_open, staged;
};

struct copy_state {
    struct exec_ctx *ctx;
    struct ld_job job;
    struct io_file file;
    struct io_source source;
    struct io_reader reader;
    struct io_file reject_file;
    struct io_sink reject_sink;
    struct io_sink ignore;
    struct io_options prepass;
    struct val_items maps[3]; /* 0: the map being read, 1: a value inside it, 2: a list of paths */
    struct pc_array sources, lists, names, cols;
    struct ld_spec spec;
    struct ld_env env;
    struct ld_result result;
    struct copy_chunk *chunks;
    struct copy_long *longs;
    mem_slab batch; /* the prepass's first batch; then the rejects' piece for a host sink */
    struct sch_wait_desc *stmt_wait;
    cn_slice graph;
    uint64_t n_lists, n_cols;
    uint32_t n_sources, pre, staging;
    uint8_t stage;
    uint8_t duplicates;             /* LD_DUP_ERROR, or the policy the duplicates option named */
    uint8_t missing;                /* LD_MISSING_ERROR, or the policy the missing option named */
    uint8_t on_error;               /* IO_ON_ERROR_STOP, or the policy the on_error option named */
    cn_slice reject;                /* the reject path, empty when none was named */
    struct io_sink reject_host;     /* a reject target bound with cn_bind_sink */
    struct tmp_stream reject_spool; /* the records for reject_host, given to it once the load is done */
    struct tmp_reader spool_reader;
    uint32_t piece_len;
    uint64_t reject_limit;
    uint64_t batch_rows;     /* 0: one transaction */
    uint64_t batches;        /* batches committed */
    uint64_t committed_rows; /* the rows they wrote */
    cn_status failed;        /* what ended the load after batches committed, with failure its error */
    struct base_error failure;
    bool rowwise; /* bulk: false */
    bool bulk_given;
    bool committing, more; /* a batch ended: its commit point is due, then the next batch when more */
    bool silent;
    bool pcs_open, batch_held, file_open, reader_open, read_done, job_open, reject_open;
    bool reject_to_host, spool_open, spool_reading, rejects_sent;
};
static_assert(sizeof(struct copy_state) <= MEM_SLAB_BYTES);

struct copy_priv {
    mem_slab state;
};
static_assert(sizeof(struct copy_priv) <= sizeof(((exec_op *)nullptr)->priv));

static struct copy_state *state_of(exec_op *oper)
{
    return ((struct copy_priv *)(void *)oper->priv)->state.ptr;
}

static cn_status copy_fail(struct copy_state *st, cn_status code, const char *message)
{
    return base_error_set(st->ctx->run.error, code, 0, message);
}

/* The first bytes of a short or long text, at most COPY_NAME_SHOWN of them, for a message. */
static int text_shown(struct copy_state *st, cn_slice text, uint8_t *out)
{
    uint32_t n = 0;
    return ld_text_head(&st->ctx->run, text, out, COPY_NAME_SHOWN, &n) == CN_OK ? (int)n : 0;
}

/* CN_ERR_UNSUPPORTED naming a key, or the value of one, that is outside the loader syntax. */
static cn_status copy_unsupported(struct copy_state *st, cn_slice name, const char *what)
{
    char message[COPY_MESSAGE_MAX];
    uint8_t head[COPY_NAME_SHOWN];
    const int shown = text_shown(st, name, head);
    (void)snprintf(message, sizeof message, "COPY does not accept %s '%.*s'", what, shown, (const char *)head);
    return base_error_set(st->ctx->run.error, CN_ERR_UNSUPPORTED, 0, message);
}

/* CN_ERR_SEMANTIC naming the column of a types entry and its type text, each cut as copy_unsupported cuts its name. */
static cn_status type_error(struct copy_state *st, cn_slice column, cn_slice type)
{
    char message[COPY_MESSAGE_MAX];
    uint8_t column_head[COPY_NAME_SHOWN], type_head[COPY_NAME_SHOWN];
    const int column_shown = text_shown(st, column, column_head), type_shown = text_shown(st, type, type_head);
    (void)snprintf(message, sizeof message, "COPY types of '%.*s': '%.*s' is not a type", column_shown,
                   (const char *)column_head, type_shown, (const char *)type_head);
    return base_error_set(st->ctx->run.error, CN_ERR_SEMANTIC, 0, message);
}

/* CN_ERR_SEMANTIC with the name in the message, cut as copy_unsupported cuts it. */
static cn_status named_error(struct copy_state *st, const char *format, cn_slice name)
{
    char message[COPY_MESSAGE_MAX];
    uint8_t head[COPY_NAME_SHOWN];
    const int shown = text_shown(st, name, head);
    (void)snprintf(message, sizeof message, format, shown, (const char *)head);
    return base_error_set(st->ctx->run.error, CN_ERR_SEMANTIC, 0, message);
}

static cn_status key_error(struct copy_state *st, cn_slice key)
{
    return named_error(st, "COPY key '%.*s' is missing or has a value it does not take", key);
}

static cn_status key_missing(struct copy_state *st, const char *name)
{
    const cn_slice key = {(const uint8_t *)name, strlen(name)};
    return key_error(st, key);
}

static cn_status text_eq(struct copy_state *st, cn_slice a, cn_slice b, bool *eq)
{
    int order = 0;
    if (a.len == b.len) CN_TRY(ld_text_order(&st->ctx->run, a, b, &order));
    *eq = a.len == b.len && order == 0;
    return CN_OK;
}

static bool slice_is(cn_slice s, const char *word)
{
    const size_t n = strlen(word);
    return s.len == n && memcmp(s.ptr, word, n) == 0;
}

static const struct copy_word *word_find(const struct copy_word *table, size_t n, cn_slice text)
{
    for (size_t i = 0; i < n; i++)
        if (slice_is(text, table[i].word)) return &table[i];
    return nullptr;
}

/* Whether a type name, as an ASCII upper-case word, equals name. */
static bool type_name_is(cn_slice text, const char *name)
{
    const size_t n = strlen(name);
    if (text.len != n) return false;
    for (size_t i = 0; i < n; i++) {
        uint8_t byte = text.ptr[i];
        if (byte >= 'a' && byte <= 'z') byte = (uint8_t)(byte - ('a' - 'A'));
        if (byte != (uint8_t)name[i]) return false;
    }
    return true;
}

static bool copy_type_tag(cn_slice text, uint8_t *tag)
{
    for (size_t i = 0; i < COPY_COUNT(copy_types); i++)
        if (type_name_is(text, copy_types[i].name)) {
            *tag = copy_types[i].tag;
            return true;
        }
    return false;
}

/* Bytes that stay put until the operator closes: a chunk of the account's slabs, bump allocated. A text longer than a
 * chunk is a temp large value instead (text_long). */
static cn_status store_alloc(struct copy_state *st, uint64_t n, uint8_t **out)
{
    const uint64_t need = (n + 7) & ~(uint64_t)7;
    if (need > COPY_CHUNK_DATA) return CN_ERR_INTERNAL;
    if (st->chunks == nullptr || st->chunks->used + need > COPY_CHUNK_DATA) {
        mem_slab slab;
        CN_TRY(mem_slab_get(st->ctx->run.runtime, st->ctx->run.account, &slab));
        struct copy_chunk *chunk = slab.ptr;
        chunk->next = st->chunks;
        chunk->used = 0;
        st->chunks = chunk;
    }
    *out = (uint8_t *)st->chunks + COPY_CHUNK_HEAD + st->chunks->used;
    st->chunks->used += need;
    return CN_OK;
}

/* A long text (ld.h) of len bytes, taken from bytes, or read through items when bytes is nullptr. */
static cn_status text_long(struct copy_state *st, const uint8_t *bytes, struct val_items *items, bool key, uint64_t len,
                           cn_slice *out)
{
    val_ref value;
    CN_TRY(ld_text_build(&st->ctx->run, bytes, items, key, len, &value));
    uint8_t *raw = nullptr;
    cn_status status = store_alloc(st, sizeof(struct copy_long), &raw);
    if (status != CN_OK) {
        lob_drop_temp(&st->ctx->run, (const lob_loc *)(const void *)value.u.raw);
        return status;
    }
    struct copy_long *node = (struct copy_long *)(void *)raw;
    memcpy(&node->loc, value.u.raw, sizeof node->loc);
    node->next = st->longs;
    st->longs = node;
    *out = (cn_slice){(const uint8_t *)&node->loc, len};
    return CN_OK;
}

static cn_status text_copy(struct copy_state *st, const uint8_t *src, uint64_t len, cn_slice *out)
{
    if (len == 0) {
        *out = (cn_slice){nullptr, 0};
        return CN_OK;
    }
    if (len > LD_TEXT_SHORT_MAX) return text_long(st, src, nullptr, false, len, out);
    uint8_t *dst = nullptr;
    CN_TRY(store_alloc(st, len, &dst));
    memcpy(dst, src, (size_t)len);
    *out = (cn_slice){dst, len};
    return CN_OK;
}

/* The content of a temp large value of the plan, which lives as long as the statement. A long one is kept as it is; a
 * short one is copied as bytes that stay put. */
static cn_status lob_text(struct copy_state *st, const val_ref *v, cn_slice *out)
{
    struct val_reader reader;
    CN_TRY(val_reader_open(&reader, v, &st->ctx->run));
    if (reader.len > LD_TEXT_SHORT_MAX) {
        uint8_t *raw = nullptr;
        CN_TRY(store_alloc(st, sizeof(lob_loc), &raw));
        memcpy(raw, v->u.raw, sizeof(lob_loc));
        *out = (cn_slice){raw, reader.len};
        return CN_OK;
    }
    uint8_t *dst = nullptr;
    CN_TRY(store_alloc(st, reader.len, &dst));
    uint64_t len = 0;
    for (;;) {
        uint32_t n = 0;
        const cn_status status = val_reader_read(&reader, dst + len, (uint32_t)(reader.len - len), &n);
        len += n;
        if (status == CN_EOF || (status == CN_OK && len == reader.len)) break;
        CN_TRY(status);
    }
    *out = (cn_slice){dst, len};
    return CN_OK;
}

/* A string value as bytes that stay put. A value above the inline size comes without a pointer, so it is read through
 * items, the map or list that holds it (nullptr for a root value, which the statement cannot read). */
static cn_status value_text(struct copy_state *st, struct val_items *items, bool key, const val_ref *v, cn_slice *out)
{
    const uint64_t len = v->u.s.len;
    if (v->u.s.ptr != nullptr || len == 0) return text_copy(st, v->u.s.ptr, len, out);
    if (items == nullptr) return CN_ERR_INTERNAL;
    if (len > LD_TEXT_SHORT_MAX) return text_long(st, nullptr, items, key, len, out);
    uint8_t *dst = nullptr;
    CN_TRY(store_alloc(st, len, &dst));
    for (uint64_t off = 0; off < len;) {
        uint32_t n = 0;
        CN_TRY(val_items_read(items, key, off, dst + off, (uint32_t)(len - off), &n));
        if (n == 0) return CN_ERR_INTERNAL;
        off += n;
    }
    *out = (cn_slice){dst, len};
    return CN_OK;
}

static cn_status list_push(struct copy_state *st, cn_slice value)
{
    return pc_array_set(&st->lists, st->n_lists++, &value);
}

static cn_status value_string(struct copy_state *st, cn_slice key, struct val_items *parent, const val_ref *v,
                              cn_slice *out)
{
    if (v->tag != FMT_TAG_STRING) return key_error(st, key);
    return value_text(st, parent, false, v, out);
}

static cn_status value_bool(struct copy_state *st, cn_slice key, const val_ref *v, bool *out)
{
    if (v->tag == FMT_TAG_TRUE)
        *out = true;
    else if (v->tag == FMT_TAG_FALSE)
        *out = false;
    else
        return key_error(st, key);
    return CN_OK;
}

static cn_status value_char(struct copy_state *st, cn_slice key, struct val_items *parent, const val_ref *v,
                            uint32_t *out)
{
    cn_slice text = {nullptr, 0};
    CN_TRY(value_string(st, key, parent, v, &text));
    if (text.len != 1 || text.ptr[0] >= 0x80) return key_error(st, key);
    *out = text.ptr[0];
    return CN_OK;
}

static uint8_t copy_key_of(cn_slice key)
{
    for (size_t i = 0; i < COPY_COUNT(copy_key_names); i++)
        if (slice_is(key, copy_key_names[i].name)) return copy_key_names[i].id;
    return CK_UNKNOWN;
}

/* A null value takes the default of the key, except for an unknown key. */
static bool copy_nullable(uint8_t id)
{
    return id != CK_UNKNOWN;
}

/* The names of a key, from a string or a list of strings, into the lists array at at. parent is the map that holds v,
 * or nullptr for a root value. */
static cn_status names_copy(struct copy_state *st, cn_slice key, struct val_items *parent, const val_ref *v,
                            uint64_t *at, uint64_t *n)
{
    *at = st->n_lists;
    *n = 0;
    if (v->tag == FMT_TAG_STRING) {
        cn_slice name = {nullptr, 0};
        CN_TRY(value_text(st, parent, false, v, &name));
        CN_TRY(list_push(st, name));
        *n = 1;
        return CN_OK;
    }
    if (v->tag != FMT_TAG_LIST) return key_error(st, key);
    struct val_items *child = &st->maps[1];
    if (parent != nullptr)
        CN_TRY(val_items_open_item(child, parent));
    else
        CN_TRY(val_items_open(child, v, st->ctx->run.pool));
    for (;;) {
        val_ref unused_key, element;
        cn_status status = val_items_next(child, &unused_key, &element);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (element.tag != FMT_TAG_STRING) return key_error(st, key);
        cn_slice name = {nullptr, 0};
        CN_TRY(value_text(st, child, false, &element, &name));
        CN_TRY(list_push(st, name));
        (*n)++;
    }
}

static cn_status reader_text(struct copy_state *st, cn_slice text, struct base_src *out)
{
    uint8_t *raw = nullptr;
    if (text.len > LD_TEXT_SHORT_MAX) CN_TRY(store_alloc(st, sizeof(struct val_reader), &raw));
    return ld_text_src(&st->ctx->run, &text, (struct val_reader *)(void *)raw, out);
}

static cn_status item_key(struct copy_state *st, struct copy_item *it, cn_slice key, uint8_t id, const val_ref *v)
{
    struct val_items *parent = &st->maps[0];
    cn_slice text = {nullptr, 0};
    switch (id) {
    case CK_FORMAT:
        CN_TRY(value_string(st, key, parent, v, &text));
        {
            const struct copy_word *word = word_find(copy_formats, COPY_COUNT(copy_formats), text);
            if (word != nullptr) {
                it->format = word->value;
                it->has_format = true;
                return CN_OK;
            }
            return key_error(st, key);
        }
    case CK_HEADER: return value_bool(st, key, v, &it->options.header);
    case CK_ALL_TEXT: return value_bool(st, key, v, &it->options.all_text);
    case CK_NULL_TEXT:
        CN_TRY(value_string(st, key, parent, v, &text));
        return reader_text(st, text, &it->options.null_text);
    case CK_BASE_IRI:
        if (v->tag != FMT_TAG_IRI && v->tag != FMT_TAG_STRING) return key_error(st, key);
        CN_TRY(value_text(st, parent, false, v, &text));
        return reader_text(st, text, &it->options.base_iri);
    case CK_DELIMITER: return value_char(st, key, parent, v, &it->options.delimiter);
    case CK_QUOTE: return value_char(st, key, parent, v, &it->options.quote);
    case CK_ESCAPE: return value_char(st, key, parent, v, &it->options.escape);
    case CK_COMMENT: return value_char(st, key, parent, v, &it->options.comment);
    case CK_ENCODING: {
        CN_TRY(value_string(st, key, parent, v, &text));
        const struct copy_word *word = word_find(copy_encodings, COPY_COUNT(copy_encodings), text);
        if (word == nullptr) return copy_unsupported(st, text, "encoding");
        it->options.encoding = word->value;
        return CN_OK;
    }
    case CK_OUTER_CODEC: {
        CN_TRY(value_string(st, key, parent, v, &text));
        const struct copy_word *word = word_find(copy_codecs, COPY_COUNT(copy_codecs), text);
        if (word == nullptr) return key_error(st, key);
        it->options.outer_codec = word->value;
        return CN_OK;
    }
    case CK_ON_ERROR:
        CN_TRY(value_string(st, key, parent, v, &text));
        if (slice_is(text, "stop")) return CN_OK;
        if (slice_is(text, "skip")) {
            it->options.on_error = IO_ON_ERROR_SKIP;
            return CN_OK;
        }
        return key_error(st, key);
    case CK_COLUMNS:
        CN_TRY(names_copy(st, key, parent, v, &it->columns_at, &it->columns_n));
        it->has_columns = true;
        return CN_OK;
    case CK_RDF_GRAPH:
        if (v->tag != FMT_TAG_IRI && v->tag != FMT_TAG_STRING) return key_error(st, key);
        CN_TRY(value_text(st, parent, false, v, &it->rdf_graph));
        if (it->rdf_graph.len == 0) return key_error(st, key);
        return CN_OK;
    case CK_LABEL_COLUMN:
        it->labcol_at = st->n_lists;
        CN_TRY(value_string(st, key, parent, v, &text));
        CN_TRY(list_push(st, text));
        it->labcol_n = 1;
        return CN_OK;
    case CK_TYPE_COLUMN:
        it->typecol_at = st->n_lists;
        CN_TRY(value_string(st, key, parent, v, &text));
        CN_TRY(list_push(st, text));
        it->typecol_n = 1;
        return CN_OK;
    case CK_TYPES: {
        if (v->tag != FMT_TAG_MAP) return key_error(st, key);
        struct val_items *pairs = &st->maps[1];
        CN_TRY(val_items_open_item(pairs, parent));
        it->types_at = st->n_lists;
        it->has_types = true;
        for (;;) {
            val_ref column_key, type_value;
            cn_status status = val_items_next(pairs, &column_key, &type_value);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            if (column_key.tag != FMT_TAG_STRING) return key_error(st, key);
            cn_slice column = {nullptr, 0}, type = {nullptr, 0};
            CN_TRY(value_text(st, pairs, true, &column_key, &column));
            CN_TRY(value_string(st, key, pairs, &type_value, &type));
            uint8_t tag = 0;
            if (!copy_type_tag(type, &tag)) return type_error(st, column, type);
            CN_TRY(list_push(st, column));
            CN_TRY(list_push(st, type));
            it->types_n++;
        }
    }
    case CK_PROPERTIES: {
        if (v->tag != FMT_TAG_MAP) return key_error(st, key);
        struct val_items *pairs = &st->maps[1];
        CN_TRY(val_items_open_item(pairs, parent));
        it->props_at = st->n_lists;
        for (;;) {
            val_ref from_key, to_value;
            cn_status status = val_items_next(pairs, &from_key, &to_value);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            if (from_key.tag != FMT_TAG_STRING) return key_error(st, key);
            cn_slice from = {nullptr, 0}, stored = {nullptr, 0};
            CN_TRY(value_text(st, pairs, true, &from_key, &from));
            CN_TRY(value_string(st, key, pairs, &to_value, &stored));
            CN_TRY(list_push(st, from));
            CN_TRY(list_push(st, stored));
            it->props_n++;
        }
    }
    case CK_SKIP: return names_copy(st, key, parent, v, &it->skip_at, &it->skip_n);
    case CK_KEY: it->has_key = true; return names_copy(st, key, parent, v, &it->key_at, &it->key_n);
    case CK_KEY_LABEL: it->has_key_label = true; return value_string(st, key, parent, v, &it->key_label);
    case CK_FROM: it->has_from = true; return names_copy(st, key, parent, v, &it->from_at, &it->from_n);
    case CK_TO: it->has_to = true; return names_copy(st, key, parent, v, &it->to_at, &it->to_n);
    case CK_FROM_LABEL: it->has_src = true; return value_string(st, key, parent, v, &it->src_label);
    case CK_TO_LABEL: it->has_dst = true; return value_string(st, key, parent, v, &it->dst_label);
    default: return key_error(st, key);
    }
}

static cn_status option_key(struct copy_state *st, cn_slice key, uint8_t id, const val_ref *v)
{
    struct val_items *parent = &st->maps[0];
    cn_slice text = {nullptr, 0};
    switch (id) {
    case CK_GRAPH: return value_string(st, key, parent, v, &st->graph);
    case CK_SILENT: return value_bool(st, key, v, &st->silent);
    case CK_BULK: {
        bool bulk = false;
        CN_TRY(value_bool(st, key, v, &bulk));
        st->rowwise = !bulk;
        st->bulk_given = true;
        return CN_OK;
    }
    case CK_DUPLICATES:
        CN_TRY(value_string(st, key, parent, v, &text));
        if (slice_is(text, "error")) return CN_OK;
        if (slice_is(text, "first")) {
            st->duplicates = LD_DUP_FIRST;
            return CN_OK;
        }
        if (slice_is(text, "last")) {
            st->duplicates = LD_DUP_LAST;
            return CN_OK;
        }
        return key_error(st, key);
    case CK_MISSING:
        CN_TRY(value_string(st, key, parent, v, &text));
        if (slice_is(text, "error")) return CN_OK;
        if (slice_is(text, "reject")) {
            st->missing = LD_MISSING_REJECT;
            return CN_OK;
        }
        if (slice_is(text, "create")) {
            st->missing = LD_MISSING_CREATE;
            return CN_OK;
        }
        return key_error(st, key);
    case CK_ON_ERROR:
        CN_TRY(value_string(st, key, parent, v, &text));
        if (slice_is(text, "stop")) return CN_OK;
        if (slice_is(text, "skip")) {
            st->on_error = IO_ON_ERROR_SKIP;
            return CN_OK;
        }
        return key_error(st, key);
    case CK_REJECT_LIMIT:
        if (v->tag != FMT_TAG_INTEGER || v->u.i < 0) return key_error(st, key);
        st->reject_limit = (uint64_t)v->u.i;
        return CN_OK;
    case CK_BATCH_ROWS:
        if (v->tag != FMT_TAG_INTEGER || v->u.i < 1) return key_error(st, key);
        st->batch_rows = (uint64_t)v->u.i;
        return CN_OK;
    default: return key_error(st, key);
    }
}

/* Goes through each pair of a map that the statement built: a key, then its value. it is the item being read, or
 * nullptr for OPTIONS. */
static cn_status copy_map_loop(struct copy_state *st, const val_ref *map, struct copy_item *it)
{
    if (ld_value_tag(map) != FMT_TAG_MAP) return copy_fail(st, CN_ERR_ARGUMENT, "COPY takes a map literal of options");
    CN_TRY(val_items_open(&st->maps[0], map, st->ctx->run.pool));
    for (;;) {
        val_ref key_value, value;
        cn_status status = val_items_next(&st->maps[0], &key_value, &value);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (key_value.tag != FMT_TAG_STRING) return copy_fail(st, CN_ERR_ARGUMENT, "COPY keys are names");
        cn_slice key = {nullptr, 0};
        CN_TRY(value_text(st, &st->maps[0], true, &key_value, &key));
        const uint8_t id = copy_key_of(key);
        if (value.tag == FMT_TAG_NULL && copy_nullable(id)) continue;
        if (it != nullptr)
            CN_TRY(item_key(st, it, key, id, &value));
        else
            CN_TRY(option_key(st, key, id, &value));
    }
}

static cn_status expr_eval(struct copy_state *st, plan_ref expr, struct exec_expr *program, val_ref *out)
{
    CN_TRY(exec_expr_open(program, st->ctx, expr));
    cn_status status = exec_expr_eval(program, nullptr, 0, out);
    if (status != CN_OK) exec_expr_close(program);
    return status;
}

static cn_status copy_options(struct copy_state *st, plan_ref expr)
{
    struct exec_expr program;
    val_ref map = {.tag = FMT_TAG_NULL};
    CN_TRY(expr_eval(st, expr, &program, &map));
    cn_status status = copy_map_loop(st, &map, nullptr);
    exec_expr_close(&program);
    return status;
}

static cn_status item_map(struct copy_state *st, struct copy_item *it, plan_ref expr)
{
    struct exec_expr program;
    val_ref map = {.tag = FMT_TAG_NULL};
    CN_TRY(expr_eval(st, expr, &program, &map));
    cn_status status = copy_map_loop(st, &map, it);
    exec_expr_close(&program);
    return status;
}

static cn_status source_new(struct copy_state *st, struct copy_item *it, cn_slice path)
{
    uint8_t *raw = nullptr;
    CN_TRY(store_alloc(st, sizeof(struct copy_source), &raw));
    struct copy_source *src = (struct copy_source *)(void *)raw;
    if (path.ptr != nullptr && !it->has_format) CN_TRY(io_path_format_check(st->ctx, path));
    *src = (struct copy_source){.st = st, .item = it, .path = path};
    struct copy_source *slot = src;
    CN_TRY(pc_array_set(&st->sources, st->n_sources, &slot));
    st->n_sources++;
    return CN_OK;
}

static cn_status host_source_new(struct copy_state *st, struct copy_item *it, uint32_t param)
{
    CN_TRY(source_new(st, it, (cn_slice){nullptr, 0}));
    struct copy_source *src = nullptr;
    CN_TRY(pc_array_get(&st->sources, st->n_sources - 1, &src));
    src->host = true;
    src->param = param;
    return CN_OK;
}

/* Whether expr is a parameter bound to a host source; if so, the source is added. */
static cn_status host_expr(struct copy_state *st, struct copy_item *it, plan_ref expr, bool *added)
{
    struct plan_expr node;
    struct io_source probe;
    *added = false;
    CN_TRY(exec_object_get(st->ctx, expr, &node, sizeof node));
    if (node.kind != PLAN_EXPR_PARAM || st->ctx->host_source == nullptr ||
        st->ctx->host_source(st->ctx->param_ctx, (uint32_t)node.arg, &probe) != CN_OK)
        return CN_OK;
    if ((probe.format == IO_FMT_ARROW_C) != (it->format == IO_FMT_ARROW_C))
        return copy_fail(st, CN_ERR_SEMANTIC,
                         it->format == IO_FMT_ARROW_C
                             ? "format 'arrow_c' reads only a source bound with cn_bind_arrow_source"
                             : "a source bound with cn_bind_arrow_source takes format 'arrow_c'");
    *added = true;
    return host_source_new(st, it, (uint32_t)node.arg);
}

/* A short or long text read byte by byte, through a window of its bytes. */
struct text_cursor {
    struct base_src src;
    struct val_reader reader;
    uint64_t from;
    uint32_t have;
    uint8_t window[256];
};

/* Byte at pos, below text's length. */
static cn_status cursor_byte(struct text_cursor *cur, uint64_t pos, uint8_t *out)
{
    if (pos < cur->from || pos - cur->from >= cur->have) {
        const uint64_t left = cur->src.len - pos;
        const uint32_t want = left < sizeof cur->window ? (uint32_t)left : (uint32_t)sizeof cur->window;
        cur->from = pos;
        cur->have = 0;
        while (cur->have < want) {
            uint32_t n = 0;
            CN_TRY(cur->src.read_at(&cur->src, pos + cur->have, cur->window + cur->have, want - cur->have, &n));
            if (n == 0) return CN_ERR_INTERNAL;
            cur->have += n;
        }
    }
    *out = cur->window[pos - cur->from];
    return CN_OK;
}

/* A path names a file that the OS can open; io refuses a longer one with the same words. */
static cn_status path_check(struct copy_state *st, cn_slice path)
{
    return path.len < IO_PATH_MAX ? CN_OK : copy_fail(st, CN_ERR_ARGUMENT, "file name is not a path");
}

/* The path of a file IRI (RFC 8089): file:path, file:/path or file://[localhost]/path, percent-decoded. On Windows, a
 * drive letter after the slash starts the path. The IRI is a short or long text. */
static cn_status file_iri_path(struct copy_state *st, cn_slice iri, cn_slice *path)
{
    struct text_cursor cur = {.have = 0};
    CN_TRY(ld_text_src(&st->ctx->run, &iri, &cur.reader, &cur.src));
    const uint64_t n = iri.len;
    uint8_t b = 0, b2 = 0;
    static const char scheme[] = "file:";
    for (uint64_t i = 0; i < sizeof scheme - 1; i++) {
        if (n > i) CN_TRY(cursor_byte(&cur, i, &b));
        if (n <= i || (b | 0x20) != (uint8_t)scheme[i])
            return named_error(st, "COPY reads a file IRI, not '%.*s'", iri);
    }
    uint64_t p = 5;
    if (n - p >= 2) {
        CN_TRY(cursor_byte(&cur, p, &b));
        CN_TRY(cursor_byte(&cur, p + 1, &b2));
    }
    if (n - p >= 2 && b == '/' && b2 == '/') {
        static const char localhost[] = "localhost";
        uint64_t end = p + 2;
        bool local = true;
        for (; end < n; end++) {
            CN_TRY(cursor_byte(&cur, end, &b));
            if (b == '/') break;
            local = local && end - (p + 2) < sizeof localhost - 1 && b == (uint8_t)localhost[end - (p + 2)];
        }
        const uint64_t host = end - (p + 2);
        if (host != 0 && !(local && host == sizeof localhost - 1))
            return copy_unsupported(st, iri, "source on another host");
        p = end;
    }
    if (n - p >= 3) {
        uint8_t drive = 0;
        CN_TRY(cursor_byte(&cur, p, &b));
        CN_TRY(cursor_byte(&cur, p + 1, &drive));
        CN_TRY(cursor_byte(&cur, p + 2, &b2));
        if (b == '/' && b2 == ':' && (drive | 0x20) >= 'a' && (drive | 0x20) <= 'z') p++;
    }
    // Decoded path shorter than IRI and IO_PATH_MAX.
    const uint64_t cap = n - p < IO_PATH_MAX ? n - p : IO_PATH_MAX;
    uint8_t *out = nullptr;
    CN_TRY(store_alloc(st, cap == 0 ? 1 : cap, &out));
    uint64_t len = 0;
    for (uint64_t i = p; i < n; i++) {
        if (len == IO_PATH_MAX) return path_check(st, (cn_slice){out, len});
        CN_TRY(cursor_byte(&cur, i, &b));
        if (b != '%') {
            out[len++] = b;
            continue;
        }
        int hi = -1, lo = -1;
        if (i + 2 < n) {
            CN_TRY(cursor_byte(&cur, i + 1, &b));
            CN_TRY(cursor_byte(&cur, i + 2, &b2));
            hi = base_hex_digit(b);
            lo = base_hex_digit(b2);
        }
        if (hi < 0 || lo < 0) return named_error(st, "COPY reads a file IRI, not '%.*s'", iri);
        out[len++] = (uint8_t)(hi << 4 | lo);
        i += 2;
    }
    if (len == 0) return named_error(st, "COPY reads a file IRI, not '%.*s'", iri);
    *path = (cn_slice){out, len};
    return path_check(st, *path);
}

/* A path given as a string value, either a root value (inline or a temp large value) or one read through items. */
static cn_status path_text(struct copy_state *st, struct val_items *items, const val_ref *value, cn_slice *path)
{
    CN_TRY(value->tag == FMT_TAG_LOB_REF ? lob_text(st, value, path) : value_text(st, items, false, value, path));
    return path_check(st, *path);
}

/* The paths of an item's source: a string, a file IRI, or a list of strings. */
static cn_status source_paths(struct copy_state *st, struct copy_item *it, const val_ref *value)
{
    cn_slice path = {nullptr, 0};
    if (it->format == IO_FMT_ARROW_C)
        return copy_fail(st, CN_ERR_SEMANTIC, "format 'arrow_c' reads only a source bound with cn_bind_arrow_source");
    // A path or IRI above an inline value is a temp large value.
    const uint8_t tag = ld_value_tag(value);
    if (tag == FMT_TAG_STRING) {
        CN_TRY(path_text(st, nullptr, value, &path));
        return source_new(st, it, path);
    }
    if (tag == FMT_TAG_IRI) {
        cn_slice iri = {nullptr, 0};
        CN_TRY(value->tag == FMT_TAG_LOB_REF ? lob_text(st, value, &iri) : value_text(st, nullptr, false, value, &iri));
        CN_TRY(file_iri_path(st, iri, &path));
        return source_new(st, it, path);
    }
    if (tag != FMT_TAG_LIST)
        return copy_fail(st, CN_ERR_TYPE, "COPY expects a path, file IRI, list of paths or bound source");
    CN_TRY(val_items_open(&st->maps[2], value, st->ctx->run.pool));
    for (;;) {
        val_ref unused_key, element;
        cn_status status = val_items_next(&st->maps[2], &unused_key, &element);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (element.tag != FMT_TAG_STRING)
            return copy_fail(st, CN_ERR_TYPE, "COPY expects a string in a list of paths");
        CN_TRY(path_text(st, &st->maps[2], &element, &path));
        CN_TRY(source_new(st, it, path));
    }
}

static cn_status name_error(struct copy_state *st, cn_slice name)
{
    return named_error(st, "COPY names '%.*s', which is not a column of its source", name);
}

/* Arrow: the C stream of a bound source, or an IPC stream or file. Each brings its own schema. */
static bool arrow_format(uint8_t format)
{
    return format == IO_FMT_ARROW_C || format == IO_FMT_ARROW_STREAM || format == IO_FMT_ARROW_FILE;
}

/* JSON Lines, JSON and GraphML: the columns are the keys that the rows hold. */
static bool keyed_format(uint8_t format)
{
    return format == IO_FMT_JSONL || format == IO_FMT_JSON || format == IO_FMT_GRAPHML;
}

/* The reader supplies the column names, unless the item lists them. */
static bool prepass_needed(const struct copy_item *it)
{
    return it->format == IO_FMT_PARQUET || arrow_format(it->format) || keyed_format(it->format) || it->options.header ||
           !it->has_columns;
}

static bool rdf_format(uint8_t format)
{
    return format == IO_FMT_NTRIPLES || format == IO_FMT_NQUADS || format == IO_FMT_TURTLE || format == IO_FMT_TRIG ||
           format == IO_FMT_RDFXML || format == IO_FMT_JSONLD;
}

/* An RDF item: its only name is _, because its rows are quads, and it takes none of the keys that shape columns or a
 * dialect. */
static cn_status rdf_item(struct copy_state *st, struct copy_item *it, uint64_t n_names, cn_slice first)
{
    if (n_names != 1 || !slice_is(first, "_"))
        return copy_fail(st, CN_ERR_SEMANTIC, "an RDF COPY item takes the name _");
    const struct io_options *o = &it->options;
    if (it->has_key || it->has_key_label || it->has_from || it->has_to || it->has_src || it->has_dst ||
        it->has_columns || it->has_types || it->labcol_n != 0 || it->typecol_n != 0 || it->skip_n != 0 ||
        it->props_n != 0 || o->header || o->all_text || o->null_text.len != 0 || o->delimiter != 0 || o->quote != 0 ||
        o->escape != 0 || o->comment != 0)
        return copy_fail(st, CN_ERR_SEMANTIC, "an RDF COPY item takes no column, key or dialect keys");
    it->kind = LD_QUADS;
    return CN_OK;
}

/* One item: its maps, its names (labels, or the type), its key or ends, and its sources. */
static cn_status item_build(struct copy_state *st, plan_ref ref)
{
    struct plan_copy_item rec;
    CN_TRY(exec_object_get(st->ctx, ref, &rec, sizeof rec));
    if (rec.source == 0) return copy_fail(st, CN_ERR_ARGUMENT, "a COPY item names no source");
    uint8_t *raw = nullptr;
    CN_TRY(store_alloc(st, sizeof(struct copy_item), &raw));
    struct copy_item *it = (struct copy_item *)(void *)raw;
    memset(it, 0, sizeof *it);
    it->format = IO_FMT_CSV;
    it->kind = LD_NODES;
    if (rec.options != 0) CN_TRY(item_map(st, it, rec.options));
    if (it->has_types && (it->format == IO_FMT_PARQUET || arrow_format(it->format)))
        return copy_fail(st, CN_ERR_SEMANTIC, "types applies to text formats");
    const struct io_options *dialect = &it->options;
    if (keyed_format(it->format) &&
        (dialect->header || dialect->all_text || dialect->null_text.len != 0 || dialect->delimiter != 0 ||
         dialect->quote != 0 || dialect->escape != 0 || dialect->comment != 0))
        return copy_fail(st, CN_ERR_SEMANTIC, "a JSON or GraphML COPY item takes no CSV dialect keys");
    if ((it->format == IO_FMT_GRAPHML || it->format == IO_FMT_RDFXML) && dialect->encoding != IO_ENC_UTF8)
        return copy_fail(st, CN_ERR_SEMANTIC, "an XML document declares its own encoding");
    if (it->rdf_graph.len != 0 && !rdf_format(it->format))
        return copy_fail(st, CN_ERR_SEMANTIC, "rdf_graph applies to RDF formats");
    if (it->has_from != it->has_to) return key_missing(st, it->has_from ? "to" : "from");
    const bool rel = it->has_from;
    it->options.graphml_edges = rel;
    if (!rel && (it->has_src || it->has_dst)) return key_missing(st, "from");
    if (!rel && it->typecol_n != 0) return key_missing(st, "type_column");
    if (rel && it->labcol_n != 0) return key_missing(st, "label_column");

    uint64_t n_names = 0;
    CN_TRY(plan_list_count(st->ctx->arena, rec.names, &n_names));
    it->labels_at = st->n_lists;
    cn_slice first = {nullptr, 0};
    for (uint64_t i = 0; i < n_names; i++) {
        plan_ref name_ref = 0;
        struct plan_name pn;
        CN_TRY(plan_list_get(st->ctx->arena, rec.names, i, &name_ref));
        CN_TRY(exec_object_get(st->ctx, name_ref, &pn, sizeof pn));
        cn_slice name = {nullptr, 0};
        if (pn.is_lob != 0) {
            val_ref lob = {.tag = FMT_TAG_LOB_REF};
            CN_TRY(exec_object_get(st->ctx, pn.bytes, lob.u.raw, sizeof(lob_loc)));
            CN_TRY(lob_text(st, &lob, &name));
        } else if (pn.len != 0) {
            uint8_t *bytes = nullptr;
            CN_TRY(store_alloc(st, pn.len, &bytes));
            CN_TRY(exec_object_get(st->ctx, pn.bytes, bytes, (uint32_t)pn.len));
            name = (cn_slice){bytes, pn.len};
        }
        if (i == 0) first = name;
        if (!rel)
            CN_TRY(list_push(st, name));
        else if (n_names == 1)
            it->type = name;
    }
    if (rdf_format(it->format)) {
        CN_TRY(rdf_item(st, it, n_names, first));
    } else if (rel) {
        if (n_names != 1) return copy_fail(st, CN_ERR_ARGUMENT, "a relationship COPY item takes one name, its type");
        if (!it->has_src) return key_missing(st, "from_label");
        if (!it->has_dst) return key_missing(st, "to_label");
        if (it->typecol_n != 0) {
            if (!slice_is(it->type, "_"))
                return named_error(st, "COPY type_column takes the item name _, not '%.*s'", it->type);
            it->type = (cn_slice){nullptr, 0};
        } else if (slice_is(it->type, "_")) {
            return copy_fail(st, CN_ERR_SEMANTIC, "COPY item name _ needs the type_column key");
        }
        it->kind = LD_RELS;
    } else {
        it->labels_n = n_names;
        if (it->has_key && !it->has_key_label) {
            if (n_names == 0) return key_missing(st, "key_label");
            it->key_label = first;
        }
        if (!it->has_key && it->has_key_label) return key_missing(st, "key");
    }
    if (it->kind != LD_QUADS && it->has_columns && prepass_needed(it))
        return key_error(st, (cn_slice){(const uint8_t *)"columns", 7});

    // A host source is a parameter, alone or as an item of a list literal. The other items are paths.
    bool host = false;
    CN_TRY(host_expr(st, it, rec.source, &host));
    if (host) return CN_OK;
    struct plan_expr node;
    CN_TRY(exec_object_get(st->ctx, rec.source, &node, sizeof node));
    const uint64_t n_items = node.kind == PLAN_EXPR_LIST ? node.child_count : 1;
    for (uint64_t i = 0; i < n_items; i++) {
        plan_ref expr = rec.source;
        if (node.kind == PLAN_EXPR_LIST) {
            CN_TRY(plan_list_get(st->ctx->arena, node.children, i, &expr));
            CN_TRY(host_expr(st, it, expr, &host));
            if (host) continue;
        }
        struct exec_expr program;
        val_ref source = {.tag = FMT_TAG_NULL};
        CN_TRY(expr_eval(st, expr, &program, &source));
        cn_status status = source_paths(st, it, &source);
        exec_expr_close(&program);
        CN_TRY(status);
    }
    return CN_OK;
}

static cn_status host_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct copy_source *src = ctx;
    cn_status status = src->copied.read_at(src->copied.ctx, src->pos, dst, cap, n);
    src->pos += *n;
    return status;
}

static cn_status host_read_at(void *ctx, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct copy_source *src = ctx;
    return src->copied.read_at(src->copied.ctx, off, dst, cap, n);
}

static cn_status host_size(void *ctx, uint64_t *bytes)
{
    const struct copy_source *src = ctx;
    return src->copied.size(src->copied.ctx, bytes);
}

/* Copies each host source into temp, in list order, one slab per step. The host fills each slab on its own thread, so
 * the steps wait in between. The prepass and the job then read the copy. */
static cn_status copy_stage(struct copy_state *st)
{
    for (; st->staging < st->n_sources; st->staging++) {
        struct copy_source *src = nullptr;
        CN_TRY(pc_array_get(&st->sources, st->staging, &src));
        if (!src->host || src->staged) continue;
        if (!src->seek_open) {
            struct io_source in;
            CN_TRY(st->ctx->host_source(st->ctx->param_ctx, src->param, &in));
            in.ordinal = st->staging;
            CN_TRY(io_seekable_open(&src->seek, &st->ctx->run, &in));
            src->seek_open = true;
        }
        for (bool done = false; !done;) CN_TRY(io_seekable_step(&src->seek, &done));
        io_seekable_source(&src->seek, &src->copied);
        src->input = (struct io_source){
            .read = host_read, .read_at = host_read_at, .size = host_size, .ctx = src, .ordinal = st->staging};
        src->staged = true;
    }
    return CN_OK;
}

static cn_status copy_pcs_open(struct copy_state *st)
{
    struct pc_array *arrays[4] = {&st->sources, &st->lists, &st->names, &st->cols};
    const uint32_t elems[4] = {(uint32_t)sizeof(struct copy_source *), (uint32_t)sizeof(cn_slice),
                               (uint32_t)sizeof(cn_slice), (uint32_t)sizeof(struct ld_column)};
    for (uint32_t i = 0; i < 4; i++) {
        cn_status status = pc_array_open(arrays[i], &st->ctx->run, elems[i], 0);
        if (status != CN_OK) {
            for (uint32_t j = 0; j < i; j++) pc_array_close(arrays[j]);
            return status;
        }
    }
    st->pcs_open = true;
    return CN_OK;
}

/* batch_rows commits every batch_rows rows in a transaction of its own. The rows must be written as ordinary versions,
 * by a statement that is its own transaction. */
static cn_status batch_check(struct copy_state *st)
{
    if (st->bulk_given && !st->rowwise)
        return copy_fail(st, CN_ERR_ARGUMENT,
                         "COPY batch_rows writes the rows as ordinary versions: it takes bulk: false");
    if (st->ctx->commit_point == nullptr)
        return copy_fail(st, CN_ERR_NOT_ALLOWED,
                         "COPY batch_rows commits as it goes: it runs as its own transaction, not inside an explicit "
                         "transaction or under PROFILE");
    for (uint32_t i = 0; i < st->n_sources; i++) {
        struct copy_source *src = nullptr;
        CN_TRY(pc_array_get(&st->sources, i, &src));
        if (src->item->kind == LD_QUADS)
            return copy_fail(
                st, CN_ERR_ARGUMENT,
                "COPY batch_rows would split the blank nodes of an RDF document: an RDF load commits once");
    }
    st->rowwise = true;
    return CN_OK;
}

/* The reject target of OPTIONS: a path, or a parameter bound to a host sink, which gets the records once the load is
 * done. */
static cn_status reject_target(struct copy_state *st, plan_ref expr)
{
    struct plan_expr node;
    CN_TRY(exec_object_get(st->ctx, expr, &node, sizeof node));
    if (node.kind == PLAN_EXPR_PARAM && st->ctx->host_sink != nullptr &&
        st->ctx->host_sink(st->ctx->param_ctx, (uint32_t)node.arg, &st->reject_host) == CN_OK) {
        st->reject_to_host = true;
        return CN_OK;
    }
    struct exec_expr program;
    val_ref value = {.tag = FMT_TAG_NULL};
    CN_TRY(expr_eval(st, expr, &program, &value));
    const uint8_t tag = ld_value_tag(&value);
    const cn_slice key = {(const uint8_t *)"reject", 6};
    cn_status status = CN_OK;
    if (tag == FMT_TAG_STRING) status = path_text(st, nullptr, &value, &st->reject);
    if (status == CN_OK && tag != FMT_TAG_NULL && st->reject.len == 0) status = key_error(st, key);
    exec_expr_close(&program);
    return status;
}

static cn_status copy_eval(exec_op *oper, struct copy_state *st)
{
    struct plan_node node;
    CN_TRY(exec_node_get(st->ctx, oper->node, &node));
    struct plan_copy_from rec;
    CN_TRY(exec_object_get(st->ctx, node.params, &rec, sizeof rec));
    st->graph = (cn_slice){(const uint8_t *)copy_default_graph, sizeof copy_default_graph - 1};
    if (rec.options != 0) CN_TRY(copy_options(st, rec.options));
    if (rec.reject != 0) CN_TRY(reject_target(st, rec.reject));
    uint64_t n_items = 0;
    CN_TRY(plan_list_count(st->ctx->arena, rec.items, &n_items));
    for (uint64_t i = 0; i < n_items; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(st->ctx->arena, rec.items, i, &ref));
        CN_TRY(item_build(st, ref));
    }
    return st->batch_rows != 0 ? batch_check(st) : CN_OK;
}

static cn_status list_has(struct copy_state *st, uint64_t at, uint64_t n, cn_slice name, bool *found)
{
    *found = false;
    for (uint64_t i = 0; i < n && !*found; i++) {
        cn_slice entry = {nullptr, 0};
        CN_TRY(pc_array_get(&st->lists, at + i, &entry));
        CN_TRY(text_eq(st, entry, name, found));
    }
    return CN_OK;
}

static cn_status name_listed(struct copy_state *st, const struct copy_source *src, uint64_t count, cn_slice name,
                             bool *found)
{
    *found = false;
    for (uint64_t i = 0; i < count && !*found; i++) {
        cn_slice column = {nullptr, 0};
        CN_TRY(pc_array_get(&st->names, src->cols_at + i, &column));
        CN_TRY(text_eq(st, column, name, found));
    }
    return CN_OK;
}

/* Every name in a list (at, n) must be a column of the source; any other name is an error. */
static cn_status check_listed(struct copy_state *st, const struct copy_source *src, uint64_t at, uint64_t n,
                              uint64_t stride)
{
    for (uint64_t j = 0; j < n; j++) {
        cn_slice entry = {nullptr, 0};
        bool found = false;
        CN_TRY(pc_array_get(&st->lists, at + j * stride, &entry));
        CN_TRY(name_listed(st, src, src->n_cols, entry, &found));
        if (!found) return name_error(st, entry);
    }
    return CN_OK;
}

static cn_status rename_of(struct copy_state *st, const struct copy_item *it, cn_slice name, cn_slice *out)
{
    *out = name;
    for (uint64_t k = 0; k < it->props_n; k++) {
        cn_slice from = {nullptr, 0};
        CN_TRY(pc_array_get(&st->lists, it->props_at + 2 * k, &from));
        bool eq = false;
        CN_TRY(text_eq(st, from, name, &eq));
        if (!eq) continue;
        return pc_array_get(&st->lists, it->props_at + 2 * k + 1, out);
    }
    return CN_OK;
}

/* Whether the item's properties map lists name as a column that it renames. */
static cn_status renamed_has(struct copy_state *st, const struct copy_item *it, cn_slice name, bool *found)
{
    *found = false;
    for (uint64_t k = 0; k < it->props_n && !*found; k++) {
        cn_slice from = {nullptr, 0};
        CN_TRY(pc_array_get(&st->lists, it->props_at + 2 * k, &from));
        CN_TRY(text_eq(st, from, name, found));
    }
    return CN_OK;
}

/* The role of each column of a source, from the names in its item's keys, ends, skip, renames, label column and type
 * column. */
static cn_status copy_roles(struct copy_state *st, const struct copy_source *src)
{
    const struct copy_item *it = src->item;
    for (uint64_t i = 0; i < src->n_cols; i++) {
        cn_slice name = {nullptr, 0};
        CN_TRY(pc_array_get(&st->names, src->cols_at + i, &name));
        if (it->options.header && !name.len) return copy_fail(st, CN_ERR_ARGUMENT, "empty CSV header");
        bool key = false, from = false, to = false, skip = false, label = false, type = false;
        CN_TRY(list_has(st, it->key_at, it->key_n, name, &key));
        CN_TRY(list_has(st, it->from_at, it->from_n, name, &from));
        CN_TRY(list_has(st, it->to_at, it->to_n, name, &to));
        CN_TRY(list_has(st, it->skip_at, it->skip_n, name, &skip));
        CN_TRY(list_has(st, it->labcol_at, it->labcol_n, name, &label));
        CN_TRY(list_has(st, it->typecol_at, it->typecol_n, name, &type));
        if (skip && (key || from || to)) return name_error(st, name);
        if (label || type) {
            bool renamed = false;
            CN_TRY(renamed_has(st, it, name, &renamed));
            if (skip || key || from || to || renamed)
                return named_error(st, "COPY column '%.*s' is a label or type column and takes no other role", name);
        }
        struct ld_column column = {.role = LD_COL_PROPERTY};
        if (skip)
            column.role = LD_COL_SKIP;
        else if (key)
            column.role = LD_COL_KEY;
        else if (from)
            column.role = LD_COL_SRC_KEY;
        else if (to)
            column.role = LD_COL_DST_KEY;
        else if (label)
            column.role = LD_COL_LABEL;
        else if (type)
            column.role = LD_COL_TYPE;
        if (column.role == LD_COL_PROPERTY || column.role == LD_COL_KEY) {
            CN_TRY(rename_of(st, it, name, &column.property));
            if (!column.property.len) return copy_fail(st, CN_ERR_ARGUMENT, "empty COPY property name");
        } else if (it->options.header) {
            // These columns never reach the property collision check.
            bool repeated;
            CN_TRY(name_listed(st, src, i, name, &repeated));
            if (repeated) return copy_fail(st, CN_ERR_ARGUMENT, "duplicate CSV header");
        }
        CN_TRY(pc_array_set(&st->cols, src->cols_at + i, &column));
    }
    CN_TRY(check_listed(st, src, it->key_at, it->key_n, 1));
    CN_TRY(check_listed(st, src, it->from_at, it->from_n, 1));
    CN_TRY(check_listed(st, src, it->to_at, it->to_n, 1));
    CN_TRY(check_listed(st, src, it->skip_at, it->skip_n, 1));
    CN_TRY(check_listed(st, src, it->props_at, it->props_n, 2));
    CN_TRY(check_listed(st, src, it->labcol_at, it->labcol_n, 1));
    CN_TRY(check_listed(st, src, it->typecol_at, it->typecol_n, 1));
    return check_listed(st, src, it->types_at, it->types_n, 2);
}

/* The names of a file without a header: those of the columns key, in order. */
static cn_status copy_list_names(struct copy_state *st, struct copy_source *src)
{
    const struct copy_item *it = src->item;
    src->cols_at = st->n_cols;
    src->n_cols = it->columns_n;
    for (uint64_t i = 0; i < it->columns_n; i++) {
        cn_slice name = {nullptr, 0};
        CN_TRY(pc_array_get(&st->lists, it->columns_at + i, &name));
        CN_TRY(pc_array_set(&st->names, st->n_cols + i, &name));
    }
    st->n_cols += it->columns_n;
    return CN_OK;
}

static void copy_pre_close(struct copy_state *st)
{
    if (st->reader_open) {
        io_reader_close(&st->reader);
        st->reader_open = false;
    }
    if (st->file_open) {
        st->source.close(st->source.ctx);
        st->file_open = false;
    }
    st->read_done = false;
}

static cn_status ignore_write(void *, const uint8_t *, uint32_t)
{
    return CN_OK;
}

static cn_status ignore_finish(void *, bool)
{
    return CN_OK;
}

/* The header of a file: its reader reads the first batch, after which the names are known, and the names are kept.
 * Waits pass up, and the same reader then goes on. */
static cn_status copy_prepass(struct copy_state *st, struct copy_source *src)
{
    if (!st->batch_held) {
        CN_TRY(mem_slab_get(st->ctx->run.runtime, st->ctx->run.account, &st->batch));
        st->batch_held = true;
    }
    if (!st->reader_open) {
        if (src->host) {
            src->pos = 0;
            st->source = src->input;
        } else {
            CN_TRY(io_source_open_path(st->ctx, src->path, &st->file, &st->source));
            st->file_open = true;
        }
        st->source.ordinal = st->pre;
        // The load reads the rows of the first batch again, and counts and rejects them then. Here they are dropped.
        st->prepass = src->item->options;
        st->prepass.on_error = src->item->options.on_error == IO_ON_ERROR_SKIP || st->on_error == IO_ON_ERROR_SKIP
                                   ? IO_ON_ERROR_SKIP
                                   : IO_ON_ERROR_STOP;
        st->ignore = (struct io_sink){.write = ignore_write, .finish = ignore_finish};
        st->prepass.reject = &st->ignore;
        st->prepass.reject_limit = UINT64_MAX;
        // A reader that failed to open may still hold its window and arrays; closing it frees them.
        st->reader_open = true;
        CN_TRY(io_reader_open(&st->reader, st->ctx, src->item->format, &st->prepass, &st->source));
    }
    if (!st->read_done) {
        const cn_status status = io_reader_next(&st->reader, (struct exec_batch *)st->batch.ptr);
        if (status == CN_WAIT) return CN_WAIT;
        if (status != CN_EOF) CN_TRY(status);
        st->read_done = true;
    }
    struct io_schema schema = {0};
    CN_TRY(io_reader_schema(&st->reader, &schema));
    src->cols_at = st->n_cols;
    src->n_cols = schema.n_columns;
    for (uint64_t i = 0; i < schema.n_columns; i++) {
        struct io_column column = {0};
        CN_TRY(schema.column(schema.ctx, i, &column));
        cn_slice name = {nullptr, 0};
        CN_TRY(text_copy(st, column.name.ptr, column.name.len, &name));
        CN_TRY(pc_array_set(&st->names, st->n_cols + i, &name));
    }
    st->n_cols += schema.n_columns;
    copy_pre_close(st);
    // The load reads the host source from its start. The job asks for a source again while another one is being read.
    src->pos = 0;
    return CN_OK;
}

static cn_status copy_names(struct copy_state *st)
{
    for (; st->pre < st->n_sources; st->pre++) {
        struct copy_source *src = nullptr;
        CN_TRY(pc_array_get(&st->sources, st->pre, &src));
        if (src->item->kind == LD_QUADS) continue;
        if (prepass_needed(src->item))
            CN_TRY(copy_prepass(st, src));
        else
            CN_TRY(copy_list_names(st, src));
        CN_TRY(copy_roles(st, src));
    }
    return CN_OK;
}

static cn_status copy_label(void *ctx, uint64_t index, cn_slice *out)
{
    const struct copy_source *src = ctx;
    return pc_array_get(&src->st->lists, src->item->labels_at + index, out);
}

static cn_status copy_column(void *ctx, uint64_t index, struct ld_column *out)
{
    const struct copy_source *src = ctx;
    return pc_array_get(&src->st->cols, src->cols_at + index, out);
}

/* The declared tag of column index of a source: the type in its types entry, or sampled when it has none. */
static cn_status copy_schema_column(void *ctx, uint64_t index, struct io_column *out)
{
    const struct copy_source *src = ctx;
    const struct copy_item *it = src->item;
    *out = (struct io_column){0};
    CN_TRY(pc_array_get(&src->st->names, src->cols_at + index, &out->name));
    for (uint64_t k = 0; k < it->types_n; k++) {
        cn_slice column = {nullptr, 0}, type = {nullptr, 0};
        CN_TRY(pc_array_get(&src->st->lists, it->types_at + 2 * k, &column));
        bool eq = false;
        CN_TRY(text_eq(src->st, column, out->name, &eq));
        if (!eq) continue;
        CN_TRY(pc_array_get(&src->st->lists, it->types_at + 2 * k + 1, &type));
        return copy_type_tag(type, &out->tag) ? CN_OK : CN_ERR_INTERNAL;
    }
    return CN_OK;
}

static cn_status copy_source_at(void *ctx, uint32_t index, struct ld_source *out)
{
    struct copy_state *st = ctx;
    struct copy_source *src = nullptr;
    CN_TRY(pc_array_get(&st->sources, index, &src));
    const struct copy_item *it = src->item;
    *out = (struct ld_source){0};
    out->kind = it->kind;
    out->format = it->format;
    out->path = src->path;
    if (src->host) out->input = &src->input;
    out->options = &it->options;
    if (it->has_types) {
        src->options = it->options;
        src->schema = (struct io_schema){.n_columns = src->n_cols, .column = copy_schema_column, .ctx = src};
        src->options.schema = &src->schema;
        out->options = &src->options;
    }
    out->labels = (struct ld_names){.n = it->labels_n, .get = copy_label, .ctx = src};
    out->key_label = it->key_label;
    out->type = it->type;
    out->src_label = it->src_label;
    out->dst_label = it->dst_label;
    out->rdf_graph = it->rdf_graph;
    out->n_columns = src->n_cols;
    out->column = copy_column;
    out->column_ctx = src;
    return CN_OK;
}

/* Adds the counts of the batch that ended to those of the batches before it. */
static void result_add(struct copy_state *st)
{
    struct ld_result part = {0};
    ld_job_result(&st->job, &part);
    struct ld_result *sum = &st->result;
    sum->rows_read += part.rows_read;
    sum->nodes_loaded += part.nodes_loaded;
    sum->rels_loaded += part.rels_loaded;
    sum->quads_loaded += part.quads_loaded;
    sum->rows_rejected += part.rows_rejected;
    sum->duplicates_dropped += part.duplicates_dropped;
    sum->nodes_created += part.nodes_created;
    sum->path = part.path;
}

/* A failure after batches committed: they stay, and the error says how many rows they wrote. */
static cn_status batch_failed(struct copy_state *st, cn_status status)
{
    if (st->batches == 0) return status;
    struct base_error *err = st->ctx->run.error;
    char note[128];
    (void)snprintf(note, sizeof note, "%s%" PRIu64 " rows were committed in %" PRIu64 " batches before this failure",
                   err->code != CN_OK && err->message[0] != 0 ? "; " : "", st->committed_rows, st->batches);
    if (err->code == CN_OK) return base_error_set(err, status, 0, note);
    const size_t note_len = strlen(note);
    size_t len = 0;
    while (len < sizeof err->message && err->message[len] != 0) len++;
    if (len + note_len >= sizeof err->message) len = sizeof err->message - note_len - 1;
    // Never cut the message inside a UTF-8 character.
    while (len > 0 && ((uint8_t)err->message[len] & 0xC0) == 0x80) len--;
    memcpy(err->message + len, note, note_len + 1);
    return status;
}

static cn_status copy_job(struct copy_state *st)
{
    // This is entered again after each wait, but the job opens only once.
    if (!st->job_open) {
        if (st->reject_to_host) {
            // The load writes its rejects as it goes, and a host sink cannot wait at that point, so they go to temp
            // first.
            st->spool_open = true;
            CN_TRY(tmp_stream_create(&st->ctx->run, TMP_FORWARD, &st->reject_spool));
            st->reject_sink = ld_spool_sink(&st->reject_spool);
            st->reject_open = true;
        } else if (st->reject.len != 0) {
            CN_TRY(io_sink_open_path(st->ctx, st->reject, &st->reject_file, &st->reject_sink));
            st->reject_open = true;
        }
        st->spec = (struct ld_spec){.graph = st->graph,
                                    .n_sources = st->n_sources,
                                    .source = copy_source_at,
                                    .ctx = st,
                                    .reject = st->reject_open ? &st->reject_sink : nullptr,
                                    .reject_limit = st->reject_limit,
                                    .duplicates = st->duplicates,
                                    .missing = st->missing,
                                    .on_error = st->on_error,
                                    .rowwise = st->rowwise,
                                    .silent = st->silent,
                                    .batch_rows = st->batch_rows};
        st->env = (struct ld_env){.exec = st->ctx};
        st->job_open = true;
        CN_TRY(ld_job_open(&st->job, &st->env, &st->spec));
    }
    for (;;) {
        if (st->committing) {
            st->ctx->wait = st->stmt_wait;
            cn_status status = st->ctx->commit_point(st->ctx->param_ctx);
            if (status == CN_WAIT) return CN_WAIT;
            if (status != CN_OK) return batch_failed(st, status);
            st->committing = false;
            st->batches++;
            st->committed_rows = st->result.rows_read - st->result.rows_rejected;
            if (!st->more) break;
            status = ld_job_next(&st->job);
            if (status != CN_OK) return batch_failed(st, status);
        }
        bool done = false;
        const cn_status status = ld_bulk_step(&st->job, &done);
        if (status == CN_WAIT) {
            *st->stmt_wait = *ld_job_wait(&st->job);
            return CN_WAIT;
        }
        if (status != CN_OK) return batch_failed(st, status);
        if (!done) continue;
        result_add(st);
        if (st->batch_rows == 0) break;
        // Every batch commits here, including the last one, so a failed commit of any batch says what the earlier ones
        // kept.
        st->more = ld_job_more(&st->job);
        st->committing = true;
    }
    return CN_OK;
}

static cn_status copy_job_end(struct copy_state *st)
{
    ld_job_close(&st->job);
    st->job_open = false;
    if (!st->reject_open) return CN_OK;
    st->reject_open = false;
    return st->reject_sink.finish(st->reject_sink.ctx, true);
}

static bool copy_waits(cn_status status)
{
    return status == CN_WAIT || status == CN_PENDING;
}

/* The spooled reject is written to the host sink per slab after the write, then the host sink's finish(1). */
static cn_status copy_rejects(struct copy_state *st)
{
    st->ctx->wait = st->stmt_wait;
    if (!st->batch_held) {
        CN_TRY(mem_slab_get(st->ctx->run.runtime, st->ctx->run.account, &st->batch));
        st->batch_held = true;
    }
    if (!st->rejects_sent) {
        CN_TRY(ld_spool_send(&st->reject_spool, &st->reject_host, &st->spool_reader, &st->spool_reading, &st->batch,
                             &st->piece_len));
        st->rejects_sent = true;
    }
    return st->reject_host.finish(st->reject_host.ctx, true);
}

static cn_status copy_emit(exec_op *oper, struct copy_state *st)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    const uint64_t cells[7] = {st->result.rows_read,    st->result.nodes_loaded,  st->result.rels_loaded,
                               st->result.quads_loaded, st->result.rows_rejected, st->result.duplicates_dropped,
                               st->result.nodes_created};
    CN_TRY(exec_row_begin_or_emit(oper, out));
    for (uint32_t i = 0; i < 7; i++) {
        const val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)cells[i]};
        const cn_status status = exec_batch_cell_set(ctx, out, i, &value);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
    }
    CN_TRY(exec_row_end_or_emit(oper, out));
    // The append path writes through the store, which counts its changes; the fast path builds the graph whole.
    if (ctx->counts != nullptr && st->result.path == LD_PATH_FAST) {
        atomic_fetch_add_explicit(&ctx->counts[BASE_NODES_CREATED], st->result.nodes_loaded + st->result.nodes_created,
                                  memory_order_relaxed);
        atomic_fetch_add_explicit(&ctx->counts[BASE_RELS_CREATED], st->result.rels_loaded, memory_order_relaxed);
    }
    st->stage = CS_DONE;
    return CN_OK;
}

static cn_status copy_run(exec_op *oper, struct copy_state *st)
{
    cn_status status = CN_OK;
    for (;;) {
        switch (st->stage) {
        case CS_EVAL:
            CN_TRY(copy_pcs_open(st));
            CN_TRY(copy_eval(oper, st));
            st->stage = CS_STAGE;
            break;
        case CS_STAGE:
            CN_TRY(copy_stage(st));
            st->stage = CS_NAMES;
            break;
        case CS_NAMES:
            CN_TRY(copy_names(st));
            st->stage = CS_JOB;
            break;
        case CS_JOB:
            status = copy_job(st);
            if (copy_waits(status)) return status;
            // The reject records of the batches that stay are kept with them.
            if (status != CN_OK) {
                if (st->batches == 0 || !st->reject_open) return status;
                st->failed = status;
                st->failure = *st->ctx->run.error;
            }
            status = copy_job_end(st);
            if (st->failed == CN_OK) CN_TRY(status);
            st->stage = st->reject_to_host && status == CN_OK ? CS_REJECTS : CS_EMIT;
            break;
        case CS_REJECTS:
            status = copy_rejects(st);
            if (copy_waits(status)) return status;
            if (st->failed == CN_OK) CN_TRY(status);
            st->stage = CS_EMIT;
            break;
        case CS_EMIT:
            if (st->failed == CN_OK) return copy_emit(oper, st);
            *st->ctx->run.error = st->failure;
            return st->failed;
        default: return CN_EOF;
        }
    }
}

static void copy_abort(struct copy_state *st)
{
    if (st->job_open) {
        ld_job_close(&st->job);
        st->job_open = false;
    }
    if (st->reject_open) {
        st->reject_open = false;
        (void)st->reject_sink.finish(st->reject_sink.ctx, false);
    }
    copy_pre_close(st);
}

static cn_status copy_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct copy_priv *priv = (struct copy_priv *)(void *)oper->priv;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    mem_slab slab;
    CN_TRY(exec_op_slab(oper, &slab));
    priv->state = slab;
    memset(slab.ptr, 0, sizeof(struct copy_state));
    struct copy_state *st = slab.ptr;
    st->ctx = ctx;
    st->reject_limit = UINT64_MAX;
    return CN_OK;
}

static cn_status copy_finish(exec_op *oper)
{
    struct copy_state *st = state_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    st->stmt_wait = ctx->wait;
    const cn_status status = copy_run(oper, st);
    ctx->wait = st->stmt_wait;
    if (status != CN_OK && !copy_waits(status) && status != CN_EOF) copy_abort(st);
    return status;
}

static cn_status copy_push(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

static void chunks_put(struct copy_state *st)
{
    while (st->chunks != nullptr) {
        struct copy_chunk *next = st->chunks->next;
        mem_slab_put(st->ctx->run.runtime, st->ctx->run.account, (mem_slab){.ptr = st->chunks});
        st->chunks = next;
    }
}

static void copy_close(exec_op *oper)
{
    struct copy_priv *priv = (struct copy_priv *)(void *)oper->priv;
    struct copy_state *st = priv->state.ptr;
    if (st == nullptr) return;
    copy_abort(st);
    struct run_ctx *run = &st->ctx->run;
    if (st->batch_held) mem_slab_put(run->runtime, run->account, st->batch);
    if (st->spool_reading) tmp_reader_close(&st->spool_reader);
    if (st->spool_open) tmp_stream_drop(&st->reject_spool);
    for (const struct copy_long *node = st->longs; node != nullptr; node = node->next) lob_drop_temp(run, &node->loc);
    // The sources live in the chunks.
    for (uint32_t i = 0; st->pcs_open && i < st->n_sources; i++) {
        struct copy_source *src = nullptr;
        if (pc_array_get(&st->sources, i, &src) == CN_OK && src->seek_open) io_seekable_close(&src->seek);
    }
    chunks_put(st);
    if (st->pcs_open) {
        pc_array_close(&st->sources);
        pc_array_close(&st->lists);
        pc_array_close(&st->names);
        pc_array_close(&st->cols);
    }
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

struct load_priv {
    struct copy_priv copy; /* first: state_of reads it */
    mem_slab batch;        /* the reader's rows, saved while parked */
    struct exec_expr source;
    struct io_schema schema;
    struct pc_array order;
    uint32_t pos, row, delimiter;
    bool header, ordered;
};
static_assert(sizeof(struct load_priv) <= sizeof(((exec_op *)nullptr)->priv) && offsetof(struct load_priv, copy) == 0);

static cn_status load_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct load_priv *load = (void *)oper->priv;
    struct plan_node node;
    struct plan_load params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(exec_expr_open(&load->source, ctx, params.source));
    for (uint32_t i = 0; i < 2; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(ctx->arena, params.options, i, &ref));
        if (ref == 0) continue;
        struct exec_expr expr;
        val_ref value;
        CN_TRY(exec_expr_open(&expr, ctx, ref));
        cn_status status = exec_expr_eval(&expr, nullptr, 0, &value);
        exec_expr_close(&expr);
        CN_TRY(status);
        if (i == 0)
            load->header = value.tag == FMT_TAG_TRUE;
        else if (value.tag == FMT_TAG_STRING && value.u.s.len == 1 && value.u.s.ptr[0])
            load->delimiter = value.u.s.ptr[0];
        else if (value.tag != FMT_TAG_NULL)
            return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, "FIELDTERMINATOR takes one ASCII character");
    }
    return CN_OK;
}

static cn_status load_file(exec_op *oper, struct exec_batch *input, uint32_t row)
{
    struct load_priv *load = (void *)oper->priv;
    CN_TRY(copy_open(oper, exec_op_ctx(oper)));
    struct copy_state *st = state_of(oper);
    val_ref value;
    CN_TRY(exec_expr_eval(&load->source, input, row, &value));
    if (ld_value_tag(&value) != FMT_TAG_STRING) return copy_fail(st, CN_ERR_TYPE, "LOAD CSV expects a file path");
    cn_slice path = {0};
    cn_status status = path_text(st, nullptr, &value, &path);
    if (value.tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&st->ctx->run, &value))
        exec_lob_unref(st->ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
    CN_TRY(status);
    if (path.len >= 5 && memcmp(path.ptr, "file:", 5) == 0) CN_TRY(file_iri_path(st, path, &path));
    CN_TRY(io_source_open_path(st->ctx, path, &st->file, &st->source));
    st->file_open = true;
    st->prepass = (struct io_options){.all_text = true, .header = load->header, .delimiter = load->delimiter};
    CN_TRY(mem_slab_get(st->ctx->run.runtime, st->ctx->run.account, &load->batch));
    memset(load->batch.ptr, 0, sizeof(struct exec_batch));
    st->reader_open = true;
    return io_reader_open(&st->reader, st->ctx, IO_FMT_CSV, &st->prepass, &st->source);
}

/* Map keys are encoded in byte order. Keep the permutation once per file, even for a paged header. */
static cn_status load_header(struct copy_state *st, struct load_priv *load)
{
    struct io_schema *schema = &load->schema;
    CN_TRY(pc_array_open(&load->order, &st->ctx->run, sizeof(uint32_t), PC_HINT_GROW));
    load->ordered = true;
    uint8_t *key = nullptr;
    uint64_t cap = 0;
    for (uint32_t i = 0; i < schema->n_columns; i++) {
        struct io_column col;
        CN_TRY(schema->column(schema->ctx, i, &col));
        uint64_t n = col.name.len;
        if (!n) return copy_fail(st, CN_ERR_ARGUMENT, "empty CSV header");
        if (n > cap) {
            cap = n * 2;
            CN_TRY(store_alloc(st, cap, &key));
        }
        memcpy(key, col.name.ptr, n);
        uint32_t j = i;
        while (j > 0) {
            uint32_t prev = 0;
            CN_TRY(pc_array_get(&load->order, j - 1, &prev));
            CN_TRY(schema->column(schema->ctx, prev, &col));
            uint64_t common = n < col.name.len ? n : col.name.len;
            int order = memcmp(col.name.ptr, key, common);
            if (order < 0 || (order == 0 && col.name.len < n)) break;
            if (order == 0 && col.name.len == n) return copy_fail(st, CN_ERR_ARGUMENT, "duplicate CSV header");
            CN_TRY(pc_array_set(&load->order, j--, &prev));
        }
        CN_TRY(pc_array_set(&load->order, j, &i));
    }
    return CN_OK;
}

static cn_status load_fields(struct copy_state *st, struct load_priv *load, struct fn_out *fields)
{
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    for (uint32_t i = 0; i < load->schema.n_columns; i++) {
        uint32_t col = i;
        if (load->header) {
            struct io_column field;
            CN_TRY(pc_array_get(&load->order, i, &col));
            CN_TRY(load->schema.column(load->schema.ctx, col, &field));
            CN_TRY(fn_out_key(fields, field.name.ptr, field.name.len));
        }
        val_ref value;
        CN_TRY(exec_cell_read(st->ctx, load->batch.ptr, col + 1, load->row, buf, &value));
        CN_TRY(fn_out_item(fields, &value));
    }
    return CN_OK;
}

static void load_end(exec_op *oper)
{
    struct load_priv *load = (void *)oper->priv;
    if (load->batch.ptr != nullptr) {
        struct exec_ctx *ctx = exec_op_ctx(oper);
        exec_batch_unref(ctx->lobs, load->batch.ptr);
        mem_slab_put(ctx->run.runtime, ctx->run.account, load->batch);
        load->batch = (mem_slab){0};
    }
    if (load->ordered) pc_array_close(&load->order);
    load->ordered = false;
    load->row = 0;
    copy_close(oper);
}

static cn_status load_push(exec_op *oper, struct exec_batch *input)
{
    struct load_priv *load = (void *)oper->priv;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    for (; load->pos < exec_live_count(input); load->pos++) {
        uint32_t row = exec_live_row(input, load->pos);
        if (state_of(oper) == nullptr) {
            // The next turn may make this call again: it opens the file from the start.
            const cn_status opened = load_file(oper, input, row);
            if (opened != CN_OK) {
                load_end(oper);
                return opened;
            }
        }
        struct copy_state *st = state_of(oper);
        struct exec_batch *batch = load->batch.ptr;
        for (;;) {
            if (load->row == batch->rows) {
                exec_batch_unref(ctx->lobs, batch);
                exec_batch_clear(batch);
                load->row = 0;
                cn_status status = io_reader_next(&st->reader, batch);
                if (status == CN_EOF) break;
                CN_TRY(status);
                CN_TRY(io_reader_schema(&st->reader, &load->schema));
                if (load->header && !load->ordered) CN_TRY(load_header(st, load));
            }
            CN_TRY(exec_row_begin_or_emit(oper, out));
            struct fn_out fields;
            fn_out_init(&fields, ctx, load->header ? FMT_TAG_MAP : FMT_TAG_LIST);
            cn_status status = load_fields(st, load, &fields);
            val_ref value = {0};
            if (status == CN_OK)
                status = fn_out_keep(&fields, &value);
            else
                fn_out_close(&fields);
            if (status == CN_OK) status = exec_copy_cells(ctx, input, row, out, 0);
            if (status == CN_OK) status = exec_batch_cell_set(ctx, out, input->n_cols, &value);
            if (value.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
            if (status != CN_OK) return exec_row_fail(oper, out, status);
            CN_TRY(exec_row_end_or_emit(oper, out));
            load->row++;
        }
        load_end(oper);
    }
    load->pos = 0;
    return CN_OK;
}

/* The chunks hold only the path, already open, and the header's key buffer, already used. */
static cn_status load_park(exec_op *oper)
{
    struct load_priv *load = (void *)oper->priv;
    struct copy_state *st = state_of(oper);
    if (st == nullptr) return CN_OK;
    chunks_put(st);
    CN_TRY(io_reader_park(&st->reader));
    if (load->ordered) CN_TRY(pc_array_park(&load->order));
    if (load->batch.ptr == nullptr || exec_batch_has_lobs(load->batch.ptr)) return CN_OK;
    return exec_save_slab(oper, &load->batch);
}

static cn_status load_unpark(exec_op *oper)
{
    struct copy_state *st = state_of(oper);
    return st == nullptr ? CN_OK : io_reader_unpark(&st->reader);
}

static void load_close(exec_op *oper)
{
    struct load_priv *load = (void *)oper->priv;
    load_end(oper);
    exec_expr_close(&load->source);
}

cn_status ld_register(void)
{
    static const exec_vtab vtab = {copy_open, copy_push, copy_finish, exec_no_park, exec_no_park, copy_close};
    const struct exec_op_decl decl = {.min_slabs = 1, .want_slabs = 1, .flags = EXEC_OP_WRITES};
    CN_TRY(exec_op_register(PLAN_OP_COPY_FROM, &vtab, &decl));
    static const exec_vtab csv = {load_open, load_push, nullptr, load_park, load_unpark, load_close};
    const struct exec_op_decl stream = {
        .min_slabs = 5, .want_slabs = 5, .flags = EXEC_OP_KEEPS_ORDER | EXEC_OP_PARK_INPUT};
    CN_TRY(exec_op_register(PLAN_OP_LOAD, &csv, &stream));
    return ld_export_register();
}
