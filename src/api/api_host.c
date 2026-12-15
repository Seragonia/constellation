/* Host registrations: cn_register_function, cn_register_aggregate, cn_register_table_function and
 * cn_register_table_procedure, and the
 * cn_fn_* calls a callback makes. A registration lives in a chunk of its own until the database closes; its registry
 * entry points into it. */
#include <stddef.h>
#include <string.h>

#include "api_stmt.h"
#include "exec_internal.h"

/* A cell of a table procedure: text (a string, bytes or IRI) as its content, any other value as its encoding, in
 * pieces of at most one chunk allocation. */
struct host_piece {
    struct host_piece *next;
    uint32_t len;
    uint8_t bytes[];
};
struct host_cell {
    struct host_piece *first;
    uint64_t len;
    uint8_t tag; /* the text's tag, or FMT_TAG_LOB_REF for an encoding */
};

/* A table's cells in row order, in runs of one chunk allocation each. */
struct cell_run {
    struct cell_run *next;
    uint32_t n;
    struct host_cell cells[];
};
struct cell_pos {
    const struct cell_run *run;
    uint32_t off;
};

struct api_host {
    struct api_host *next;
    mem_chunk chunk;
    struct api_engine *engine;
    void *user;
    cn_function_def function;     /* a scalar function */
    cn_aggregate_def aggregate;   /* an aggregate */
    struct exec_agg_vtab agg_vt;  /* a fixed-state aggregate's, of its state_size */
    cn_table_function_def table;  /* a table function */
    struct cell_run *cells;       /* a table procedure */
    uint64_t rows;
    uint32_t inputs, outputs;
    struct func_column cols[]; /* the entry's argument names, then its outputs */
};

enum : uint32_t {
    PIECE_MAX = MEM_CHUNK_ALLOC_MAX - (uint32_t)sizeof(struct host_piece),
    RUN_CELLS = (MEM_CHUNK_ALLOC_MAX - (uint32_t)sizeof(struct cell_run)) / (uint32_t)sizeof(struct host_cell)
};
enum : uint32_t {
    CALL_LANGS = 1u << CN_LANG_OPENCYPHER | 1u << CN_LANG_GQL,
    ALL_LANGS = CALL_LANGS | 1u << CN_LANG_GREMLIN | 1u << CN_LANG_SPARQL | 1u << CN_LANG_GRAPHQL
};

static const struct api_host *host_of(const struct func_entry *entry)
{
    return (const struct api_host *)(const void *)((const uint8_t *)entry->args - offsetof(struct api_host, cols));
}

/* The chunk holds the record itself, so it is copied out before it is given back. */
static void host_free(struct api_host *host)
{
    mem_chunk chunk = host->chunk;
    mem_chunk_deinit(&chunk);
}

void api_hosts_open(struct api_engine *engine)
{
    os_mutex_init(&engine->hosts.lock, OS_RANK_COMMIT_QUEUE);
}

void api_hosts_close(struct api_engine *engine)
{
    for (struct api_host *host = engine->hosts.first; host != nullptr;) {
        struct api_host *next = host->next;
        host_free(host);
        host = next;
    }
    engine->hosts.first = nullptr;
    os_mutex_deinit(&engine->hosts.lock);
}

/* Where cells and texts are allocated: a chunk on an account whose grant grows as far as the runtime allows. */
struct room {
    mem_chunk *chunk;
    mem_runtime *mem;
    mem_account account;
};

static cn_status room_alloc(const struct room *room, uint32_t size, void **out)
{
    cn_status status = mem_chunk_alloc(room->chunk, size == 0 ? 1 : size, 8, out);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(room->mem, room->account, 1))
        status = mem_chunk_alloc(room->chunk, size == 0 ? 1 : size, 8, out);
    return status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status;
}

/* size bytes of the registration's chunk, on the database's account. */
static cn_status host_alloc(struct api_host *host, uint32_t size, void **out)
{
    const struct room room = {&host->chunk, host->engine->mem, host->engine->account};
    return room_alloc(&room, size, out);
}

/* Cells */

struct piece_sink {
    struct val_sink base;
    struct room room;
    struct host_cell *cell;
    struct host_piece **tail;
};

static cn_status piece_put(struct piece_sink *sink, const uint8_t *bytes, uint64_t n)
{
    while (n > 0) {
        const uint32_t part = n < PIECE_MAX ? (uint32_t)n : PIECE_MAX;
        void *object = nullptr;
        CN_TRY(room_alloc(&sink->room, (uint32_t)sizeof(struct host_piece) + part, &object));
        struct host_piece *piece = object;
        *piece = (struct host_piece){.len = part};
        memcpy(piece->bytes, bytes, part);
        *sink->tail = piece;
        sink->tail = &piece->next;
        sink->cell->len += part;
        bytes += part;
        n -= part;
    }
    return CN_OK;
}

static cn_status piece_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    return piece_put((struct piece_sink *)sink, bytes, n);
}

static bool type_fits(uint32_t types, uint8_t tag)
{
    return (types & 1u << tag) != 0 || (tag == FMT_TAG_UNBOUND && (types & 1u << FMT_TAG_NULL) != 0);
}

/* A node or relationship as a batch lends it, the relationship's type in the union's last 8 bytes, so a host can yield
 * an element it read. */
static cn_status element_encode(const cn_value *value, struct val_sink *sink)
{
    val_ref element = {.tag = value->type == CN_TYPE_NODE ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP};
    uint8_t *raw = element.u.raw;
    if (value->type == CN_TYPE_NODE) {
        memcpy(raw, &value->u.node.graph, 8);
        memcpy(raw + 8, &value->u.node.id, 8);
    } else {
        memcpy(raw, &value->u.relationship.graph, 8);
        memcpy(raw + 8, &value->u.relationship.start, 8);
        memcpy(raw + 16, value->u.raw + 32, 8);
        memcpy(raw + 24, &value->u.relationship.end, 8);
        memcpy(raw + 32, &value->u.relationship.id, 8);
    }
    return val_encode(&element, sink);
}

