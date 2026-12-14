#include "exec_internal.h"

enum : uint32_t { ARGS_MAX = 16, KEY_CATALOG = 11, GRAPH_KEY_MAX = EXEC_KEY_HEAD + 8 };
enum : uint8_t { STEP_START, STEP_CREATED, STEP_NAMED };

struct catalog_state {
    struct store_wstate ws;
    struct store_iter iter;
    struct exec_spool ids;   /* the named graphs of a NAMED or ALL walk, as INTEGER ids in spool order */
    struct exec_cursor walk; /* the walk's next graph to process */
    struct exec_batch *rows; /* one INTEGER column, the walk's ids as they are written and read */
    plan_ref args;
    uint32_t n_args;
    uint32_t pos;
    uint64_t named;
    val_ref vals[ARGS_MAX];
    alignas(8) uint8_t buf[ARGS_MAX * FMT_INLINE_VALUE_MAX];
    uint16_t op;
    uint8_t step;
    uint8_t held;
    uint8_t emitting;
    uint8_t leaf; /* the plan gives the operator no input: it runs once on no row */
    uint8_t fed;
    uint8_t walking;
};
static_assert(sizeof(struct catalog_state) <= MEM_SLAB_BYTES);

struct catalog_priv {
    mem_slab state;
    mem_slab schema; /* index and constraint operations only */
    mem_slab rows;   /* graph operations only: the NAMED or ALL walk's batch */
};

static struct catalog_state *catalog_of(exec_op *oper)
{
    return ((struct catalog_priv *)(void *)oper->priv)->state.ptr;
}

static struct exec_schema *schema_of(exec_op *oper)
{
    return ((struct catalog_priv *)(void *)oper->priv)->schema.ptr;
}

static cn_status unsupported(struct exec_ctx *ctx, uint16_t op)
{
    return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0,
                          op == PLAN_CATALOG_SHOW ? "SHOW returns rows, and 12-plan.md does not define its output columns"
                                                  : "catalog operation is not run by this version");
}

static bool schema_op(uint16_t op)
{
    return op >= PLAN_CATALOG_CREATE_INDEX && op <= PLAN_CATALOG_DROP_CONSTRAINT;
}

/* A create of an index or constraint takes [name, label, kind, element, if_not_exists] and 1 to CAT_PROPS_MAX
 * properties, then a full-text or vector index its options. */
static bool arity_ok(uint16_t op, uint32_t n)
{
    if (op == PLAN_CATALOG_CREATE_INDEX) return n > 5 && n <= 6 + CAT_PROPS_MAX;
    if (op == PLAN_CATALOG_CREATE_CONSTRAINT) return n > 5 && n <= 5 + CAT_PROPS_MAX;
    switch (op) {
    case PLAN_CATALOG_DROP_INDEX:
    case PLAN_CATALOG_DROP_CONSTRAINT:
    case PLAN_CATALOG_CREATE_GRAPH:
    case PLAN_CATALOG_DROP_GRAPH:
    case PLAN_CATALOG_CLEAR_GRAPH:
    case PLAN_CATALOG_CHECK_GRAPH:
    case PLAN_CATALOG_DROP_PROPERTY_GRAPH: return n == 2;
    case PLAN_CATALOG_CREATE_PROPERTY_GRAPH: return n == 3;
    case PLAN_CATALOG_GRAPHQL_SCHEMA: return n == 1;
    default: return false;
    }
}

static void args_release(struct exec_ctx *ctx, struct catalog_state *st)
{
    for (uint32_t i = 0; i < ARGS_MAX; i += 4) exec_quad_release(ctx, st->vals + i);
}

static bool word_is(const val_ref *value, const char *word)
{
    return value->tag == FMT_TAG_STRING && value->u.s.len == strlen(word) &&
           memcmp(value->u.s.ptr, word, value->u.s.len) == 0;
}

static cn_status args_eval(struct exec_ctx *ctx, struct catalog_state *st, const struct exec_batch *batch, uint32_t row)
{
    for (uint32_t i = 0; i < st->n_args; i++) {
        CN_TRY(exec_exprs_eval(ctx, st->args, i, batch, row, &st->vals[i]));
        if (exec_tag_body(st->vals[i].tag) != EXEC_BODY_BYTES || st->vals[i].u.s.len == 0) continue;
        if (st->vals[i].u.s.len > FMT_INLINE_VALUE_MAX) return CN_ERR_INTERNAL;
        uint8_t *dst = st->buf + (size_t)i * FMT_INLINE_VALUE_MAX;
        memcpy(dst, st->vals[i].u.s.ptr, st->vals[i].u.s.len);
        st->vals[i].u.s.ptr = dst;
    }
    return CN_OK;
}

