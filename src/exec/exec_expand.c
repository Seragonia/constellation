#include "exec_internal.h"
#include "pc.h"
#include <stdlib.h>

/* Adjacency keys: (src, type, dst, rel_id) in KS_OUT and (dst, type, src, rel_id) in KS_IN. */
enum : uint32_t {
    KEY_HEAD = EXEC_KEY_HEAD,
    KEY_BYTES = EXEC_KEY_HEAD + 32,
    TYPES_MAX = 256,
    LABEL_PROG_MAX = 1024,
    RANGES_MAX = 4,
    FAR_CACHE_AFTER = 4096, /* far label tests before the bitmap of the label's nodes is built */
    /* What a row's ranges and a page the turn waited for cost, in relationships read in order (plan_expand.adj_after):
     * a range open is the optimizer's 16, a page read about 100 microseconds against 25 nanoseconds a relationship. */
    ADJ_SEEK_COST = 16,
    ADJ_READ_COST = 4096,
    ADJ_CHUNK = 64, /* entries read from an array at once */
    SPAN_RUN = 64,  /* spans read at once when the matches per node are counted */
    UNIQUE_MAX = PLAN_EXPAND_UNIQUE_MAX
};

uint32_t exec_expand_test_adj_after;

static void be64_put(uint8_t *out, uint64_t value)
{
    for (uint32_t byte = 0; byte < 8; byte++) out[byte] = (uint8_t)(value >> (56 - 8 * byte));
}

uint64_t exec_key_col(const uint8_t *key, uint32_t col)
{
    uint64_t value = 0;
    for (uint32_t byte = 0; byte < 8; byte++) value = value << 8 | key[KEY_HEAD + 8 * col + byte];
    return value;
}

uint32_t exec_key_make(uint8_t *out, uint16_t tag, uint64_t graph, const uint64_t *cols, uint32_t n)
{
    out[0] = (uint8_t)(tag >> 8);
    out[1] = (uint8_t)tag;
    be64_put(out + 2, graph);
    for (uint32_t i = 0; i < n; i++) be64_put(out + KEY_HEAD + (size_t)8 * i, cols[i]);
    return KEY_HEAD + 8 * n;
}

uint32_t exec_key_after_prefix(const uint8_t *prefix, uint32_t len, uint8_t *out)
{
    memcpy(out, prefix, len);
    // The bound stays inside the graph's part of the keyspace, which is one base tree: a prefix of the tag and graph
    // alone, or of all-ones columns, has no upper bound, and store reads to the tree's end.
    for (uint32_t i = len; i > KEY_HEAD; i--)
        if (++out[i - 1] != 0) return len;
    return 0;
}

/* Label programs. */

cn_status exec_labels_compile(struct exec_ctx *ctx, plan_ref expr, struct exec_label_insn *prog, uint32_t cap,
                              uint32_t *n)
{
    // Preorder with children pushed in order, reversed at the end, is a postorder; the work stack grows down from the
    // end of prog, so the C stack does not depend on the expression's depth.
    uint32_t len = 0;
    uint32_t top = cap;
    if (cap == 0) return CN_ERR_MEMORY_LIMIT;
    prog[--top].id = expr;
    while (top < cap) {
        plan_ref ref = prog[top++].id;
        struct plan_expr node;
        CN_TRY(exec_object_get(ctx, ref, &node, sizeof node));
        switch (node.kind) {
        case PLAN_EXPR_LABEL:
        case PLAN_EXPR_WILDCARD: break;
        case PLAN_EXPR_AND:
        case PLAN_EXPR_OR:
        case PLAN_EXPR_NOT:
            if (node.child_count == 0 || (node.kind == PLAN_EXPR_NOT && node.child_count != 1)) return CN_ERR_INTERNAL;
            break;
        default: return CN_ERR_INTERNAL;
        }
        if (len == top) return CN_ERR_MEMORY_LIMIT;
        uint64_t id = node.arg;
        bool found = false;
        if (node.kind == PLAN_EXPR_LABEL && id == PLAN_ID_ANY && node.aux != 0 && ctx->txn != nullptr)
            CN_TRY(exec_name_find(ctx, node.aux, FMT_NAME_LABEL, &found, &id));
        prog[len++] = (struct exec_label_insn){
            .id = node.kind == PLAN_EXPR_LABEL ? (found ? id : node.arg) : 0,
            .n_children = node.kind == PLAN_EXPR_LABEL || node.kind == PLAN_EXPR_WILDCARD ? 0 : node.child_count,
            .kind = node.kind};
        for (uint32_t i = 0; i < prog[len - 1].n_children; i++) {
            plan_ref child = 0;
            CN_TRY(plan_list_get(ctx->arena, node.children, i, &child));
            if (top - len < 1) return CN_ERR_MEMORY_LIMIT;
            prog[--top].id = child;
        }
    }
    for (uint32_t i = 0; i < len / 2; i++) {
        struct exec_label_insn swap = prog[i];
        prog[i] = prog[len - 1 - i];
        prog[len - 1 - i] = swap;
    }
    *n = len;
    return CN_OK;
}

cn_status exec_name_find(struct exec_ctx *ctx, plan_ref ref, uint8_t kind, bool *found, uint64_t *id)
{
    struct plan_name name;
    *found = false;
    CN_TRY(exec_object_get(ctx, ref, &name, sizeof name));
    if (name.kind != 0) kind = name.kind;
    if (name.is_lob) {
        val_ref value = {.tag = FMT_TAG_LOB_REF};
        struct val_reader reader;
        struct base_src src;
        CN_TRY(exec_object_get(ctx, name.bytes, value.u.raw, sizeof(lob_loc)));
        CN_TRY(val_src_open(&src, &reader, &value, &ctx->run));
        return store_name_find(ctx->txn, kind, &src, found, id);
    }
    if (name.len > PLAN_OBJECT_MAX) return CN_ERR_INTERNAL;
    void *bytes = nullptr;
    if (name.len > 0) CN_TRY(plan_arena_pin(ctx->arena, name.bytes, &bytes));
    const cn_slice text = {bytes, name.len};
    const struct base_src src = base_src_slice(&text);
    cn_status status = store_name_find(ctx->txn, kind, &src, found, id);
    if (name.len > 0) plan_arena_unpin(ctx->arena, name.bytes);
    return status;
}