/* A cell copied from the host's value into room, checked against its column's types. */
static cn_status cell_copy(const struct room *room, const cn_value *value, uint32_t types, struct host_cell *cell,
                           struct base_error *error)
{
    *cell = (struct host_cell){.tag = FMT_TAG_LOB_REF};
    struct piece_sink sink = {.base.write = piece_write, .room = *room, .cell = cell, .tail = &cell->first};
    uint8_t tag = FMT_TAG_NULL;
    cn_status status = CN_OK;
    if (value->flags != 0) {
        status = CN_ERR_ARGUMENT;
    } else if (value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES ||
               (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_IRI)) {
        const bool iri = value->type == CN_TYPE_RDF_TERM;
        const uint8_t *bytes = iri ? (const uint8_t *)value->u.term.lexical : value->u.bytes.ptr;
        const uint64_t len = iri ? value->u.term.lexical_len : value->u.bytes.len;
        tag = iri ? FMT_TAG_IRI : value->type == CN_TYPE_STRING ? FMT_TAG_STRING : FMT_TAG_BYTES;
        cell->tag = tag;
        status = bytes == nullptr && len != 0 ? CN_ERR_ARGUMENT : piece_put(&sink, bytes, len);
    } else if (value->type == CN_TYPE_PROPERTY) {
        const cn_slice body = {value->u.bytes.ptr, value->u.bytes.len};
        tag = FMT_TAG_PROPERTY;
        if (body.ptr == nullptr || body.len > FMT_INLINE_VALUE_MAX)
            status = CN_ERR_ARGUMENT;
        else
            status = val_encode(&(val_ref){.tag = tag, .u.s = body}, &sink.base);
    } else {
        status = value->type == CN_TYPE_NODE || value->type == CN_TYPE_RELATIONSHIP
                     ? element_encode(value, &sink.base)
                     : api_value_encode(value, &sink.base);
        tag = cell->first != nullptr ? cell->first->bytes[0] : FMT_TAG_NULL;
    }
    if (status == CN_OK && !type_fits(types, tag)) status = CN_ERR_TYPE;
    if (status == CN_ERR_ARGUMENT || status == CN_ERR_TYPE || status == CN_ERR_UNSUPPORTED)
        return base_error_set(error, status, 0,
                              status == CN_ERR_TYPE ? "a cell's type is not its column's type in the signature"
                                                    : "a cell holds a value a bind does not take");
    return status;
}

/* The cell as a value: in place when its encoding fits inline, else a temp large value the caller drops. */
static cn_status cell_value(struct exec_ctx *ctx, const struct host_cell *cell, val_ref *out)
{
    if (cell->tag == FMT_TAG_LOB_REF) {
        base_cursor cur = {cell->first->bytes, cell->first->bytes + cell->first->len};
        return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
    }
    uint64_t encoded = 1 + cell->len;
    for (uint64_t rest = cell->len; rest >= 0x80; rest >>= 7) encoded++;
    if (encoded <= FMT_INLINE_VALUE_MAX) {
        *out = (val_ref){.tag = cell->tag, .u.s = {cell->first == nullptr ? nullptr : cell->first->bytes, cell->len}};
        return CN_OK;
    }
    struct val_builder builder;
    cn_status status = val_builder_init(&builder, &ctx->run, cell->tag);
    for (const struct host_piece *piece = cell->first; piece != nullptr && status == CN_OK; piece = piece->next)
        status = val_builder_append(&builder, (cn_slice){piece->bytes, piece->len});
    if (status == CN_OK) status = val_builder_finish(&builder, out);
    val_builder_close(&builder);
    return status;
}

static void cell_drop(struct exec_ctx *ctx, const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF) lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)value->u.raw);
}

/* Table procedures */

/* A row matches when each argument the call gives equals its input cell; null matches null. */
static const struct host_cell *cell_next(struct cell_pos *pos)
{
    if (pos->off == pos->run->n) *pos = (struct cell_pos){pos->run->next, 0};
    return &pos->run->cells[pos->off++];
}

static cn_status row_matches(struct exec_ctx *ctx, struct cell_pos pos, const val_ref *args, uint32_t n, bool *match)
{
    *match = true;
    for (uint32_t i = 0; i < n && *match; i++) {
        val_ref cell;
        CN_TRY(cell_value(ctx, cell_next(&pos), &cell));
        int8_t tri = 0;
        cn_status status = CN_OK;
        if (fn_is_null(&cell) || fn_is_null(&args[i]))
            *match = fn_is_null(&cell) && fn_is_null(&args[i]);
        else
            status = val_equal(&cell, &args[i], VAL_CMP_CYPHER, ctx->vals, &tri);
        if (status == CN_OK && !fn_is_null(&cell) && !fn_is_null(&args[i])) *match = tri == 1;
        cell_drop(ctx, &cell);
        CN_TRY(status);
    }
    return CN_OK;
}

static const struct host_cell *pos_next(void *it)
{
    return cell_next(it);
}

static const struct host_cell *array_next(void *it)
{
    const struct host_cell **at = it;
    return (*at)++;
}

/* The n cells next gives, as one output row. A large cell is a temp large value the statement counts while the row is
 * copied. */
static cn_status row_emit(struct exec_ctx *ctx, struct exec_proc_sink *sink, const struct host_cell *(*next)(void *),
                          void *it, uint32_t n, val_ref *values)
{
    uint32_t built = 0;
    cn_status status = CN_OK;
    for (; built < n && status == CN_OK; built++) {
        status = cell_value(ctx, next(it), &values[built]);
        if (status == CN_OK && values[built].tag == FMT_TAG_LOB_REF) {
            status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)values[built].u.raw);
            if (status != CN_OK) cell_drop(ctx, &values[built]);
        }
    }
    if (status != CN_OK) built--;
    if (status == CN_OK) status = sink->row(sink, values, n);
    for (uint32_t i = 0; i < built; i++)
        if (values[i].tag == FMT_TAG_LOB_REF)
            exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)values[i].u.raw);
    return status;
}

/* The procedure's place: the next row to look at and its first cell, so a row the sink did not take is offered
 * again; the output values after it, or in a slab when they pass the state. */
struct walk {
    uint64_t row;
    struct cell_pos pos;
    mem_slab slab;
};
enum : uint32_t { STATE_VALUES = (EXEC_PROC_STATE_BYTES - (uint32_t)sizeof(struct walk)) / (uint32_t)sizeof(val_ref) };

static void walk_cleanup(struct exec_ctx *ctx, uint8_t *state)
{
    struct walk *walk = (struct walk *)(void *)state;
    if (walk->slab.ptr != nullptr) mem_slab_put(ctx->run.runtime, ctx->run.account, walk->slab);
    walk->slab = (mem_slab){0};
}

static cn_status host_procedure(struct exec_ctx *ctx, const val_ref *args, uint32_t n, struct exec_proc_sink *sink)
{
    const struct api_host *host = host_of(ctx->entry);
    struct walk *walk = (struct walk *)(void *)sink->state;
    if (walk->pos.run == nullptr) {
        walk->pos = (struct cell_pos){host->cells, 0};
        if (host->outputs > STATE_VALUES) {
            CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &walk->slab));
            sink->cleanup = walk_cleanup;
        }
    }
    val_ref *values = walk->slab.ptr != nullptr ? walk->slab.ptr : (val_ref *)(void *)(walk + 1);
    for (; walk->row < host->rows; walk->row++) {
        bool match = false;
        CN_TRY(row_matches(ctx, walk->pos, args, n, &match));
        if (match) {
            struct cell_pos outputs = walk->pos;
            for (uint32_t i = 0; i < host->inputs; i++) (void)cell_next(&outputs);
            CN_TRY(row_emit(ctx, sink, pos_next, &outputs, host->outputs, values));
        }
        for (uint32_t i = 0; i < host->inputs + host->outputs; i++) (void)cell_next(&walk->pos);
    }
    walk_cleanup(ctx, sink->state);
    return CN_OK;
}