static cn_status default_graph(struct exec_ctx *ctx, uint64_t *graph, uint64_t *catalog_id)
{
    return store_graph_default(ctx->txn, graph, catalog_id);
}

static cn_status graph_exists(struct exec_ctx *ctx, struct catalog_state *st, uint64_t graph, uint64_t named,
                              bool *exists)
{
    const uint64_t after = named + 1;
    uint8_t low[GRAPH_KEY_MAX], high[GRAPH_KEY_MAX];
    const uint32_t n_low = exec_key_make(low, FMT_KS_GRAPHS, graph, &named, 1);
    const uint32_t n_high = exec_key_make(high, FMT_KS_GRAPHS, graph, &after, 1);
    struct fmt_graphs_row row = {0};
    bool listed = false;
    cn_status status = store_iter_open(&st->iter, ctx->txn, &ctx->run, FMT_KS_GRAPHS, graph, 0, (cn_slice){low, n_low},
                                       (cn_slice){high, n_high}, nullptr);
    const struct store_rows *rows = nullptr;
    if (status == CN_OK) status = store_iter_next_rows(&st->iter, &rows);
    if (status == CN_EOF) status = CN_OK;
    if (status == CN_OK && rows != nullptr && rows->n > 0) {
        const struct store_row *found = &rows->row[0];
        base_cursor cur = {found->value.ptr, found->value.ptr + found->value.len};
        if (found->value_is_lob || !fmt_graphs_row_decode(&cur, &row) || cur.p != cur.end) status = CN_ERR_CORRUPT_PAGE;
        listed = (row.flags & FMT_GRAPHS_DROPPED) == 0;
    }
    store_iter_close(&st->iter);
    CN_TRY(status);
    *exists = false;
    if (!listed) return CN_OK;
    if ((row.flags & FMT_GRAPHS_EXPLICIT) != 0) {
        *exists = true;
        return CN_OK;
    }
    int64_t quads = 0;
    CN_TRY(store_stat_read(ctx->txn, graph, STAT_QUADS, (const uint64_t[]){0, named, 0}, &quads));
    *exists = quads > 0;
    return CN_OK;
}

static cn_status walk_put(struct exec_ctx *ctx, struct catalog_state *st, uint64_t named)
{
    const val_ref id = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)named};
    cn_status status = exec_row_append(ctx, st->rows, &id, 1);
    if (status != CN_PENDING) return status;
    CN_TRY(exec_spool_write(&st->ids, st->rows));
    exec_batch_clear(st->rows);
    return exec_row_append(ctx, st->rows, &id, 1);
}

/* One listed graph: the named graphs that are not dropped, and the default graph (0) under ALL, go to the walk. */
static cn_status walk_row(struct exec_ctx *ctx, struct catalog_state *st, const struct store_row *found)
{
    struct fmt_graphs_row row = {0};
    base_cursor cur = {found->value.ptr, found->value.ptr + found->value.len};
    if (found->value_is_lob || found->key.len != EXEC_KEY_HEAD + 8 || !fmt_graphs_row_decode(&cur, &row) ||
        cur.p != cur.end)
        return CN_ERR_CORRUPT_PAGE;
    uint64_t named = 0;
    for (uint32_t i = 0; i < 8; i++) named = named << 8 | found->key.ptr[EXEC_KEY_HEAD + i];
    if (named == 0 || (row.flags & FMT_GRAPHS_DROPPED) != 0) return CN_OK;
    return walk_put(ctx, st, named);
}

/* Reads the graphs of the bound graph into the spool, then the walk reads them back: the list is complete before the
 * first clear or drop, so the walk is not disturbed by its own writes. */