bool exec_labels_match(const struct exec_label_insn *prog, uint32_t n, const uint64_t *ids, uint32_t n_ids, bool *stack)
{
    uint32_t depth = 0;
    for (uint32_t i = 0; i < n; i++) {
        const struct exec_label_insn *insn = &prog[i];
        bool result = false;
        switch (insn->kind) {
        case PLAN_EXPR_LABEL:
            for (uint32_t j = 0; j < n_ids && !result; j++) result = ids[j] == insn->id && insn->id != PLAN_ID_ANY;
            break;
        case PLAN_EXPR_WILDCARD: result = n_ids > 0; break;
        case PLAN_EXPR_NOT:
            if (depth == 0) return false;
            result = !stack[depth - 1];
            depth--;
            break;
        default: {
            if (depth < insn->n_children) return false;
            bool all = insn->kind == PLAN_EXPR_AND;
            result = all;
            for (uint32_t j = depth - insn->n_children; j < depth; j++)
                result = all ? result && stack[j] : result || stack[j];
            depth -= insn->n_children;
        }
        }
        if (depth == n) return false;
        stack[depth++] = result;
    }
    return depth == 1 && stack[0];
}

/* Expand and ExpandInto: per input row, one adjacency range per direction and listed type (one untyped range when the
 * types are not a plain list), resumed from its last key after a full output batch. */

struct expand_area {
    struct store_iter iter;
    uint64_t types[TYPES_MAX];
    struct exec_label_insn prog[LABEL_PROG_MAX];
    bool stack[LABEL_PROG_MAX];
    uint8_t resume[KEY_BYTES + 1];
    struct store_iter build_iter;
    struct pc_array far_bits; /* the far label's nodes, one bit each, once built */
    struct exec_adj *adj[2];  /* per direction (KS_OUT, KS_IN): the statement's set, once asked for */
    struct fmt_block block;   /* the block being read by a build */
    /* Count mode: a node's matches on a side by its id, the unique columns and the row's relationships in them. */
    struct pc_array adj_pass[2];
    uint32_t unique[UNIQUE_MAX];
    struct exec_rel bound[UNIQUE_MAX];
};

enum : uint8_t { ADJ_NONE, ADJ_WANTED, ADJ_BUILT };
/* How a built side answers a node's count: its span's length when every entry is a match, else adj_pass. */
enum : uint8_t { PASS_NONE, PASS_SPANS, PASS_ARRAYS };
static_assert(sizeof(struct expand_area) <= MEM_SLAB_BYTES);

struct expand_state {
    mem_slab slab;
    struct exec_expr where; /* a relationship is a match only when it holds on the output row */
    uint64_t graph;
    uint64_t far_label; /* the label the far node must have, PLAN_ID_ANY when no node has it */
    uint32_t from_col, to_col, rel_col;
    uint32_t n_types; /* typed ranges; 0 with typed false is one untyped range */
    uint32_t n_prog;  /* the type test on an untyped range, 0 for none */
    uint32_t pos;
    uint32_t range; /* direction × type index of the row's next range */
    uint32_t far_tests;
    uint64_t adj_after;         /* the cost of ranges after which the adjacency sets are built */
    uint64_t rows_seen;         /* input rows read through ranges while the sets are wanted */
    uint32_t reads, reads_seen; /* page reads the turns waited for since the first such row; the turn's count then */
    uint64_t adj_pos;           /* entries of the row's span already handled */
    uint64_t total;             /* count mode: the matches of the batch's rows so far */
    uint64_t in_range;          /* and those of the range being read */
    uint32_t n_unique, n_bound;
    uint8_t count, pass;
    uint8_t adj, in_row, fast;
    uint8_t adj_filter; /* the sets hold every type: an entry is tested against the operator's list */
    uint8_t adj_into;   /* to-bound over a typed set: one bisection per listed type */
    uint8_t loops_twice; /* PLAN_PARAM_LOOP_TWICE: an undirected self-loop is matched from both ends */
    uint8_t direction;
    uint8_t to_bound, optional, typed, matched, resume_len, iter_open, has_where;
    uint8_t has_far, far_none, far_cache, far_built;
    uint16_t iter_tag;
};
static_assert(sizeof(struct expand_state) <= sizeof(((exec_op *)nullptr)->priv));

static struct expand_state *expand_of(exec_op *oper)
{
    return (struct expand_state *)(void *)oper->priv;
}

static struct expand_area *area_of(const struct expand_state *state)
{
    return (struct expand_area *)state->slab.ptr;
}

static int u64_cmp(const void *lhs, const void *rhs)
{
    uint64_t left = *(const uint64_t *)lhs;
    uint64_t right = *(const uint64_t *)rhs;
    return (left > right) - (left < right);
}

/* A plain list of types (one LABEL, or an OR of LABELs) becomes typed ranges; anything else is tested per row. */
static cn_status types_open(struct exec_ctx *ctx, struct expand_state *state, plan_ref types)
{
    struct expand_area *area = area_of(state);
    if (types == 0) return CN_OK;
    uint32_t n = 0;
    CN_TRY(exec_labels_compile(ctx, types, area->prog, LABEL_PROG_MAX, &n));
    bool plain = n == 1 || (area->prog[n - 1].kind == PLAN_EXPR_OR && area->prog[n - 1].n_children == n - 1);
    for (uint32_t i = 0; i + 1 < n && plain; i++) plain = area->prog[i].kind == PLAN_EXPR_LABEL;
    if (n == 1) plain = area->prog[0].kind == PLAN_EXPR_LABEL;
    if (!plain || n > TYPES_MAX) {
        state->n_prog = n;
        return CN_OK;
    }
    state->typed = 1;
    for (uint32_t i = 0; i < n; i++)
        if (area->prog[i].kind == PLAN_EXPR_LABEL && area->prog[i].id != PLAN_ID_ANY)
            area->types[state->n_types++] = area->prog[i].id;
    qsort(area->types, state->n_types, sizeof *area->types, u64_cmp);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < state->n_types; i++)
        if (kept == 0 || area->types[kept - 1] != area->types[i]) area->types[kept++] = area->types[i];
    state->n_types = kept;
    return CN_OK;
}