/* Scalar functions */

struct cn_fn_ctx {
    struct exec_ctx *exec;
    const struct api_host *host;
    const val_ref *args;
    uint32_t n;
    bool appending;    /* cn_fn_result_append opened out */
    struct api_writer *writer; /* cn_fn_result_writer's, until the call ends */
    cn_status failed;  /* cn_fn_error's code, 0 when none */
    struct fn_out out; /* the appended result */
    struct exec_proc_sink *sink; /* a table function's rows go here */
    const struct room *rows;     /* and are copied into this room first */
    cn_status stopped;           /* the sink's answer that ended the batch: CN_PENDING when full */
    bool no_result;              /* an aggregate's step or merge, which gives no value */
    struct api_value_ctx vc;     /* what the argument readers read through */
    char message[BASE_ERROR_MESSAGE_BYTES];
};

/* The host's callback runs between these, so cn_fn_arg_reader can open readers that end with it. */
static void call_begin(struct cn_fn_ctx *fn)
{
    api_fn_readers_begin(&fn->vc, fn->exec->param_ctx, fn->exec->txn);
}

/* Bytes of the running evaluation's area, as a val_sink of known room. */
struct area_sink {
    struct val_sink base;
    uint8_t *dst;
    uint64_t len, cap;
};

static cn_status area_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct area_sink *out = (struct area_sink *)(void *)sink;
    if (n > out->cap - out->len) return CN_ERR_INTERNAL;
    memcpy(out->dst + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* n bytes for an argument's text: the evaluation's area in a scalar call, which has no room, else room's chunk. */
static cn_status text_bytes(struct exec_ctx *ctx, const struct room *room, uint32_t n, uint8_t **out)
{
    if (room == nullptr) return exec_func_bytes(ctx, n, out);
    if (n > MEM_CHUNK_ALLOC_MAX) return CN_ERR_TYPE_UNREPRESENTABLE;
    return room_alloc(room, n, (void **)out);
}

/* A dictionary term read into the area: its tag, the LEB128 length, then the bytes, kept once the length is known. */
struct term_sink {
    struct val_sink base;
    struct exec_ctx *ctx;
    const struct room *room;
    uint8_t *dst;
    uint64_t seen, len, got;
    uint32_t shift;
    bool sized;
};

static cn_status term_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct term_sink *out = (struct term_sink *)(void *)sink;
    for (uint32_t i = 0; i < n;) {
        if (out->seen++ == 0) {
            if (bytes[i++] != FMT_TAG_IRI) return CN_ERR_CORRUPT_PAGE;
        } else if (!out->sized) {
            if (out->shift > 63) return CN_ERR_CORRUPT_PAGE;
            out->len |= (uint64_t)(bytes[i] & 0x7F) << out->shift;
            out->shift += 7;
            out->sized = (bytes[i++] & 0x80) == 0;
            if (out->sized && out->len > UINT16_MAX) return CN_ERR_TYPE_UNREPRESENTABLE;
            if (out->sized) CN_TRY(text_bytes(out->ctx, out->room, (uint32_t)(out->len == 0 ? 1 : out->len), &out->dst));
        } else {
            const uint32_t part = (uint32_t)(n - i < out->len - out->got ? n - i : out->len - out->got);
            if (part == 0) return CN_ERR_CORRUPT_PAGE;
            memcpy(out->dst + out->got, bytes + i, part);
            out->got += part;
            i += part;
        }
    }
    return CN_OK;
}

/* An argument as the host sees it: what a batch cell lends, the texts in the area text_bytes gives. */
static cn_status arg_value(struct exec_ctx *ctx, const struct room *room, const val_ref *value, cn_value *out)
{
    api_value_from_val(value, out);
    if (value->tag == FMT_TAG_DECIMAL) {
        struct area_sink sink = {.base.write = area_write, .cap = value->u.s.len / 4 * 9 + 9};
        bool negative = false;
        CN_TRY(text_bytes(ctx, room, (uint32_t)sink.cap, &sink.dst));
        CN_TRY(val_dec_digits(value, &negative, &out->u.decimal.scale, &sink.base));
        out->u.decimal.negative = negative;
        out->u.decimal.digits = (const char *)sink.dst;
        out->u.decimal.digits_len = sink.len;
    } else if (value->tag == FMT_TAG_BLANK_NODE) {
        uint64_t id = 0;
        memcpy(&id, value->u.raw, sizeof id);
        uint8_t text[21];
        uint32_t n = 0;
        for (uint64_t rest = id; n == 0 || rest != 0; rest /= 10) text[sizeof text - ++n] = (uint8_t)('0' + rest % 10);
        text[sizeof text - ++n] = 'b';
        uint8_t *label = nullptr;
        CN_TRY(text_bytes(ctx, room, n, &label));
        memcpy(label, text + sizeof text - n, n);
        out->u.term.lexical = label;
        out->u.term.lexical_len = n;
    } else if (value->tag == FMT_TAG_RDF_LITERAL) {
        // The body: the lexical form and the language as string bodies around the datatype id, then the direction.
        base_cursor body = {value->u.s.ptr, value->u.s.ptr + value->u.s.len};
        uint64_t lexical_len = 0, lang_len = 0, datatype = 0;
        const uint8_t *lexical = nullptr, *lang = nullptr;
        if (!base_rd_leb128(&body, &lexical_len) || !base_rd_bytes(&body, lexical_len, &lexical) ||
            !base_rd_u64le(&body, &datatype) || !base_rd_leb128(&body, &lang_len) ||
            !base_rd_bytes(&body, lang_len, &lang) || !base_rd_u8(&body, &out->u.term.direction) ||
            lang_len > UINT16_MAX)
            return CN_ERR_CORRUPT_PAGE;
        struct term_sink sink = {.base.write = term_write, .ctx = ctx, .room = room};
        CN_TRY(store_term_get(ctx->txn, 0, datatype, &sink.base));
        if (!sink.sized || sink.got != sink.len) return CN_ERR_CORRUPT_PAGE;
        out->u.term.kind = CN_RDF_LITERAL;
        out->u.term.lexical = lexical;
        out->u.term.lexical_len = (uint32_t)lexical_len;
        out->u.term.lang = lang_len == 0 ? nullptr : lang;
        out->u.term.lang_len = (uint16_t)lang_len;
        out->u.term.datatype = sink.dst;
        out->u.term.datatype_len = (uint16_t)sink.len;
    }
    return CN_OK;
}