static cn_status walk_list(struct exec_ctx *ctx, struct catalog_state *st, uint64_t graph, bool all)
{
    uint8_t low[GRAPH_KEY_MAX];
    const uint32_t n_low = exec_key_make(low, FMT_KS_GRAPHS, graph, nullptr, 0);
    CN_TRY(exec_spool_open(&st->ids, ctx, TMP_REWINDABLE));
    exec_batch_clear(st->rows);
    if (all) CN_TRY(walk_put(ctx, st, 0));
    CN_TRY(store_iter_open(&st->iter, ctx->txn, &ctx->run, FMT_KS_GRAPHS, graph, 0, (cn_slice){low, n_low},
                           (cn_slice){nullptr, 0}, nullptr));
    const struct store_rows *rows = nullptr;
    cn_status status = store_iter_next_rows(&st->iter, &rows);
    while (status == CN_OK) {
        for (uint32_t i = 0; status == CN_OK && i < rows->n; i++) status = walk_row(ctx, st, &rows->row[i]);
        if (status == CN_OK) status = store_iter_next_rows(&st->iter, &rows);
    }
    store_iter_close(&st->iter);
    if (status == CN_EOF) status = CN_OK;
    CN_TRY(status);
    if (st->rows->rows > 0) CN_TRY(exec_spool_write(&st->ids, st->rows));
    exec_batch_clear(st->rows);
    CN_TRY(exec_spool_seal(&st->ids));
    st->walk = (struct exec_cursor){.spool = &st->ids, .batch = st->rows};
    return CN_OK;
}

/* CLEAR or DROP of every named graph (NAMED) or of the default graph and every named one (ALL). The default graph is
 * only cleared. Each graph is one store call; a CN_WAIT keeps its place, so the call runs again on the same graph. */
static cn_status walk_step(struct exec_ctx *ctx, struct catalog_state *st, uint64_t graph)
{
    if (!st->walking) {
        CN_TRY(walk_list(ctx, st, graph, word_is(&st->vals[0], "ALL")));
        st->walking = 1;
    }
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&st->walk, &row);
        if (status == CN_EOF) break;
        CN_TRY(status);
        val_ref id;
        exec_cell_get(st->walk.batch, 0, row, &id);
        const uint64_t named = (uint64_t)id.u.i;
        const uint8_t action = named == 0 || st->op != PLAN_CATALOG_DROP_GRAPH ? STORE_GRAPH_CLEAR : STORE_GRAPH_DROP;
        CN_TRY(store_named_graph_op(ctx->txn, &st->ws, ctx->wait, graph, named, action, true));
        memset(&st->ws, 0, sizeof st->ws);
        exec_cursor_next(&st->walk);
    }
    exec_spool_close(&st->ids);
    st->walking = 0;
    return CN_OK;
}

/* The default graph is never dropped: DROP DEFAULT only empties it, as CLEAR does. */
static cn_status word_step(struct exec_ctx *ctx, struct catalog_state *st, uint64_t graph, bool silent)
{
    if (st->op == PLAN_CATALOG_CREATE_GRAPH) return CN_ERR_ARGUMENT;
    if (word_is(&st->vals[0], "DEFAULT")) {
        if (st->op == PLAN_CATALOG_CHECK_GRAPH) return CN_OK;
        return store_named_graph_op(ctx->txn, &st->ws, ctx->wait, graph, 0, STORE_GRAPH_CLEAR, silent);
    }
    if (word_is(&st->vals[0], "NAMED") || word_is(&st->vals[0], "ALL")) {
        if (st->op == PLAN_CATALOG_CHECK_GRAPH)
            return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0,
                                  "CHECK GRAPH takes one graph, not NAMED or ALL");
        return walk_step(ctx, st, graph);
    }
    return CN_ERR_INTERNAL;
}

static cn_status graph_step(struct exec_ctx *ctx, struct catalog_state *st)
{
    const val_ref *target = &st->vals[0];
    const bool silent = st->vals[1].tag == FMT_TAG_TRUE;
    uint64_t graph = 0, catalog_id = 0;
    CN_TRY(default_graph(ctx, &graph, &catalog_id));
    if (target->tag == FMT_TAG_STRING) return word_step(ctx, st, graph, silent);
    if (target->tag != FMT_TAG_IRI) return CN_ERR_TYPE;
    if (st->op == PLAN_CATALOG_CREATE_GRAPH) {
        if (st->step == STEP_START) {
            CN_TRY(store_intern_n(ctx->txn, &st->ws, ctx->wait, FMT_KS_TERM2ID, 0, graph, 0, target, 1, &st->named));
            memset(&st->ws, 0, sizeof st->ws);
            st->step = STEP_CREATED;
        }
    } else {
        bool found = false;
        CN_TRY(store_term_find(ctx->txn, graph, target, &found, &st->named));
        if (!found) return silent ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
    }
    if (st->op == PLAN_CATALOG_CHECK_GRAPH) {
        bool exists = false;
        CN_TRY(graph_exists(ctx, st, graph, st->named, &exists));
        return exists || silent ? CN_OK : CN_ERR_ENTITY_NOT_FOUND;
    }
    const uint8_t action = st->op == PLAN_CATALOG_CREATE_GRAPH ? STORE_GRAPH_CREATE
                           : st->op == PLAN_CATALOG_DROP_GRAPH ? STORE_GRAPH_DROP
                                                               : STORE_GRAPH_CLEAR;
    return store_named_graph_op(ctx->txn, &st->ws, ctx->wait, graph, st->named, action, silent);
}