/* The far label, a LABEL expression; a name or id the dictionary lacks leaves PLAN_ID_ANY, which no node has. */
static cn_status far_open(struct exec_ctx *ctx, struct expand_state *state, plan_ref ref, uint8_t flags)
{
    struct plan_expr label;
    bool found = false;
    CN_TRY(exec_object_get(ctx, ref, &label, sizeof label));
    if (label.kind != PLAN_EXPR_LABEL) return CN_ERR_INTERNAL;
    uint64_t id = label.arg;
    if (id == PLAN_ID_ANY && label.aux != 0) CN_TRY(exec_name_find(ctx, label.aux, FMT_NAME_LABEL, &found, &id));
    state->far_label = found ? id : label.arg;
    state->far_none = state->far_label == PLAN_ID_ANY;
    state->has_far = 1;
    state->far_cache = (flags & PLAN_PARAM_FAR_CACHE) != 0;
    return CN_OK;
}

static cn_status expand_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct expand_state *state = expand_of(oper);
    struct plan_node node;
    struct plan_expand params;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    if (params.direction < PLAN_DIR_OUT || params.direction > PLAN_DIR_BOTH) return CN_ERR_INTERNAL;
    *state =
        (struct expand_state){.graph = params.graph,
                              .from_col = params.from_col,
                              .to_col = params.to_col,
                              .rel_col = params.rel_col,
                              .direction = params.direction,
                              .to_bound = (params.flags & PLAN_PARAM_TO_BOUND) != 0 || node.op == PLAN_OP_EXPAND_INTO,
                              .optional = (params.flags & PLAN_PARAM_OPTIONAL) != 0,
                              .loops_twice = (params.flags & PLAN_PARAM_LOOP_TWICE) != 0};
    if (params.flags & PLAN_PARAM_ADJACENCY) state->adj = ADJ_WANTED;
    state->adj_after =
        exec_expand_test_adj_after != 0 ? (uint64_t)(exec_expand_test_adj_after - 1) * ADJ_SEEK_COST : params.adj_after;
    CN_TRY(exec_op_slab(oper, &state->slab));
    if (params.where != 0) {
        CN_TRY(exec_expr_open(&state->where, ctx, params.where));
        state->has_where = 1;
    }
    if (params.far_label != 0) CN_TRY(far_open(ctx, state, params.far_label, params.flags));
    if (params.flags & PLAN_PARAM_COUNT) {
        uint64_t n_unique = 0;
        if (state->to_bound || state->optional || state->has_where) return CN_ERR_INTERNAL;
        CN_TRY(plan_list_count(ctx->arena, params.unique, &n_unique));
        if (n_unique > UNIQUE_MAX) return CN_ERR_INTERNAL;
        for (uint32_t i = 0; i < n_unique; i++) {
            uint64_t col = 0;
            CN_TRY(plan_list_get(ctx->arena, params.unique, i, &col));
            area_of(state)->unique[i] = (uint32_t)col;
        }
        state->n_unique = (uint32_t)n_unique;
        state->count = 1;
    }
    CN_TRY(types_open(ctx, state, params.types));
    // A typed Expand whose names the database lacks has no range to read.
    if (state->typed && state->n_types == 0) state->adj = ADJ_NONE;
    return CN_OK;
}

static uint32_t ranges_per_direction(const struct expand_state *state)
{
    return state->typed ? state->n_types : 1;
}

/* The node id in col; *live false when the cell is not a node of the operator's graph. */
static cn_status node_in(struct exec_ctx *ctx, const struct expand_state *state, const struct exec_batch *batch,
                         uint32_t col, uint32_t row, uint64_t *node, bool *live)
{
    val_ref value;
    uint8_t buf[FMT_INLINE_VALUE_MAX];
    CN_TRY(exec_cell_read(ctx, batch, col, row, buf, &value));
    *live = *live && value.tag == FMT_TAG_NODE && exec_u64_at(value.u.raw, 0) == state->graph;
    if (*live) *node = exec_u64_at(value.u.raw, 1);
    return CN_OK;
}

static void iter_end(struct expand_state *state)
{
    if (state->iter_open) store_iter_close(&area_of(state)->iter);
    state->iter_open = 0;
}

static cn_status range_open(struct exec_ctx *ctx, struct expand_state *state, uint16_t tag, uint64_t node,
                            uint64_t target)
{
    struct expand_area *area = area_of(state);
    uint8_t low[KEY_BYTES];
    uint8_t high[KEY_BYTES];
    uint64_t cols[3] = {node};
    uint32_t n_cols = 1;
    if (state->typed) {
        cols[n_cols++] = area->types[state->range % ranges_per_direction(state)];
        if (state->to_bound) cols[n_cols++] = target;
    }
    uint32_t len = exec_key_make(low, tag, state->graph, cols, n_cols);
    uint32_t high_len = exec_key_after_prefix(low, len, high);
    cn_slice from = {low, len};
    if (state->resume_len != 0) from = (cn_slice){area->resume, state->resume_len};
    // Rows arrive in node order under a Scan, so the next range is mostly in the leaf the iterator is on.
    if (state->iter_open && state->iter_tag == tag)
        return store_iter_range(&area->iter, from, (cn_slice){high, high_len});
    iter_end(state);
    CN_TRY(store_iter_open(&area->iter, ctx->txn, &ctx->run, tag, state->graph, 0, from, (cn_slice){high, high_len},
                           nullptr));
    state->iter_open = 1;
    state->iter_tag = tag;
    return CN_OK;
}

/* Emits the row with the relationship and the neighbour, or for a row without a match (rel nullptr) with neither;
 * CN_PENDING when out was emitted first. A relationship that fails the condition leaves no row and no match. */
static cn_status emit_match(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                            const val_ref *rel, const val_ref *neighbour)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
    if (status == CN_OK && rel != nullptr && state->rel_col != PLAN_COL_NONE)
        status = exec_batch_cell_set(ctx, out, state->rel_col, rel);
    if (status == CN_OK && neighbour != nullptr && !state->to_bound && state->to_col != PLAN_COL_NONE)
        status = exec_batch_cell_set(ctx, out, state->to_col, neighbour);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    if (state->has_where && rel != nullptr && !exec_batch_row_overflow(out)) {
        int8_t tri = 0;
        status = exec_expr_test(&state->where, out, out->rows, &tri);
        if (status != CN_OK || tri != 1) return exec_row_fail(oper, out, status);
    }
    CN_TRY(exec_row_end_or_emit(oper, out));
    if (rel != nullptr) state->matched = 1;
    return CN_OK;
}

static cn_status entry_emit(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                            uint16_t tag, uint64_t near, const struct exec_adj_entry *entry)
{
    const uint64_t src = tag == FMT_KS_OUT ? near : entry->far_node;
    const uint64_t dst = tag == FMT_KS_OUT ? entry->far_node : near;
    val_ref rel =
        exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){state->graph, src, entry->type, dst, entry->rel_id}, 5);
    val_ref neighbour = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, entry->far_node}, 2);
    return emit_match(oper, state, batch, row, &rel, &neighbour);
}