/* The host's result as a value: text of any length through fn_out, an RDF literal through the dictionary, any other
 * scalar through its encoding. */
static cn_status result_value(struct exec_ctx *ctx, const cn_value *value, val_ref *out)
{
    if (value->flags != 0) return CN_ERR_ARGUMENT;
    if (value->type == CN_TYPE_STRING || value->type == CN_TYPE_BYTES ||
        (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_IRI)) {
        const bool iri = value->type == CN_TYPE_RDF_TERM;
        const uint8_t *bytes = iri ? (const uint8_t *)value->u.term.lexical : value->u.bytes.ptr;
        const uint64_t len = iri ? value->u.term.lexical_len : value->u.bytes.len;
        if (bytes == nullptr && len != 0) return CN_ERR_ARGUMENT;
        struct fn_out text;
        fn_out_init(&text, ctx, iri ? FMT_TAG_IRI : value->type == CN_TYPE_STRING ? FMT_TAG_STRING : FMT_TAG_BYTES);
        cn_status status = fn_out_add(&text, bytes, len);
        if (status == CN_OK) return fn_out_end(&text, out);
        fn_out_close(&text);
        return status;
    }
    if (value->type == CN_TYPE_RDF_TERM && value->u.term.kind == CN_RDF_LITERAL) {
        if (value->u.term.direction != CN_RDF_DIR_NONE) return CN_ERR_UNSUPPORTED;
        const val_ref type = {.tag = FMT_TAG_IRI, .u.s = {value->u.term.datatype, value->u.term.datatype_len}};
        return fn_literal_out(ctx, &type, value->u.term.lexical, value->u.term.lexical_len, value->u.term.lang,
                              value->u.term.lang_len, out);
    }
    struct fn_enc_sink enc = {{fn_enc_write}, 0, {0}};
    CN_TRY(api_value_encode(value, &enc.base));
    uint8_t *bytes = nullptr;
    CN_TRY(exec_func_bytes(ctx, enc.len, &bytes));
    memcpy(bytes, enc.bytes, enc.len);
    base_cursor cur = {bytes, bytes + enc.len};
    return val_decode(&cur, out) ? CN_OK : CN_ERR_INTERNAL;
}

static bool result_fits(uint32_t types, const val_ref *value)
{
    const uint8_t tag = value->tag == FMT_TAG_LOB_REF ? ((const lob_loc *)(const void *)value->u.raw)->lob.inner_tag
                                                       : value->tag;
    return types == 0 || type_fits(types, tag);
}

/* The statement's error for a failed call: the host's message when it gave one through cn_fn_error. */
static cn_status call_error(struct exec_ctx *ctx, const struct cn_fn_ctx *fn, cn_status status, const char *message)
{
    // A status that is no error is a misuse of the contract: the call must return CN_OK or an error.
    if (status < CN_ERR_LOCKED) status = CN_ERR_MISUSE;
    (void)exec_error(ctx, status, EXEC_DETAIL_HOST_FUNCTION, nullptr, 0);
    const char *text = fn != nullptr && fn->failed == status ? fn->message : message;
    if (text != nullptr) {
        size_t n = strlen(text);
        if (n >= sizeof ctx->run.error->message) n = sizeof ctx->run.error->message - 1;
        while (n > 0 && ((uint8_t)text[n] & 0xC0) == 0x80) n--;
        memcpy(ctx->run.error->message, text, n);
        ctx->run.error->message[n] = 0;
    }
    return status;
}

/* The value the result writer staged: its encoding copied into the area, or its temp large value, counted. */
static cn_status writer_result(struct exec_ctx *ctx, struct api_writer *writer, val_ref *out)
{
    const uint8_t *staged = nullptr;
    uint32_t len = 0;
    CN_TRY(api_fn_writer_take(writer, ctx->param_ctx, &staged, &len));
    uint8_t *bytes = nullptr;
    cn_status status = exec_func_bytes(ctx, len, &bytes);
    if (status == CN_OK) {
        memcpy(bytes, staged, len);
        base_cursor cur = {bytes, bytes + len};
        status = api_writer_decode(&ctx->run, &cur, out);
    }
    if (status == CN_OK && out->tag == FMT_TAG_LOB_REF)
        status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)out->u.raw);
    if (status != CN_OK && len > 0 && staged[0] == FMT_TAG_LOB_REF) {
        // The large value was handed over: it is dropped here when it could not be counted.
        val_ref lost;
        base_cursor cur = {staged, staged + len};
        if (api_writer_decode(&ctx->run, &cur, &lost) == CN_OK)
            lob_drop_temp(&ctx->run, (const lob_loc *)(const void *)lost.u.raw);
    }
    return status;
}

/* The arguments as the host sees them, in the running evaluation's area. */
static cn_status call_values(struct exec_ctx *ctx, const val_ref *args, uint32_t n, cn_value **out)
{
    *out = nullptr;
    if (n == 0) return CN_OK;
    // The area gives bytes at any address: the values start at the next multiple of 8.
    uint8_t *area = nullptr;
    CN_TRY(exec_func_bytes(ctx, n * (uint32_t)sizeof(cn_value) + 7, &area));
    cn_value *values = (cn_value *)(void *)(area + (-(uintptr_t)area & 7));
    for (uint32_t i = 0; i < n; i++) CN_TRY(arg_value(ctx, nullptr, &args[i], &values[i]));
    *out = values;
    return CN_OK;
}

/* The value a scalar call or an aggregate's finalize gave, by whichever of its three ways, once it returned status. */
static cn_status call_result(struct exec_ctx *ctx, struct cn_fn_ctx *fn, cn_status status, const cn_value *result,
                             val_ref *out)
{
    if (fn->writer != nullptr) {
        api_fn_writer_leave();
        const bool returned = status == CN_OK;
        if (returned) status = writer_result(ctx, fn->writer, out);
        api_fn_writer_close(fn->writer);
        if (returned && status == CN_ERR_MISUSE)
            return call_error(ctx, nullptr, status, "the result writer was not finished");
    } else if (status == CN_OK && fn->appending) {
        status = fn_out_end(&fn->out, out);
        fn->appending = false;
    } else if (status == CN_OK) {
        // Text is stored and returned as it is: a string that is not UTF-8 would fail later, far from its cause.
        if (result->type == CN_TYPE_STRING && result->u.bytes.ptr != nullptr &&
            base_utf8_check(result->u.bytes.ptr, result->u.bytes.len) != result->u.bytes.len)
            return call_error(ctx, nullptr, CN_ERR_ARGUMENT, "the function returned a string that is not UTF-8");
        status = result_value(ctx, result, out);
        if (status != CN_OK && status != CN_WAIT)
            return call_error(ctx, nullptr, status, "the function returned a value the engine does not take");
    }
    if (fn->appending) fn_out_close(&fn->out);
    if (status == CN_OK && !result_fits(ctx->entry->result_types, out)) {
        if (out->tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)out->u.raw);
        return call_error(ctx, nullptr, CN_ERR_TYPE, "the function returned a type its signature does not declare");
    }
    return status == CN_OK || status == CN_WAIT ? status : call_error(ctx, fn, status, nullptr);
}