static cn_status lpg_exists(struct exec_ctx *ctx, const val_ref *name, bool *exists)
{
    struct val_reader reader;
    struct base_src src;
    CN_TRY(val_src_open(&src, &reader, name, &ctx->run));
    uint64_t instance = 0;
    const cn_status status = store_graph_resolve(ctx->txn, &src, &instance);
    *exists = status == CN_OK;
    return status == CN_ERR_ENTITY_NOT_FOUND ? CN_OK : status;
}

static cn_status lpg_fail(struct exec_ctx *ctx, cn_status code, const char *message)
{
    return base_error_set(ctx->run.error, code, 0, message);
}

/* A GQL property graph: a name for a new instance, or a dropped name. The name is resolved again on a resume, which
 * finds the same answer: nothing else writes in this transaction meanwhile. */
static cn_status lpg_step(struct exec_ctx *ctx, struct catalog_state *st)
{
    const val_ref *name = &st->vals[0];
    if (name->tag != FMT_TAG_STRING && name->tag != FMT_TAG_LOB_REF) return CN_ERR_TYPE;
    if (word_is(name, "default")) return lpg_fail(ctx, CN_ERR_SEMANTIC, "the default graph is never created or dropped");
    struct val_reader reader;
    struct base_src src;
    CN_TRY(val_src_open(&src, &reader, name, &ctx->run));
    if (st->step == STEP_START) {
        bool exists = false;
        CN_TRY(lpg_exists(ctx, name, &exists));
        if (st->op == PLAN_CATALOG_DROP_PROPERTY_GRAPH) {
            if (!exists)
                return st->vals[1].tag == FMT_TAG_TRUE ? CN_OK
                                                       : lpg_fail(ctx, CN_ERR_ENTITY_NOT_FOUND, "no graph has this name");
            st->named = 0;
            st->step = STEP_NAMED;
        } else {
            const int64_t how = st->vals[1].u.i;
            if (exists && how == PLAN_GRAPH_IF_NOT_EXISTS) return CN_OK;
            if (exists && how == PLAN_GRAPH_NEW) return lpg_fail(ctx, CN_ERR_SEMANTIC, "a graph has this name");
            if (st->vals[2].tag != FMT_TAG_NULL) {
                bool like = false;
                CN_TRY(lpg_exists(ctx, &st->vals[2], &like));
                if (!like) return lpg_fail(ctx, CN_ERR_ENTITY_NOT_FOUND, "LIKE names no graph");
            }
            st->step = STEP_CREATED;
        }
    }
    if (st->step == STEP_CREATED) {
        CN_TRY(txn_seq_take(ctx->txn, FMT_SEQ_CATALOG, 0, 1, ctx->wait, &st->named));
        st->step = STEP_NAMED;
    }
    const cn_status status = store_graph_replace(ctx->txn, &st->ws, ctx->wait, &src, st->named);
    if (status == CN_WAIT) return status;
    memset(&st->ws, 0, sizeof st->ws);
    return status;
}

static cn_status schema_step(struct exec_ctx *ctx, struct catalog_state *st)
{
    uint64_t graph = 0, catalog_id = 0;
    CN_TRY(default_graph(ctx, &graph, &catalog_id));
    uint8_t key[KEY_CATALOG] = {FMT_KS_CATALOG >> 8, FMT_KS_CATALOG & 0xFF, CAT_GRAPHQL_SCHEMA};
    for (uint32_t i = 0; i < 8; i++) key[3 + i] = (uint8_t)(catalog_id >> (56 - 8 * i));
    return store_put(ctx->txn, &st->ws, ctx->wait, (cn_slice){key, sizeof key}, &st->vals[0]);
}