/* Count mode: the row's relationships in the unique columns; *repeat when two of them are one relationship. */
static cn_status bound_read(struct exec_ctx *ctx, struct expand_state *state, const struct exec_batch *batch,
                            uint32_t row, bool *repeat)
{
    struct expand_area *area = area_of(state);
    state->n_bound = 0;
    *repeat = false;
    for (uint32_t i = 0; i < state->n_unique; i++) {
        val_ref value;
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        struct exec_rel rel;
        CN_TRY(exec_cell_read(ctx, batch, area->unique[i], row, buf, &value));
        if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND) continue;
        if (value.tag != FMT_TAG_RELATIONSHIP) return CN_ERR_INTERNAL;
        memcpy(&rel, value.u.raw, sizeof rel);
        for (uint32_t k = 0; k < state->n_bound; k++)
            if (area->bound[k].rel_id == rel.rel_id && area->bound[k].graph == rel.graph) *repeat = true;
        area->bound[state->n_bound++] = rel;
    }
    return CN_OK;
}

/* A match of the row: an output row, or in count mode one more, unless a unique column holds it. */
static cn_status entry_take(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                            uint16_t tag, uint64_t near, const struct exec_adj_entry *entry)
{
    if (!state->count) return entry_emit(oper, state, batch, row, tag, near, entry);
    const struct expand_area *area = area_of(state);
    for (uint32_t i = 0; i < state->n_bound; i++)
        if (area->bound[i].rel_id == entry->rel_id && area->bound[i].graph == state->graph) return CN_OK;
    state->in_range++;
    return CN_OK;
}

/* One ordered scan of the far label's KS_LABEL entries (label, node), each node a bit. */
static cn_status far_build(struct exec_ctx *ctx, struct expand_state *state)
{
    struct expand_area *area = area_of(state);
    uint8_t low[KEY_BYTES];
    uint8_t high[KEY_BYTES];
    uint32_t len = exec_key_make(low, FMT_KS_LABEL, state->graph, &state->far_label, 1);
    uint32_t high_len = exec_key_after_prefix(low, len, high);
    CN_TRY(pc_array_open(&area->far_bits, &ctx->run, 8, PC_HINT_GROW));
    cn_status status = store_iter_open(&area->build_iter, ctx->txn, &ctx->run, FMT_KS_LABEL, state->graph, 0,
                                       (cn_slice){low, len}, (cn_slice){high, high_len}, nullptr);
    if (status == CN_OK) {
        while (status == CN_OK) {
            status = store_iter_next_block(&area->build_iter, &area->block);
            if (status == CN_OK && area->block.key_cols != 2) status = CN_ERR_CORRUPT_PAGE;
            for (uint32_t i = 0; status == CN_OK && i < area->block.n_rows; i++)
                status = pc_bitmap_set(&area->far_bits, area->block.columns[1][i]);
        }
        if (status == CN_EOF) status = CN_OK;
        store_iter_close(&area->build_iter);
    }
    if (status != CN_OK) {
        pc_array_close(&area->far_bits);
        return status;
    }
    state->far_built = 1;
    return CN_OK;
}

/* Whether the far node has the far label: a bit once the bitmap is built, else one point read, which counts toward
 * building it under far_cache. */
static cn_status far_has(struct exec_ctx *ctx, struct expand_state *state, uint64_t far, bool *has)
{
    struct expand_area *area = area_of(state);
    *has = false;
    if (state->far_none) return CN_OK;
    if (state->far_built) return pc_bitmap_test(&area->far_bits, far, has);
    cn_status status = store_node_has_label(ctx->txn, state->graph, far, state->far_label, has);
    if (status == CN_ERR_ENTITY_NOT_FOUND)
        return exec_error(ctx, CN_ERR_ENTITY_NOT_FOUND, EXEC_DETAIL_DELETED_ENTITY, nullptr, 0);
    CN_TRY(status);
    state->far_tests++;
    if (state->far_cache && state->far_tests == FAR_CACHE_AFTER) return far_build(ctx, state);
    return CN_OK;
}

static bool type_listed(const struct expand_state *state, uint64_t type)
{
    const struct expand_area *area = area_of(state);
    for (uint32_t i = 0; i < state->n_types; i++)
        if (area->types[i] == type) return true;
    return !state->typed;
}

/* Whether the relationship read from tag's side at near is one of the row's matches, before any condition on the
 * output row. */
static cn_status entry_fits(exec_op *oper, struct expand_state *state, uint16_t tag, uint64_t near, uint64_t target,
                            const struct exec_adj_entry *entry, bool *fits)
{
    *fits = false;
    // An undirected self-loop is found in both directions: matched once from KS_OUT, or twice when the plan says so.
    if (tag == FMT_KS_IN && state->direction == PLAN_DIR_BOTH && !state->loops_twice && near == entry->far_node)
        return CN_OK;
    if (state->to_bound && entry->far_node != target) return CN_OK;
    if (state->adj_filter && !type_listed(state, entry->type)) return CN_OK;
    if (state->n_prog != 0 &&
        !exec_labels_match(area_of(state)->prog, state->n_prog, &entry->type, 1, area_of(state)->stack))
        return CN_OK;
    *fits = true;
    return state->has_far ? far_has(exec_op_ctx(oper), state, entry->far_node, fits) : CN_OK;
}

/* The matches of one range for the row; keeps the key to resume from when out fills. */
static cn_status range_run(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                           uint16_t tag, uint64_t target)
{
    struct expand_area *area = area_of(state);
    for (;;) {
        const struct store_rows *rows = nullptr;
        cn_status status = store_iter_next_rows(&area->iter, &rows);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        for (uint32_t i = 0; i < rows->n; i++) {
            cn_slice key = rows->row[i].key;
            if (key.len != KEY_BYTES) return CN_ERR_CORRUPT_PAGE;
            const uint64_t near = exec_key_col(key.ptr, 0);
            const struct exec_adj_entry entry = {exec_key_col(key.ptr, 1), exec_key_col(key.ptr, 2),
                                                 exec_key_col(key.ptr, 3)};
            bool fits = false;
            CN_TRY(entry_fits(oper, state, tag, near, target, &entry, &fits));
            if (!fits) continue;
            status = entry_take(oper, state, batch, row, tag, near, &entry);
            if (status == CN_PENDING) {
                memcpy(area->resume, key.ptr, KEY_BYTES);
                state->resume_len = KEY_BYTES;
            }
            CN_TRY(status);
        }
    }
}