static cn_status host_function(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out)
{
    const struct api_host *host = host_of(ctx->entry);
    cn_value *values = nullptr;
    CN_TRY(call_values(ctx, args, n, &values));
    struct cn_fn_ctx fn = {.exec = ctx, .host = host, .args = args, .n = n};
    cn_value result = {.type = CN_TYPE_NULL};
    call_begin(&fn);
    cn_status status = host->function.call(&fn, values, n, &result);
    api_fn_readers_end();
    return call_result(ctx, &fn, status, &result, out);
}

/* Aggregates. Their callbacks run outside any expression, so each runs in an evaluation of its own, whose area holds
 * the arguments' texts and the result until the operator copies it. */

struct agg_call {
    struct cn_fn_ctx fn;
    uint8_t *state;
    val_ref *out;
};

static void agg_init(struct exec_ctx *ctx, uint8_t *state)
{
    const struct api_host *host = host_of(ctx->entry);
    memset(state, 0, host->aggregate.state_size);
    if (host->aggregate.init != nullptr) host->aggregate.init(state);
}

static cn_status step_run(struct exec_ctx *ctx, void *arg)
{
    struct agg_call *call = arg;
    cn_value *values = nullptr;
    CN_TRY(call_values(ctx, call->fn.args, call->fn.n, &values));
    call_begin(&call->fn);
    const cn_status status = call->fn.host->aggregate.step(&call->fn, call->state, values, call->fn.n);
    api_fn_readers_end();
    return status == CN_OK ? CN_OK : call_error(ctx, &call->fn, status, nullptr);
}

static cn_status agg_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t n)
{
    struct agg_call call = {
        .fn = {.exec = ctx, .host = host_of(ctx->entry), .args = args, .n = n, .no_result = true}, .state = state};
    return exec_scratch_run(ctx, step_run, &call);
}

static cn_status agg_merge(struct exec_ctx *ctx, uint8_t *state, const uint8_t *other)
{
    struct cn_fn_ctx fn = {.exec = ctx, .host = host_of(ctx->entry), .no_result = true};
    const cn_status status = fn.host->aggregate.merge(&fn, state, other);
    return status == CN_OK ? CN_OK : call_error(ctx, &fn, status, nullptr);
}

static cn_status final_run(struct exec_ctx *ctx, void *arg)
{
    struct agg_call *call = arg;
    cn_value result = {.type = CN_TYPE_NULL};
    call_begin(&call->fn);
    const cn_status status = call->fn.host->aggregate.finalize(&call->fn, call->state, &result);
    api_fn_readers_end();
    return call_result(ctx, &call->fn, status, &result, call->out);
}

static cn_status agg_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct agg_call call = {.fn = {.exec = ctx, .host = host_of(ctx->entry)}, .state = (uint8_t *)state, .out = out};
    return exec_scratch_run(ctx, final_run, &call);
}

/* An empty group finalizes a state just initialized, in the area. */
static cn_status empty_run(struct exec_ctx *ctx, void *arg)
{
    struct agg_call *call = arg;
    uint8_t *area = nullptr;
    CN_TRY(exec_func_bytes(ctx, call->fn.host->aggregate.state_size + 7, &area));
    call->state = area + (-(uintptr_t)area & 7);
    agg_init(ctx, call->state);
    return final_run(ctx, call);
}

static cn_status agg_empty(struct exec_ctx *ctx, val_ref *out)
{
    struct agg_call call = {.fn = {.exec = ctx, .host = host_of(ctx->entry)}, .out = out};
    return exec_scratch_run(ctx, empty_run, &call);
}

/* A collecting aggregate's state is its group's list: each item is the argument, or the list of the arguments when
 * the signature takes other than one; nulls are kept. finalize reads the list as argument 0. */
static void group_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct fn_out));
}

static cn_status row_run(struct exec_ctx *ctx, void *arg)
{
    struct agg_call *call = arg;
    struct fn_out row;
    fn_out_init(&row, ctx, FMT_TAG_LIST);
    cn_status status = CN_OK;
    for (uint32_t i = 0; i < call->fn.n && status == CN_OK; i++) status = fn_out_item(&row, &call->fn.args[i]);
    if (status != CN_OK) {
        fn_out_close(&row);
        return status;
    }
    val_ref value;
    CN_TRY(fn_out_end(&row, &value));
    status = fn_out_item((struct fn_out *)(void *)call->state, &value);
    if (value.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw);
    return status;
}

static cn_status group_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t n)
{
    struct fn_out *list = (struct fn_out *)(void *)state;
    if (list->ctx == nullptr) fn_out_init(list, ctx, FMT_TAG_LIST);
    if (ctx->entry->argc_max == 1 && n == 1) return fn_out_item(list, &args[0]);
    struct agg_call call = {.fn = {.args = args, .n = n}, .state = state};
    return exec_scratch_run(ctx, row_run, &call);
}

/* finalize over group, a list the caller owns. */
static cn_status group_final(struct exec_ctx *ctx, const val_ref *group, val_ref *out)
{
    struct agg_call call = {.fn = {.exec = ctx, .host = host_of(ctx->entry), .args = group, .n = 1}, .out = out};
    return exec_scratch_run(ctx, final_run, &call);
}

static cn_status group_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct fn_out *list = (struct fn_out *)(void *)(uint8_t *)state;
    if (list->ctx == nullptr) fn_out_init(list, ctx, FMT_TAG_LIST);
    val_ref group;
    CN_TRY(fn_out_keep(list, &group));
    const cn_status status = group_final(ctx, &group, out);
    if (group.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)group.u.raw);
    return status;
}

static void group_close(struct exec_ctx *, uint8_t *state)
{
    struct fn_out *list = (struct fn_out *)(void *)state;
    if (list->ctx != nullptr) fn_out_close(list);
}

static cn_status group_empty(struct exec_ctx *ctx, val_ref *out)
{
    static const uint8_t no_items[2] = {0, 0};
    const val_ref group = {.tag = FMT_TAG_LIST, .u.s = {no_items, sizeof no_items}};
    return group_final(ctx, &group, out);
}

static const struct exec_agg_vtab group_vt = {.state_bytes = sizeof(struct fn_out),
                                              .init = group_init,
                                              .step = group_step,
                                              .finalize = group_finalize,
                                              .empty = group_empty,
                                              .close = group_close};