static cn_status run_row(struct exec_ctx *ctx, struct catalog_state *st, const struct exec_batch *batch, uint32_t row,
                         struct exec_schema *schema)
{
    cn_status status = st->held ? CN_OK : args_eval(ctx, st, batch, row);
    st->held = 1;
    if (status == CN_OK) {
        switch (st->op) {
        case PLAN_CATALOG_GRAPHQL_SCHEMA: status = schema_step(ctx, st); break;
        case PLAN_CATALOG_CREATE_PROPERTY_GRAPH:
        case PLAN_CATALOG_DROP_PROPERTY_GRAPH: status = lpg_step(ctx, st); break;
        default:
            status = schema_op(st->op) ? exec_schema_step(ctx, schema, st->op, st->vals, st->n_args)
                                       : graph_step(ctx, st);
            break;
        }
    }
    if (status == CN_WAIT) return status;
    if (schema != nullptr) exec_schema_reset(schema);
    args_release(ctx, st);
    st->held = 0;
    st->step = STEP_START;
    memset(&st->ws, 0, sizeof st->ws);
    return status;
}

static cn_status catalog_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct catalog_priv *priv = (struct catalog_priv *)(void *)oper->priv;
    struct plan_node node;
    struct plan_catalog params;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    if (params.op == PLAN_CATALOG_SHOW || params.op > PLAN_CATALOG_DROP_PROPERTY_GRAPH)
        return unsupported(ctx, params.op);
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct catalog_state *st = priv->state.ptr;
    memset(st, 0, sizeof *st);
    st->op = params.op;
    st->leaf = node.child_count == 0;
    CN_TRY(exec_exprs_open(ctx, params.args, &st->args, &st->n_args));
    if (!arity_ok(st->op, st->n_args)) return CN_ERR_INTERNAL;
    if (st->op == PLAN_CATALOG_CLEAR_GRAPH || st->op == PLAN_CATALOG_DROP_GRAPH) {
        CN_TRY(exec_op_slab(oper, &priv->rows));
        st->rows = priv->rows.ptr;
        const struct exec_col_def id_col = {EXEC_COL_FIXED8, (uint8_t)(FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT), 0};
        CN_TRY(exec_batch_init(st->rows, &id_col, 1, 0, 0));
    }
    if (!schema_op(st->op)) return CN_OK;
    CN_TRY(exec_op_slab(oper, &priv->schema));
    memset(priv->schema.ptr, 0, exec_schema_bytes());
    return CN_OK;
}

static cn_status catalog_push(exec_op *oper, struct exec_batch *batch)
{
    struct catalog_state *st = catalog_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    for (; st->pos < exec_live_count(batch); st->pos++) {
        const uint32_t row = exec_live_row(batch, st->pos);
        if (!st->emitting) {
            CN_TRY(run_row(ctx, st, batch, row, schema_of(oper)));
            st->emitting = 1;
        }
        CN_TRY(exec_row_begin_or_emit(oper, out));
        cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
        st->emitting = 0;
    }
    st->pos = 0;
    return CN_OK;
}

static cn_status catalog_finish(exec_op *oper)
{
    struct catalog_state *st = catalog_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    if (!st->leaf || st->fed) return CN_EOF;
    if (!st->emitting) {
        CN_TRY(run_row(ctx, st, nullptr, 0, schema_of(oper)));
        st->emitting = 1;
    }
    CN_TRY(exec_row_begin_or_emit(oper, out));
    CN_TRY(exec_row_end_or_emit(oper, out));
    st->emitting = 0;
    st->fed = 1;
    return CN_OK;
}

static void catalog_close(exec_op *oper)
{
    struct catalog_priv *priv = (struct catalog_priv *)(void *)oper->priv;
    struct catalog_state *st = priv->state.ptr;
    if (st == nullptr) return;
    if (st->held) args_release(exec_op_ctx(oper), st);
    store_iter_close(&st->iter);
    exec_spool_close(&st->ids);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
    if (priv->rows.ptr != nullptr) exec_op_slab_put(oper, priv->rows);
    priv->rows = (mem_slab){0};
    if (priv->schema.ptr == nullptr) return;
    exec_schema_reset(priv->schema.ptr);
    exec_op_slab_put(oper, priv->schema);
    priv->schema = (mem_slab){0};
}

const exec_vtab exec_catalog_vtab = {catalog_open, catalog_push,   catalog_finish, exec_no_park,
                                     exec_no_park, exec_no_shrink, catalog_close};