/* The statement's set of every side the operator reads, built by the first operator that asks; with built_only, only
 * sets another operator has built. The statement writes nothing (the plan's flag), so a set holds what its snapshot's
 * ranges would give until it ends. Without room for a set the operator keeps its ranges. */
static cn_status adj_build(struct exec_ctx *ctx, struct expand_state *state, bool built_only)
{
    struct expand_area *area = area_of(state);
    for (uint32_t side = 0; side < 2; side++) {
        area->adj[side] = nullptr;
        if (state->direction == (side == 0 ? PLAN_DIR_IN : PLAN_DIR_OUT)) continue;
        CN_TRY(exec_adj_get(ctx, state->graph, side, area->types, state->typed ? state->n_types : 0,
                            built_only ? nullptr : &area->build_iter, &area->block, &area->adj[side]));
        if (area->adj[side] == nullptr) {
            if (!built_only) state->adj = ADJ_NONE;
            return CN_OK;
        }
    }
    state->adj_filter = state->typed && state->n_types > EXEC_ADJ_TYPES;
    state->adj_into = state->to_bound && state->typed && !state->adj_filter;
    state->adj = ADJ_BUILT;
    return CN_OK;
}

/* Each node's matches on one side, from its span's entries. */
static cn_status pass_side(exec_op *oper, struct expand_state *state, uint32_t side)
{
    struct expand_area *area = area_of(state);
    const uint16_t tag = side == 0 ? FMT_KS_OUT : FMT_KS_IN;
    struct exec_adj_span spans[SPAN_RUN];
    struct exec_adj_entry chunk[ADJ_CHUNK];
    for (uint64_t first = 0;; first += SPAN_RUN) {
        const uint64_t after = area->adj[side]->last - first;
        const uint32_t n = after < SPAN_RUN ? (uint32_t)after + 1 : SPAN_RUN;
        CN_TRY(pc_array_read_run(&area->adj[side]->spans, first, n, spans));
        for (uint32_t i = 0; i < n; i++) {
            uint64_t pass = 0;
            for (uint64_t pos = 0; pos < spans[i].count;) {
                const uint64_t rest = spans[i].count - pos;
                const uint32_t held = rest < ADJ_CHUNK ? (uint32_t)rest : ADJ_CHUNK;
                CN_TRY(exec_adj_read(area->adj[side], spans[i].start + pos, held, chunk));
                for (uint32_t k = 0; k < held; k++) {
                    bool fits = false;
                    CN_TRY(entry_fits(oper, state, tag, first + i, 0, &chunk[k], &fits));
                    pass += fits;
                }
                pos += held;
            }
            if (pass != 0) CN_TRY(pc_array_set(&area->adj_pass[side], first + i, &pass));
        }
        if (after < SPAN_RUN) return CN_OK;
    }
}

static void pass_close(struct expand_state *state)
{
    if (state->pass == PASS_ARRAYS)
        for (uint32_t side = 0; side < 2; side++) pc_array_close(&area_of(state)->adj_pass[side]);
    state->pass = PASS_NONE;
}

/* Count mode, once the arrays are built: how a node's matches are read. Where every entry of a span is a match the
 * span's length is the count; else one pass over the arrays counts each node's matches, so a row costs one read. */
static cn_status pass_build(exec_op *oper, struct expand_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct expand_area *area = area_of(state);
    if (!state->has_far && state->n_prog == 0 && !state->adj_filter && state->direction != PLAN_DIR_BOTH) {
        state->pass = PASS_SPANS;
        return CN_OK;
    }
    if (state->has_far && !state->far_none && state->far_cache && !state->far_built) CN_TRY(far_build(ctx, state));
    memset(area->adj_pass, 0, sizeof area->adj_pass);
    state->pass = PASS_ARRAYS;
    cn_status status = CN_OK;
    for (uint32_t side = 0; side < 2 && status == CN_OK; side++) {
        if (state->direction == (side == 0 ? PLAN_DIR_IN : PLAN_DIR_OUT)) continue;
        status = pc_array_open(&area->adj_pass[side], &ctx->run, sizeof(uint64_t), PC_HINT_GROW);
        if (status == CN_OK) status = pass_side(oper, state, side);
    }
    if (status != CN_OK) pass_close(state);
    return status;
}

/* Count mode over built arrays: the node's matches on the sides read, less the row's unique relationships among
 * them. */
static cn_status pass_count(exec_op *oper, struct expand_state *state, uint64_t node)
{
    struct expand_area *area = area_of(state);
    uint64_t matches = 0;
    for (uint32_t side = 0; side < 2; side++) {
        if (state->direction == (side == 0 ? PLAN_DIR_IN : PLAN_DIR_OUT)) continue;
        if (state->pass == PASS_SPANS) {
            struct exec_adj_span span;
            CN_TRY(exec_adj_span_of(area->adj[side], node, &span));
            matches += span.count;
        } else {
            uint64_t pass = 0;
            CN_TRY(pc_array_get(&area->adj_pass[side], node, &pass));
            matches += pass;
        }
        for (uint32_t i = 0; i < state->n_bound; i++) {
            const struct exec_rel *rel = &area->bound[i];
            const struct exec_adj_entry entry = {rel->type, side == 0 ? rel->dst : rel->src, rel->rel_id};
            bool fits = false;
            if (rel->graph != state->graph || (side == 0 ? rel->src : rel->dst) != node ||
                !type_listed(state, rel->type))
                continue;
            CN_TRY(entry_fits(oper, state, side == 0 ? FMT_KS_OUT : FMT_KS_IN, node, 0, &entry, &fits));
            matches -= fits;
        }
    }
    state->total += matches;
    return CN_OK;
}

/* The fitting entries of a chunk as output rows written column by column, as many as out has room for; adj_pos moves
 * past the entries handled. CN_PENDING when out was full and is emitted. */