/* Table functions */

/* A table function's call for one input row: its state, then a chunk the current output row is copied into. */
struct table_call {
    const struct api_host *host;
    mem_slab state;
    mem_chunk rows;
    bool rows_ready, opened;
};

/* Closes the host's state and frees the call; also the operator's cleanup when the statement stops before done. */
static void table_end(struct exec_ctx *ctx, uint8_t *state)
{
    struct table_call *call = (struct table_call *)(void *)state;
    if (call->opened && call->host->table.close != nullptr) call->host->table.close(call->state.ptr);
    if (call->rows_ready) mem_chunk_deinit(&call->rows);
    if (call->state.ptr != nullptr) mem_slab_put(ctx->run.runtime, ctx->run.account, call->state);
    *call = (struct table_call){0};
}

static cn_status host_table(struct exec_ctx *ctx, const val_ref *args, uint32_t n, struct exec_proc_sink *sink)
{
    const struct api_host *host = host_of(ctx->entry);
    struct table_call *call = (struct table_call *)(void *)sink->state;
    const struct room room = {&call->rows, ctx->run.runtime, ctx->run.account};
    struct cn_fn_ctx fn = {.exec = ctx, .host = host, .args = args, .n = n, .sink = sink, .rows = &room};
    cn_status status = CN_OK;
    if (call->host == nullptr) {
        call->host = host;
        sink->cleanup = table_end;
        CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &call->state));
        memset(call->state.ptr, 0, host->table.state_size);
        status = mem_chunk_init(ctx->run.runtime, ctx->run.account, &call->rows);
        while (status == CN_ERR_NO_GRANT && mem_grant_grow(ctx->run.runtime, ctx->run.account, 1))
            status = mem_chunk_init(ctx->run.runtime, ctx->run.account, &call->rows);
        CN_TRY(status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status);
        call->rows_ready = true;
        cn_value *values = nullptr;
        if (n > 0) CN_TRY(room_alloc(&room, n * (uint32_t)sizeof(cn_value), (void **)&values));
        for (uint32_t i = 0; i < n; i++) CN_TRY(arg_value(ctx, &room, &args[i], &values[i]));
        call_begin(&fn);
        status = host->table.open(&fn, call->state.ptr, values, n);
        api_fn_readers_end();
        mem_chunk_reset(&call->rows);
        if (status != CN_OK) return call_error(ctx, &fn, status, nullptr);
        call->opened = true;
    }
    for (;;) {
        uint32_t done = 0;
        call_begin(&fn);
        status = host->table.next(&fn, call->state.ptr, &done);
        api_fn_readers_end();
        if (fn.stopped != CN_OK) return fn.stopped;
        if (status != CN_OK) return call_error(ctx, &fn, status, nullptr);
        if (done != 0) break;
    }
    table_end(ctx, sink->state);
    return CN_OK;
}

cn_status cn_fn_row(cn_fn_ctx *fn, const cn_value *cells, uint32_t n)
{
    if (fn == nullptr || (cells == nullptr && n != 0)) return CN_ERR_ARGUMENT;
    if (fn->sink == nullptr) return CN_ERR_MISUSE;
    if (fn->stopped != CN_OK) return CN_EOF;
    if (n != fn->host->outputs) return CN_ERR_ARGUMENT;
    mem_chunk_reset(fn->rows->chunk);
    struct host_cell *row = nullptr;
    val_ref *values = nullptr;
    CN_TRY(room_alloc(fn->rows, n * (uint32_t)sizeof *row, (void **)&row));
    CN_TRY(room_alloc(fn->rows, n * (uint32_t)sizeof *values, (void **)&values));
    struct base_error error = {0};
    for (uint32_t i = 0; i < n; i++)
        CN_TRY(cell_copy(fn->rows, &cells[i], fn->exec->entry->outputs[i].types, &row[i], &error));
    const struct host_cell *at = row;
    cn_status status = row_emit(fn->exec, fn->sink, array_next, &at, n, values);
    if (status == CN_OK) return CN_OK;
    // The row was not taken: a full batch was emitted, or the statement failed. The host returns and offers it again.
    fn->stopped = status;
    return CN_EOF;
}

void *cn_fn_user(cn_fn_ctx *fn)
{
    return fn == nullptr ? nullptr : fn->host->user;
}

cn_status cn_fn_arg_read(cn_fn_ctx *fn, uint32_t arg, uint64_t offset, void *buf, uint32_t cap, uint32_t *n)
{
    if (n != nullptr) *n = 0;
    if (fn == nullptr || n == nullptr || (buf == nullptr && cap != 0) || arg >= fn->n) return CN_ERR_ARGUMENT;
    struct fn_text text;
    if (fn_text_open(&text, fn->exec, &fn->args[arg]) != CN_OK) return CN_ERR_TYPE;
    if (offset > text.len) return CN_ERR_ARGUMENT;
    const uint32_t take = text.len - offset < cap ? (uint32_t)(text.len - offset) : cap;
    if (take > 0) CN_TRY(fn_text_at(&text, offset, buf, take));
    *n = take;
    return CN_OK;
}

cn_status cn_fn_arg_reader(cn_fn_ctx *fn, uint32_t arg, cn_value_reader *out)
{
    if (out != nullptr) out->v = 0;
    if (fn == nullptr || out == nullptr || arg >= fn->n) return CN_ERR_ARGUMENT;
    return api_fn_reader_open(arg, &fn->args[arg], out);
}

cn_status cn_fn_result_append(cn_fn_ctx *fn, const void *bytes, uint32_t n)
{
    if (fn == nullptr || (bytes == nullptr && n != 0)) return CN_ERR_ARGUMENT;
    if (fn->writer != nullptr || fn->sink != nullptr || fn->no_result) return CN_ERR_MISUSE;
    if (!fn->appending) {
        const uint32_t types = fn->exec->entry->result_types;
        const uint8_t tag = (types & 1u << FMT_TAG_STRING) != 0  ? FMT_TAG_STRING
                            : (types & 1u << FMT_TAG_BYTES) != 0 ? FMT_TAG_BYTES
                                                                 : 0;
        if (tag == 0) return CN_ERR_TYPE;
        fn_out_init(&fn->out, fn->exec, tag);
        fn->appending = true;
    }
    return fn_out_add(&fn->out, bytes, n);
}

cn_status cn_fn_result_writer(cn_fn_ctx *fn, cn_value_writer *out)
{
    if (out != nullptr) out->v = 0;
    if (fn == nullptr || out == nullptr) return CN_ERR_ARGUMENT;
    if (fn->appending || fn->sink != nullptr || fn->no_result) return CN_ERR_MISUSE;
    if (fn->writer == nullptr) {
        cn_status status = api_fn_writer_open(&fn->exec->run, &fn->writer);
        if (status != CN_OK) return status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status;
    }
    out->v = API_FN_WRITER;
    return CN_OK;
}