static cn_status adj_rows(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                          uint32_t side, uint64_t near, const struct exec_adj_entry *chunk, uint32_t n)
{
    struct exec_batch *out = exec_out(oper);
    const uint32_t room = (uint32_t)out->capacity - out->rows;
    uint8_t kept[ADJ_CHUNK];
    uint32_t n_kept = 0, used = 0;
    if (room == 0) return exec_emit(oper);
    for (; used < n && n_kept < room; used++) {
        bool fits = false;
        CN_TRY(entry_fits(oper, state, side == 0 ? FMT_KS_OUT : FMT_KS_IN, near, 0, &chunk[used], &fits));
        if (fits) kept[n_kept++] = (uint8_t)used;
    }
    state->adj_pos += used;
    if (n_kept == 0) return CN_OK;
    const uint32_t first = exec_rows_repeat(batch, row, out, n_kept);
    if (state->rel_col != PLAN_COL_NONE) {
        struct exec_rel *rels = exec_col_rel(out, state->rel_col) + first;
        for (uint32_t i = 0; i < n_kept; i++) {
            const struct exec_adj_entry *entry = &chunk[kept[i]];
            rels[i] = (struct exec_rel){state->graph, side == 0 ? near : entry->far_node, entry->type,
                                        side == 0 ? entry->far_node : near, entry->rel_id};
        }
        exec_rows_valid(out, state->rel_col, first, n_kept);
    }
    if (state->to_col != PLAN_COL_NONE) {
        struct exec_node *nodes = exec_col_node(out, state->to_col) + first;
        for (uint32_t i = 0; i < n_kept; i++) nodes[i] = (struct exec_node){state->graph, chunk[kept[i]].far_node};
        exec_rows_valid(out, state->to_col, first, n_kept);
    }
    state->matched = 1;
    return CN_OK;
}

/* The matches of the row's span on one side, from adj_pos on; type_idx is the listed type a to-bound row over a
 * typed set reads, from that type's first entry to the target. */
static cn_status adj_run(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                         uint32_t side, uint64_t near, uint64_t target, uint32_t type_idx)
{
    struct expand_area *area = area_of(state);
    struct exec_adj *adj = area->adj[side];
    const uint16_t tag = side == 0 ? FMT_KS_OUT : FMT_KS_IN;
    struct exec_adj_span span;
    struct exec_adj_entry chunk[ADJ_CHUNK];
    uint64_t base = 0;
    CN_TRY(exec_adj_span_of(adj, near, &span));
    if (state->adj_into) CN_TRY(exec_adj_seek(adj, &span, area->types[type_idx], target, &base));
    while (base + state->adj_pos < span.count) {
        const uint64_t left = span.count - base - state->adj_pos;
        const uint32_t n = left < ADJ_CHUNK ? (uint32_t)left : ADJ_CHUNK;
        CN_TRY(exec_adj_read(adj, span.start + base + state->adj_pos, n, chunk));
        if (state->fast) {
            CN_TRY(adj_rows(oper, state, batch, row, side, near, chunk, n));
            continue;
        }
        for (uint32_t i = 0; i < n; i++, state->adj_pos++) {
            bool fits = false;
            if (state->adj_into && (chunk[i].type != area->types[type_idx] || chunk[i].far_node != target)) {
                state->adj_pos = 0;
                return CN_OK;
            }
            CN_TRY(entry_fits(oper, state, tag, near, target, &chunk[i], &fits));
            if (fits) CN_TRY(entry_take(oper, state, batch, row, tag, near, &chunk[i]));
        }
    }
    state->adj_pos = 0;
    return CN_OK;
}

/* Whether the ranges read so far have cost what the plan allows before the sets are built: 16 relationships a row,
 * and 4,096 for each page the statement's turns waited for since the first row, which is what a cold range costs. */
static bool adj_due(struct exec_ctx *ctx, struct expand_state *state)
{
    uint64_t parked_ns = 0;
    uint32_t reads = 0;
    sch_turn_waits(ctx->sch, &parked_ns, &reads);
    if (state->rows_seen != 0) state->reads += reads < state->reads_seen ? reads : reads - state->reads_seen;
    state->reads_seen = reads;
    return state->rows_seen * ADJ_SEEK_COST + (uint64_t)state->reads * ADJ_READ_COST >= state->adj_after;
}

static cn_status expand_row(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t node = 0;
    uint64_t target = 0;
    bool live = true;
    CN_TRY(node_in(ctx, state, batch, state->from_col, row, &node, &live));
    if (live && state->to_bound) CN_TRY(node_in(ctx, state, batch, state->to_col, row, &target, &live));
    // The first row takes sets another operator built; a scan of its own waits until the ranges have cost its share.
    if (!state->in_row && state->adj == ADJ_WANTED) {
        const bool due = adj_due(ctx, state);
        if (due || state->rows_seen == 0) CN_TRY(adj_build(ctx, state, !due));
        state->rows_seen++;
    }
    if (state->count && !state->in_row) {
        bool repeat = false;
        if (state->adj == ADJ_BUILT && state->pass == PASS_NONE) CN_TRY(pass_build(oper, state));
        CN_TRY(bound_read(ctx, state, batch, row, &repeat));
        if (repeat || !live) return CN_OK;
        if (state->pass != PASS_NONE) return pass_count(oper, state, node);
    }
    state->in_row = 1;
    uint32_t per_dir = state->adj == ADJ_BUILT && !state->adj_into ? 1 : ranges_per_direction(state);
    uint32_t n_ranges = live ? per_dir * (state->direction == PLAN_DIR_BOTH ? 2 : 1) : 0;
    for (; state->range < n_ranges; state->range++) {
        bool inbound =
            state->direction == PLAN_DIR_IN || (state->direction == PLAN_DIR_BOTH && state->range >= per_dir);
        uint16_t tag = inbound ? FMT_KS_IN : FMT_KS_OUT;
        if (state->adj == ADJ_BUILT) {
            if (state->adj_pos == 0) state->in_range = 0;
            CN_TRY(adj_run(oper, state, batch, row, inbound, node, target, state->range % per_dir));
        } else {
            // A range read again after a wait starts over, and so does its count.
            state->in_range = 0;
            CN_TRY(range_open(ctx, state, tag, node, target));
            CN_TRY(range_run(oper, state, batch, row, tag, target));
            state->resume_len = 0;
        }
        state->total += state->in_range;
        state->in_range = 0;
    }
    if (state->optional && !state->matched) CN_TRY(emit_match(oper, state, batch, row, nullptr, nullptr));
    state->range = 0;
    state->matched = 0;
    state->in_row = 0;
    return CN_OK;
}

static cn_status expand_push(exec_op *oper, struct exec_batch *batch)
{
    struct expand_state *state = expand_of(oper);
    struct exec_batch *out = exec_out(oper);
    cn_status status = CN_OK;
    // Rows of fixed columns alone, with no condition to test on the open row, are written column by column.
    state->fast = !state->has_where && !state->to_bound && exec_batch_fixed_prefix(batch, out) &&
                  (state->rel_col == PLAN_COL_NONE || exec_col_kind_of(out, state->rel_col) == EXEC_COL_REL) &&
                  (state->to_col == PLAN_COL_NONE || exec_col_kind_of(out, state->to_col) == EXEC_COL_NODE);
    while (status == CN_OK && state->pos < exec_live_count(batch)) {
        status = expand_row(oper, state, batch, exec_live_row(batch, state->pos));
        if (status == CN_OK) state->pos++;
    }
    // The iterator serves the whole batch and is closed here, so no pin outlives the call.
    iter_end(state);
    CN_TRY(status);
    if (state->total != 0) {
        // Count mode: one row for the batch, kept with pos at the end while the output has no room for it.
        const val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)state->total};
        CN_TRY(exec_row_begin_or_emit(oper, out));
        status = exec_batch_cell_set(exec_op_ctx(oper), out, state->to_col, &total);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
        state->total = 0;
    }
    state->pos = 0;
    return CN_OK;
}

static void expand_close(exec_op *oper)
{
    struct expand_state *state = expand_of(oper);
    if (state->slab.ptr == nullptr) return;
    iter_end(state);
    if (state->far_built) pc_array_close(&area_of(state)->far_bits);
    state->far_built = 0;
    state->adj = ADJ_NONE;
    pass_close(state);
    if (state->has_where) exec_expr_close(&state->where);
    state->has_where = 0;
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
}

const exec_vtab exec_expand_vtab = {expand_open,  expand_push,    nullptr,     exec_no_park,
                                    exec_no_park, exec_no_shrink, expand_close};

/* MultiwayExpand: the neighbours common to up to RANGES_MAX sorted ranges of one type and direction each, by leapfrog
 * intersection; a node bound from more ranges is checked against the rest by a point probe. */

struct multi_range {
    uint64_t type;
    uint32_t from_col;
    uint16_t tag;
    uint8_t pad[2];
};

enum : uint32_t { MULTI_RANGES_MAX = 64, MULTI_CHUNK = 16 };

struct multi_area {
    struct store_iter iter[RANGES_MAX];
    struct store_iter probe;
    struct multi_range ranges[MULTI_RANGES_MAX];
    struct fmt_block block;
    struct exec_adj *adj[RANGES_MAX];
    struct exec_adj_entry entries[RANGES_MAX][MULTI_CHUNK];
};
static_assert(sizeof(struct multi_area) <= MEM_SLAB_BYTES);

struct multi_cursor {
    const struct store_rows *rows;
    struct exec_adj_span left;
    uint32_t at;
    uint8_t open, eof, held;
};

struct multi_state {
    mem_slab slab;
    uint64_t graph;
    uint64_t candidate; /* the smallest neighbour id not yet decided for the row */
    struct multi_cursor cursor[RANGES_MAX];
    uint64_t node[RANGES_MAX];
    uint32_t to_col;
    uint32_t n_ranges;
    uint32_t pos;
    uint64_t adj_min_rows;
};
static_assert(sizeof(struct multi_state) <= sizeof(((exec_op *)nullptr)->priv));

static struct multi_state *multi_of(exec_op *oper)
{
    return (struct multi_state *)(void *)oper->priv;
}

static struct multi_area *multi_area_of(const struct multi_state *state)
{
    return (struct multi_area *)state->slab.ptr;
}

static cn_status multi_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct multi_state *state = multi_of(oper);
    struct plan_node node;
    struct plan_multiway_expand params;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, params.ranges, &count));
    if (count < 2 || count > MULTI_RANGES_MAX) return CN_ERR_INTERNAL;
    *state = (struct multi_state){.graph = params.graph, .to_col = params.to_col, .n_ranges = (uint32_t)count};
    state->adj_min_rows = params.adj_min_rows;
    CN_TRY(exec_op_slab(oper, &state->slab));
    struct multi_area *area = multi_area_of(state);
    memset(area->adj, 0, sizeof area->adj);
    for (uint32_t i = 0; i < state->n_ranges; i++) {
        plan_ref ref = 0;
        struct plan_expand range;
        struct plan_expr type;
        CN_TRY(plan_list_get(ctx->arena, params.ranges, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &range, sizeof range));
        if (range.types == 0 || range.direction == PLAN_DIR_BOTH) return CN_ERR_INTERNAL;
        CN_TRY(exec_object_get(ctx, range.types, &type, sizeof type));
        if (type.kind != PLAN_EXPR_LABEL) return CN_ERR_INTERNAL;
        area->ranges[i] = (struct multi_range){.type = type.arg,
                                               .from_col = range.from_col,
                                               .tag = range.direction == PLAN_DIR_IN ? FMT_KS_IN : FMT_KS_OUT};
    }
    return CN_OK;
}

static void multi_iters_end(struct multi_state *state)
{
    struct multi_area *area = multi_area_of(state);
    for (uint32_t i = 0; i < RANGES_MAX; i++) {
        if (state->cursor[i].open) store_iter_close(&area->iter[i]);
        state->cursor[i] = (struct multi_cursor){0};
    }
}

/* Opens range i at the candidate: keys (node, type, candidate, *) and after. */
static cn_status cursor_open(struct exec_ctx *ctx, struct multi_state *state, uint32_t idx)
{
    struct multi_area *area = multi_area_of(state);
    const struct multi_range *range = &area->ranges[idx];
    if (area->adj[idx] != nullptr)
        return exec_adj_span_of(area->adj[idx], state->node[idx], &state->cursor[idx].left);
    uint8_t low[KEY_BYTES];
    uint8_t high[KEY_BYTES];
    uint32_t len = exec_key_make(low, range->tag, state->graph,
                                 (const uint64_t[]){state->node[idx], range->type, state->candidate}, 3);
    uint32_t high_len = exec_key_after_prefix(low, KEY_HEAD + 16, high);
    CN_TRY(store_iter_open(&area->iter[idx], ctx->txn, &ctx->run, range->tag, state->graph, 0, (cn_slice){low, len},
                           (cn_slice){high, high_len}, nullptr));
    state->cursor[idx] = (struct multi_cursor){.open = 1};
    return CN_OK;
}