cn_status cn_fn_error(cn_fn_ctx *fn, cn_status code, const char *message, uint64_t len)
{
    if (fn == nullptr || code < CN_ERR_LOCKED || (message == nullptr && len != 0)) return CN_ERR_ARGUMENT;
    const size_t n = len < sizeof fn->message - 1 ? (size_t)len : sizeof fn->message - 1;
    if (n > 0) memcpy(fn->message, message, n);
    fn->message[n] = 0;
    fn->failed = code;
    return code;
}

/* Registration */

/* Every argument and output has one ::, so their count bounds both lists. */
static uint32_t colons(const char *text, uint64_t len)
{
    uint32_t n = 0;
    for (uint64_t i = 0; i + 1 < len; i++)
        if (text[i] == ':' && text[i + 1] == ':') n++;
    return n;
}

/* The host record with its signature parsed into entry; the caller links it or frees its chunk. */
static cn_status host_make(struct api_engine *engine, const char *signature, uint64_t len, struct func_entry *entry,
                           struct api_host **out, struct base_error *error)
{
    *out = nullptr;
    if (signature == nullptr || len == 0)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "the definition has no signature");
    if (len > MEM_CHUNK_ALLOC_MAX)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a signature is at most 65,472 bytes");
    const uint32_t cap = colons(signature, len);
    if (cap > UINT16_MAX) return base_error_set(error, CN_ERR_ARGUMENT, 0, "a signature has too many arguments");
    const uint64_t size = sizeof(struct api_host) + 2 * (uint64_t)cap * sizeof(struct func_column);
    if (size > MEM_CHUNK_ALLOC_MAX)
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "a signature has too many arguments");
    mem_chunk chunk = {0};
    cn_status status = mem_chunk_init(engine->mem, engine->account, &chunk);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(engine->mem, engine->account, 1))
        status = mem_chunk_init(engine->mem, engine->account, &chunk);
    if (status != CN_OK)
        return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                              "no memory for the registration");
    struct api_host probe = {.chunk = chunk, .engine = engine};
    void *object = nullptr;
    status = host_alloc(&probe, (uint32_t)size, &object);
    void *text = nullptr;
    if (status == CN_OK) status = host_alloc(&probe, (uint32_t)len, &text);
    if (status != CN_OK) {
        mem_chunk_deinit(&probe.chunk);
        return base_error_set(error, status, 0, "no memory for the registration");
    }
    struct api_host *host = object;
    *host = probe;
    memcpy(text, signature, len);
    *entry = (struct func_entry){.args = host->cols, .outputs = host->cols + cap, .argc_max = (uint16_t)cap,
                                 .n_outputs = (uint16_t)cap};
    const cn_slice slice = {text, len};
    const struct base_src src = base_src_slice(&slice);
    status = lang_signature_parse(&src, entry, error);
    if (status == CN_OK) status = entry->name_len == 0 ? CN_ERR_SYNTAX : CN_OK;
    if (status != CN_OK) {
        if (error->code == CN_OK) base_error_set(error, status, 0, "the signature cannot be parsed");
        host_free(host);
        return status;
    }
    host->inputs = entry->argc_max;
    host->outputs = entry->n_outputs;
    *out = host;
    return CN_OK;
}

/* Publishes entry under the registration lock; the record stays until close. */
static cn_status host_publish(struct api_engine *engine, struct api_host *host, const struct func_entry *entry,
                              struct base_error *error)
{
    cn_status status = exec_func_register(engine->funcs, entry);
    while (status == CN_ERR_NO_GRANT && mem_grant_grow(engine->mem, engine->account, 1))
        status = exec_func_register(engine->funcs, entry);
    if (status == CN_OK) {
        host->next = engine->hosts.first;
        engine->hosts.first = host;
        return CN_OK;
    }
    host_free(host);
    if (status == CN_ERR_ARGUMENT)
        return base_error_set(error, status, 0, "a function or procedure of this name is registered");
    return base_error_set(error, status == CN_ERR_NO_GRANT ? CN_ERR_MEMORY_LIMIT : status, 0,
                          "no memory for the registration");
}

enum : uint8_t { HOST_FUNCTION, HOST_AGGREGATE, HOST_PROCEDURE, HOST_TABLE };

struct host_args {
    uint8_t kind;
    const char *signature;
    uint64_t signature_len;
    const cn_function_def *function;
    const cn_aggregate_def *aggregate;
    const cn_table_procedure_def *procedure;
    const cn_table_function_def *table;
};

static cn_status procedure_cells(struct api_host *host, const cn_table_procedure_def *def, const struct func_entry *entry,
                                 struct base_error *error)
{
    const uint64_t width = (uint64_t)host->inputs + host->outputs;
    if (def->rows != 0 && (def->cells == nullptr || width == 0))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "rows without cells");
    if (def->rows != 0 && width > UINT64_MAX / def->rows / sizeof(struct host_cell))
        return base_error_set(error, CN_ERR_ARGUMENT, 0, "too many cells");
    const uint64_t n = def->rows * width;
    const struct room room = {&host->chunk, host->engine->mem, host->engine->account};
    host->rows = def->rows;
    struct cell_run **tail = &host->cells;
    for (uint64_t at = 0; at < n;) {
        const uint32_t take = n - at < RUN_CELLS ? (uint32_t)(n - at) : RUN_CELLS;
        void *object = nullptr;
        CN_TRY(host_alloc(host, (uint32_t)(sizeof(struct cell_run) + take * sizeof(struct host_cell)), &object));
        struct cell_run *run = object;
        *run = (struct cell_run){.n = take};
        *tail = run;
        tail = &run->next;
        for (uint32_t i = 0; i < take; i++, at++) {
            const uint64_t col = at % width;
            const uint32_t types = col < host->inputs ? (col < 8 ? entry->arg_types[col] : entry->arg_types[7])
                                                      : entry->outputs[col - host->inputs].types;
            CN_TRY(cell_copy(&room, &def->cells[at], types, &run->cells[i], error));
        }
    }
    return CN_OK;
}