/* The first neighbour of range i at or above the candidate; eof when none is left. */
static cn_status cursor_seek(struct multi_state *state, uint32_t idx, uint64_t *neighbour)
{
    struct multi_cursor *cursor = &state->cursor[idx];
    struct multi_area *area = multi_area_of(state);
    if (area->adj[idx] != nullptr) {
        struct exec_adj_span *left = &cursor->left;
        for (;;) {
            while (cursor->at < cursor->held) {
                uint64_t far = area->entries[idx][cursor->at].far_node;
                if (far >= state->candidate) {
                    *neighbour = far;
                    return CN_OK;
                }
                cursor->at++;
            }
            if (left->count == 0) {
                cursor->eof = 1;
                return CN_OK;
            }
            uint8_t n = left->count < MULTI_CHUNK ? (uint8_t)left->count : MULTI_CHUNK;
            CN_TRY(exec_adj_read(area->adj[idx], left->start, n, area->entries[idx]));
            left->start += n;
            left->count -= n;
            cursor->at = 0;
            cursor->held = n;
        }
    }
    for (;;) {
        while (cursor->rows != nullptr && cursor->at < cursor->rows->n) {
            cn_slice key = cursor->rows->row[cursor->at].key;
            if (key.len != KEY_BYTES) return CN_ERR_CORRUPT_PAGE;
            uint64_t far = exec_key_col(key.ptr, 2);
            if (far >= state->candidate) {
                *neighbour = far;
                return CN_OK;
            }
            cursor->at++;
        }
        cn_status status = store_iter_next_rows(&multi_area_of(state)->iter[idx], &cursor->rows);
        cursor->at = 0;
        if (status == CN_EOF) {
            cursor->eof = 1;
            cursor->rows = nullptr;
            return CN_OK;
        }
        CN_TRY(status);
    }
}

/* Whether the relationship (node, type, candidate) of a range past the first RANGES_MAX exists. */
static cn_status probe(struct exec_ctx *ctx, struct multi_state *state, uint32_t idx, uint64_t node, bool *found)
{
    struct multi_area *area = multi_area_of(state);
    const struct multi_range *range = &area->ranges[idx];
    uint8_t low[KEY_BYTES];
    uint8_t high[KEY_BYTES];
    uint32_t len =
        exec_key_make(low, range->tag, state->graph, (const uint64_t[]){node, range->type, state->candidate}, 3);
    uint32_t high_len = exec_key_after_prefix(low, len, high);
    CN_TRY(store_iter_open(&area->probe, ctx->txn, &ctx->run, range->tag, state->graph, 0, (cn_slice){low, len},
                           (cn_slice){high, high_len}, nullptr));
    const struct store_rows *rows = nullptr;
    cn_status status = store_iter_next_rows(&area->probe, &rows);
    store_iter_close(&area->probe);
    if (status == CN_EOF) {
        *found = false;
        return CN_OK;
    }
    CN_TRY(status);
    *found = rows->n > 0;
    return CN_OK;
}

static cn_status multi_row(exec_op *oper, struct multi_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const struct multi_area *area = multi_area_of(state);
    uint32_t n_seek = state->n_ranges < RANGES_MAX ? state->n_ranges : RANGES_MAX;
    uint64_t extra[MULTI_RANGES_MAX] = {0};
    for (uint32_t i = 0; i < state->n_ranges; i++) {
        uint64_t node = 0;
        val_ref value;
        uint8_t buf[FMT_INLINE_VALUE_MAX];
        CN_TRY(exec_cell_read(ctx, batch, area->ranges[i].from_col, row, buf, &value));
        if (value.tag != FMT_TAG_NODE || exec_u64_at(value.u.raw, 0) != state->graph) return CN_OK;
        node = exec_u64_at(value.u.raw, 1);
        if (i < RANGES_MAX) state->node[i] = node;
        extra[i] = node;
    }
    for (uint32_t i = 0; i < n_seek; i++)
        if (!state->cursor[i].open) CN_TRY(cursor_open(ctx, state, i));
    for (;;) {
        uint64_t high = state->candidate;
        bool agreed = true;
        for (uint32_t i = 0; i < n_seek; i++) {
            uint64_t neighbour = 0;
            CN_TRY(cursor_seek(state, i, &neighbour));
            if (state->cursor[i].eof) return CN_OK;
            if (neighbour != high) agreed = false;
            if (neighbour > high) high = neighbour;
        }
        if (!agreed) {
            state->candidate = high;
            continue;
        }
        bool found = true;
        for (uint32_t i = RANGES_MAX; i < state->n_ranges && found; i++) CN_TRY(probe(ctx, state, i, extra[i], &found));
        if (found) {
            struct exec_batch *out = exec_out(oper);
            val_ref value = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, state->candidate}, 2);
            CN_TRY(exec_row_begin_or_emit(oper, out));
            cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
            if (status == CN_OK) status = exec_batch_cell_set(ctx, out, state->to_col, &value);
            if (status != CN_OK) return exec_row_fail(oper, out, status);
            CN_TRY(exec_row_end_or_emit(oper, out));
        }
        if (state->candidate == UINT64_MAX) return CN_OK;
        state->candidate++;
    }
}

static cn_status multi_push(exec_op *oper, struct exec_batch *batch)
{
    struct multi_state *state = multi_of(oper);
    for (; state->pos < exec_live_count(batch); state->pos++) {
        if (state->adj_min_rows == 1) {
            struct multi_area *area = multi_area_of(state);
            for (uint32_t i = 0; i < state->n_ranges && i < RANGES_MAX; i++) {
                const struct multi_range *range = &area->ranges[i];
                CN_TRY(exec_adj_get(exec_op_ctx(oper), state->graph, range->tag == FMT_KS_IN, &range->type, 1,
                                    &area->probe, &area->block, &area->adj[i]));
            }
        }
        cn_status status = multi_row(oper, state, batch, exec_live_row(batch, state->pos));
        // Cursors are reopened at the kept candidate after a full batch, so no pin outlives the call.
        multi_iters_end(state);
        CN_TRY(status);
        if (state->adj_min_rows != 0) state->adj_min_rows--;
        state->candidate = 0;
    }
    state->pos = 0;
    return CN_OK;
}

static void multi_close(exec_op *oper)
{
    struct multi_state *state = multi_of(oper);
    if (state->slab.ptr == nullptr) return;
    multi_iters_end(state);
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
}

const exec_vtab exec_multiway_vtab = {multi_open,   multi_push,     nullptr,    exec_no_park,
                                      exec_no_park, exec_no_shrink, multi_close};