static cn_status host_register(struct api_engine *engine, const struct host_args *args, struct base_error *error)
{
    struct func_entry entry;
    struct api_host *host = nullptr;
    CN_TRY(host_make(engine, args->signature, args->signature_len, &entry, &host, error));
    cn_status status = CN_OK;
    if (args->kind == HOST_PROCEDURE || args->kind == HOST_TABLE) {
        const bool table = args->kind == HOST_TABLE;
        if (entry.result_types != 0 || (table && entry.n_outputs == 0)) {
            host_free(host);
            return base_error_set(error, CN_ERR_ARGUMENT, 0,
                                  table ? "a table function's signature ends in :: (outputs)"
                                        : "a table procedure's signature ends in :: (outputs) or :: VOID");
        }
        if (entry.n_outputs > MEM_SLAB_BYTES / sizeof(val_ref)) {
            host_free(host);
            return base_error_set(error, CN_ERR_UNSUPPORTED, 0, "a table form has at most 1,365 outputs");
        }
        // The executor runs both table forms through ProcedureCall.
        entry.kind = FUNC_PROCEDURE_TABLE;
        entry.langs = CALL_LANGS;
        // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the adapter's pointer
        entry.impl = table ? (const void *)(uintptr_t)host_table : (const void *)(uintptr_t)host_procedure;
        entry.flags = (!table || (args->table->flags & CN_FN_DETERMINISTIC) != 0 ? FUNC_DETERMINISTIC : 0) | FUNC_HOSTED;
        entry.error_rule = FUNC_ERR_ANY;
        if (table) {
            host->table = *args->table;
            host->user = args->table->user;
        } else {
            status = procedure_cells(host, args->procedure, &entry, error);
        }
    } else {
        if (entry.result_types == 0 || entry.n_outputs != 0) {
            host_free(host);
            return base_error_set(error, CN_ERR_ARGUMENT, 0,
                                  "a function's or aggregate's signature ends in :: and one type");
        }
        entry.langs = ALL_LANGS;
        entry.error_rule = FUNC_ERR_ANY;
        if (args->kind == HOST_AGGREGATE) {
            const cn_aggregate_def *def = args->aggregate;
            const bool collecting = (def->flags & CN_AGG_COLLECTING) != 0;
            host->aggregate = *def;
            host->user = def->user;
            host->agg_vt = (struct exec_agg_vtab){.state_bytes = def->state_size,
                                                  .init = agg_init,
                                                  .step = agg_step,
                                                  .merge = agg_merge,
                                                  .finalize = agg_finalize,
                                                  .empty = agg_empty};
            entry.kind = collecting ? FUNC_AGGREGATE_COLLECTING : FUNC_AGGREGATE;
            entry.impl = collecting ? &group_vt : &host->agg_vt;
            entry.flags = (def->flags & CN_FN_DETERMINISTIC) != 0 ? FUNC_DETERMINISTIC : 0;
        } else {
            entry.kind = FUNC_SCALAR;
            // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the function's pointer
            entry.impl = (const void *)(uintptr_t)host_function;
            entry.flags = (args->function->flags & CN_FN_DETERMINISTIC) != 0 ? FUNC_DETERMINISTIC : 0;
            host->function = *args->function;
            host->user = args->function->user;
        }
    }
    if (status != CN_OK) {
        if (error->code == CN_OK) base_error_set(error, status, 0, "no memory for the registration");
        host_free(host);
        return status;
    }
    return host_publish(engine, host, &entry, error);
}

static cn_status register_on(cn_db handle, const struct host_args *args, cn_error *err)
{
    struct base_error error;
    base_error_set(&error, CN_OK, 0, nullptr);
    struct api_runtime *runtime = nullptr;
    cn_status status = api_enter(&runtime);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "no open database runs in this process, or a wrong thread called");
        return api_error_out(err, &error);
    }
    void *object = nullptr;
    status = api_acquire(runtime, handle.v, CN_KIND_DB, &object);
    if (status != CN_OK) {
        base_error_set(&error, status, 0, "the database handle is closed");
    } else {
        struct api_engine *engine = ((struct api_db *)object)->engine;
        os_mutex_lock(&engine->hosts.lock);
        (void)host_register(engine, args, &error);
        os_mutex_unlock(&engine->hosts.lock);
        api_release(runtime, api_slot_of(handle.v));
    }
    api_leave();
    return api_error_out(err, &error);
}

cn_status cn_register_table_procedure(cn_db handle, const cn_table_procedure_def *def, cn_error *err)
{
    if (def == nullptr || def->struct_size < sizeof *def) {
        struct base_error error;
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "def is null or older than this header");
        return api_error_out(err, &error);
    }
    const struct host_args args = {
        .kind = HOST_PROCEDURE, .signature = def->signature, .signature_len = def->signature_len, .procedure = def};
    return register_on(handle, &args, err);
}

cn_status cn_register_table_function(cn_db handle, const cn_table_function_def *def, cn_error *err)
{
    if (def == nullptr || def->struct_size < sizeof *def || def->open == nullptr || def->next == nullptr ||
        (def->flags & ~CN_FN_DETERMINISTIC) != 0 || def->state_size == 0 || def->state_size > EXEC_PROC_STATE_BYTES) {
        struct base_error error;
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "def is null, older than this header, without open or next, "
                                                   "flagged with an unknown bit, or its state is not 1 to 4,096 bytes");
        return api_error_out(err, &error);
    }
    const struct host_args args = {
        .kind = HOST_TABLE, .signature = def->signature, .signature_len = def->signature_len, .table = def};
    return register_on(handle, &args, err);
}

cn_status cn_register_aggregate(cn_db handle, const cn_aggregate_def *def, cn_error *err)
{
    const bool collecting = def != nullptr && (def->flags & CN_AGG_COLLECTING) != 0;
    if (def == nullptr || def->struct_size < sizeof *def || def->finalize == nullptr ||
        (def->flags & ~(CN_FN_DETERMINISTIC | CN_AGG_COLLECTING)) != 0 ||
        (collecting ? def->state_size != 0
                    : def->state_size == 0 || def->state_size > SORT_COMBINE_MAX || def->step == nullptr ||
                          def->merge == nullptr)) {
        struct base_error error;
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "def is null, older than this header, without finalize, flagged "
                                                   "with an unknown bit, or a fixed state without step and merge or "
                                                   "not of 1 to 4,096 bytes, or a collecting one with a state");
        return api_error_out(err, &error);
    }
    const struct host_args args = {
        .kind = HOST_AGGREGATE, .signature = def->signature, .signature_len = def->signature_len, .aggregate = def};
    return register_on(handle, &args, err);
}

cn_status cn_register_function(cn_db handle, const cn_function_def *def, cn_error *err)
{
    if (def == nullptr || def->struct_size < sizeof *def || def->call == nullptr ||
        (def->flags & ~CN_FN_DETERMINISTIC) != 0) {
        struct base_error error;
        base_error_set(&error, CN_ERR_ARGUMENT, 0, "def is null, older than this header, without call, or flagged "
                                                   "with an unknown bit");
        return api_error_out(err, &error);
    }
    const struct host_args args = {
        .kind = HOST_FUNCTION, .signature = def->signature, .signature_len = def->signature_len, .function = def};
    return register_on(handle, &args, err);
}
