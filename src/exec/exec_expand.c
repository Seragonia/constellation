#include "exec_internal.h"
#include "pc.h"
#include <stdlib.h>

/* Adjacency keys: (src, type, dst, rel_id) in KS_OUT and (dst, type, src, rel_id) in KS_IN. */
enum : uint32_t {
    KEY_HEAD = EXEC_KEY_HEAD,
    KEY_BYTES = EXEC_KEY_HEAD + 32,
    RANGES_MAX = 4,
    FAR_CACHE_AFTER = 4096, /* far label tests before the bitmap of the label's nodes is built */
    /* The cost of a row's ranges and of a page the turn waited for, in relationships read in order
     * (plan_expand.adj_after). Opening a range costs the optimizer's 16; reading a page takes about 100 microseconds,
     * against 25 nanoseconds for a relationship. */
    ADJ_SEEK_COST = 16,
    ADJ_READ_COST = 4096,
    ADJ_CHUNK = 64, /* entries read from an array at once */
    UNIQUE_MAX = PLAN_EXPAND_UNIQUE_MAX
};

uint32_t exec_expand_test_adj_after;

uint64_t exec_key_col(const uint8_t *key, uint32_t col)
{
    return base_be64(key + KEY_HEAD + 8 * (size_t)col);
}

uint32_t exec_key_make(uint8_t *out, uint16_t tag, uint64_t graph, const uint64_t *cols, uint32_t n)
{
    out[0] = (uint8_t)(tag >> 8);
    out[1] = (uint8_t)tag;
    base_put_be64(out + 2, graph);
    for (uint32_t i = 0; i < n; i++) base_put_be64(out + KEY_HEAD + (size_t)8 * i, cols[i]);
    return KEY_HEAD + 8 * n;
}

uint32_t exec_key_after_prefix(const uint8_t *prefix, uint32_t len, uint8_t *out)
{
    memcpy(out, prefix, len);
    // The bound stays inside the graph's part of the keyspace, which is one base tree: a prefix of only the tag and
    // graph, or of all-ones columns, has no upper bound, and store reads to the end of the tree.
    for (uint32_t i = len; i > KEY_HEAD; i--)
        if (++out[i - 1] != 0) return len;
    return 0;
}

/* Label programs. */

cn_status exec_labels_compile(struct exec_ctx *ctx, plan_ref expr, struct exec_label_insn *prog, uint32_t cap,
                              uint32_t *n)
{
    // Preorder with children pushed in order, then reversed at the end, is a postorder. The work stack grows down from
    // the end of prog, so the C stack does not depend on the expression's depth.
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

/* Expand and ExpandInto */

struct expand_area {
    struct store_iter iter;
    uint64_t types[EXEC_TYPES_MAX];
    struct exec_label_insn prog[EXEC_LABEL_PROG_MAX];
    bool stack[EXEC_LABEL_PROG_MAX];
    uint8_t resume[KEY_BYTES + 1];
    struct store_iter build_iter;
    struct pc_array far_bits; /* the far label's nodes, one bit each, once built */
    struct pc_array keys;
    struct exec_adj *adj[2]; /* per direction (KS_OUT, KS_IN): the statement's set, once asked for */
    struct fmt_block block;  /* the block being read by a build */
    /* Count mode: a node's matches on one side by its id, the unique columns, and the row's relationships in them. */
    struct pc_array degrees;
    struct exec_adj_cache *cache;
    const mem_slab *label_words, *key_words;
    uint64_t label_len, key_len;
    uint32_t unique[UNIQUE_MAX];
    struct exec_rel bound[UNIQUE_MAX];
};

enum : uint8_t { ADJ_NONE, ADJ_WANTED, ADJ_BUILT };
static_assert(sizeof(struct expand_area) <= MEM_SLAB_BYTES);

struct expand_state {
    mem_slab slab;
    struct exec_expr where; /* a relationship is a match only when it holds on the output row */
    uint64_t graph;
    uint64_t far_label; /* the label the far node must have, PLAN_ID_ANY when no node has it */
    uint64_t far_key, near_code;
    uint8_t far_tag, keys_built;
    uint32_t from_col, to_col, rel_col;
    uint32_t n_types; /* typed ranges; 0 with typed false is one untyped range */
    uint32_t n_prog;  /* the type test on an untyped range, 0 for none */
    uint32_t pos;
    uint32_t range; /* direction × type index of the row's next range */
    uint32_t far_tests;
    uint64_t adj_after; /* the cost of ranges after which the adjacency sets are built */
    uint64_t seeks;
    uint32_t reads, reads_seen; /* page reads the turns waited for since the first such row; the turn's count then */
    uint64_t adj_pos;           /* entries of the row's span already handled */
    uint64_t total;             /* count mode: the matches of the batch's rows so far */
    uint64_t unmatched;
    uint64_t in_range; /* and those of the range being read */
    uint32_t n_unique, n_bound;
    uint8_t count, ordered, pair, count_of;
    uint8_t cache_hit, collecting, same_label;
    uint64_t last;
    uint64_t base, loops, cache_bytes;
    uint8_t adj, in_row, fast;
    uint8_t adj_filter;  /* the sets hold every type: an entry is tested against the operator's list */
    uint8_t adj_into;    /* to-bound over a typed set: one bisection per listed type */
    uint8_t loops_twice; /* PLAN_PARAM_LOOP_TWICE: an undirected self-loop is matched from both ends */
    uint8_t direction;
    uint8_t to_bound, optional, typed, matched, resume_len, iter_open, has_where;
    uint8_t has_far, far_none, far_cache, far_built, named;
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

bool exec_expand_split(exec_op *oper, uint64_t rows)
{
    struct expand_state *state = expand_of(oper);
    struct expand_area *area = area_of(state);
    // A pair count needs every start and midpoint of the scan in one operator.
    if (state->pair) return false;
    if (area->cache == nullptr) return true;
    if (!state->collecting || rows < state->cache_bytes / sizeof(uint64_t)) return false;
    pc_array_close(&area->degrees);
    state->collecting = 0;
    atomic_store(&area->cache->busy, false);
    area->cache = nullptr;
    return true;
}

static int u64_cmp(const void *lhs, const void *rhs)
{
    uint64_t left = *(const uint64_t *)lhs;
    uint64_t right = *(const uint64_t *)rhs;
    return (left > right) - (left < right);
}

cn_status exec_types_compile(struct exec_ctx *ctx, plan_ref expr, struct exec_label_insn *prog, uint32_t *n_prog,
                             uint64_t *types, uint32_t *n_types, bool *typed)
{
    uint32_t n = 0;
    CN_TRY(exec_labels_compile(ctx, expr, prog, EXEC_LABEL_PROG_MAX, &n));
    bool plain =
        n == 1 ? prog[0].kind == PLAN_EXPR_LABEL : prog[n - 1].kind == PLAN_EXPR_OR && prog[n - 1].n_children == n - 1;
    for (uint32_t i = 0; i + 1 < n && plain; i++) plain = prog[i].kind == PLAN_EXPR_LABEL;
    *typed = plain && n <= EXEC_TYPES_MAX;
    *n_types = 0;
    *n_prog = *typed ? 0 : n;
    if (!*typed) return CN_OK;
    uint32_t found = 0;
    for (uint32_t i = 0; i < n; i++)
        if (prog[i].kind == PLAN_EXPR_LABEL && prog[i].id != PLAN_ID_ANY) types[found++] = prog[i].id;
    qsort(types, found, sizeof *types, u64_cmp);
    for (uint32_t i = 0; i < found; i++)
        if (*n_types == 0 || types[*n_types - 1] != types[i]) types[(*n_types)++] = types[i];
    return CN_OK;
}

/* The far label, given by a LABEL expression. A name or id that the dictionary lacks leaves PLAN_ID_ANY, which no node
 * has. */
static cn_status label_id(struct exec_ctx *ctx, plan_ref ref, uint64_t *out)
{
    struct plan_expr label;
    bool found = false;
    CN_TRY(exec_object_get(ctx, ref, &label, sizeof label));
    if (label.kind != PLAN_EXPR_LABEL) return CN_ERR_INTERNAL;
    uint64_t id = label.arg;
    if (id == PLAN_ID_ANY && label.aux != 0) CN_TRY(exec_name_find(ctx, label.aux, FMT_NAME_LABEL, &found, &id));
    *out = found ? id : label.arg;
    return CN_OK;
}

static cn_status far_open(struct exec_ctx *ctx, struct expand_state *state, plan_ref ref, uint8_t flags)
{
    CN_TRY(label_id(ctx, ref, &state->far_label));
    state->far_none = state->far_label == PLAN_ID_ANY;
    state->has_far = 1;
    state->far_cache = (flags & PLAN_PARAM_FAR_CACHE) != 0;
    return CN_OK;
}

/* A node scan, including one with pushed filters, visits each id once and in order. */
static cn_status ordered_open(struct exec_ctx *ctx, struct expand_state *state, const struct plan_node *node)
{
    if (state->adj != ADJ_WANTED || state->direction == PLAN_DIR_BOTH || state->n_unique || state->to_bound ||
        state->far_none || node->child_count != 1)
        return CN_OK;
    plan_ref child;
    struct plan_node input;
    CN_TRY(plan_list_get(ctx->arena, node->children, 0, &child));
    CN_TRY(exec_node_get(ctx, child, &input));
    if (input.op != PLAN_OP_SCAN || input.child_count) return CN_OK;
    struct plan_scan scan;
    CN_TRY(exec_object_get(ctx, input.params, &scan, sizeof scan));
    if (scan.element != PLAN_ELEMENT_NODE || scan.graph != state->graph || scan.out_col != state->from_col ||
        scan.count)
        return CN_OK;
    state->ordered = 1;
    struct exec_adj_cache *cache = ctx->adj_cache;
    if (!cache || !state->count || state->n_types != 1) return CN_OK;
    struct expand_area *area = area_of(state);
    struct exec_degree_key key = {.snapshot = ctx->adj_snapshot,
                                  .fold = ctx->adj_fold,
                                  .graph = state->graph,
                                  .type = area->types[0],
                                  .direction = state->direction,
                                  .label = state->far_label,
                                  .property = state->far_key,
                                  .tag = state->far_tag,
                                  .pair = state->pair + state->same_label};
    if (state->pair) {
        if (scan.predicate || scan.props || scan.prop_bounds) return CN_OK;
        if (scan.labels) {
            struct plan_expr label;
            CN_TRY(exec_object_get(ctx, scan.labels, &label, sizeof label));
            if (label.kind != PLAN_EXPR_LABEL) return CN_OK;
            CN_TRY(label_id(ctx, scan.labels, &key.start_label));
        }
    }
    if (atomic_exchange(&cache->busy, true)) return CN_OK;
    area->cache = cache;
    if (cache->degrees && !memcmp(&cache->key, &key, sizeof key)) {
        state->cache_hit = 1;
        return CN_OK;
    }
    exec_adj_cache_close(cache);
    cache->key = key;
    struct mem_stats stats;
    mem_stats_read(ctx->run.runtime, &stats);
    state->cache_bytes = stats.arena_bytes / 16;
    if (!state->pair) {
        CN_TRY(pc_array_open(&area->degrees, &ctx->run, sizeof(uint64_t), PC_HINT_GROW));
        state->collecting = 1;
    }
    return CN_OK;
}

struct degree {
    uint64_t in, out;
};

static void save_degrees(struct exec_ctx *ctx, struct expand_state *state)
{
    struct expand_area *area = area_of(state);
    struct exec_adj_cache *cache = area->cache;
    if (!cache || !pc_array_slabs(&area->degrees)) return;
    const uint64_t width = state->pair ? sizeof(struct degree) : sizeof(uint64_t);
    const uint64_t bytes = pc_array_size(&area->degrees) * width;
    if (bytes + 3 * MEM_SLAB_BYTES > state->cache_bytes) return;
    struct run_ctx *owner = &cache->owner;
    *owner = (struct run_ctx){.runtime = ctx->run.runtime, .temp = ctx->run.temp};
    if (mem_account_open(owner->runtime, 1, 1, &owner->account) != CN_OK) return;
    mem_slab home;
    if (mem_slab_get(owner->runtime, owner->account, &home) != CN_OK) {
        mem_account_close(owner->runtime, owner->account);
        return;
    }
    cache->degrees = home.ptr;
    cache->base = state->base;
    cache->loops = state->loops;
    if (!pc_array_clone_resident(cache->degrees, owner, &area->degrees)) {
        mem_slab_put(owner->runtime, owner->account, home);
        mem_account_close(owner->runtime, owner->account);
        cache->degrees = nullptr;
    }
}

/* The type and far label names are looked up when the first rows come in a statement that writes: only then may a write
 * below the Expand have created them. */
static cn_status names_open(struct exec_ctx *ctx, struct expand_state *state, const exec_op *oper)
{
    if (state->named) return CN_OK;
    struct plan_node node;
    struct plan_expand params;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    state->n_types = 0;
    state->n_prog = 0;
    struct expand_area *area = area_of(state);
    bool typed = false;
    if (params.far_label != 0) CN_TRY(far_open(ctx, state, params.far_label, params.flags));
    if (params.types != 0)
        CN_TRY(exec_types_compile(ctx, params.types, area->prog, &state->n_prog, area->types, &state->n_types, &typed));
    state->typed = typed;
    // A typed Expand whose names the database lacks has no range to read.
    if (state->typed && state->n_types == 0) state->adj = ADJ_NONE;
    CN_TRY(ordered_open(ctx, state, &node));
    state->named = 1;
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
    area_of(state)->cache = nullptr;
    if (params.where != 0) {
        if (!(params.flags & PLAN_PARAM_COUNT)) CN_TRY(exec_expr_open(&state->where, ctx, params.where));
        state->has_where = 1;
        state->far_tag = params.far_tag;
        state->far_key = params.far_key;
    }
    if (params.flags & PLAN_PARAM_COUNT) {
        uint64_t n_unique = 0;
        if (state->to_bound || (state->has_where && !state->far_tag)) return CN_ERR_INTERNAL;
        state->count_of = params.count_of;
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
    if (params.flags & PLAN_PARAM_COUNT_PAIR) {
        CN_TRY(pc_array_open(&area_of(state)->keys, &ctx->run, 8, PC_HINT_GROW));
        state->pair = 1;
        state->same_label = (params.flags & PLAN_PARAM_PAIR_SAME_LABEL) != 0;
    }
    return ctx->read_only ? names_open(ctx, state, oper) : CN_OK;
}

static uint32_t ranges_per_direction(const struct expand_state *state)
{
    return state->typed ? state->n_types : 1;
}

/* The node id in col; *live is false if the cell is not a node of the operator's graph. */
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
    // Under a Scan, rows arrive in node order, so the next range is usually in the leaf the iterator is already on.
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
    if (state->has_where && !state->keys_built && rel != nullptr && !exec_batch_row_overflow(out)) {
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

/* Count mode: the row's relationships in the unique columns; *repeat is set when two of them are the same
 * relationship. */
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

/* Takes one match of the row: an output row, or one more in count mode, unless a unique column holds the
 * relationship. */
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

/* One ordered label or property scan. Short canonical strings, including the empty string, fit in one word with a
 * nonzero length marker. Other property types keep the comparison semantics of the expression. */
static cn_status far_build(struct exec_ctx *ctx, struct expand_state *state, bool property)
{
    struct expand_area *area = area_of(state);
    struct pc_array *table = property ? &area->keys : &area->far_bits;
    uint16_t tag = property ? FMT_KS_NPROP : FMT_KS_LABEL;
    uint8_t low[KEY_BYTES], high[KEY_BYTES];
    uint64_t key = property ? state->far_key : state->far_label;
    uint32_t len = exec_key_make(low, tag, state->graph, &key, 1);
    uint32_t high_len = exec_key_after_prefix(low, len, high);
    CN_TRY(pc_array_open(table, &ctx->run, 8, PC_HINT_GROW));
    cn_status status = store_iter_open(&area->build_iter, ctx->txn, &ctx->run, tag, state->graph, 0,
                                       (cn_slice){low, len}, (cn_slice){high, high_len}, nullptr);
    bool fallback = false;
    uint64_t word = 0, bits = 0;
    if (status == CN_OK) {
        while (status == CN_OK && !fallback) {
            status = store_iter_next_block(&area->build_iter, &area->block);
            if (status == CN_OK && (area->block.key_cols != 2 || area->block.has_value != property ||
                                    !area->block.n_rows || area->block.n_rows > FMT_BLOCK_ROWS_MAX))
                status = CN_ERR_CORRUPT_PAGE;
            for (uint32_t i = 0; status == CN_OK && i < area->block.n_rows; i++) {
                uint64_t owner = area->block.columns[1][i];
                if (!exec_id_valid(owner)) {
                    status = CN_ERR_CORRUPT_PAGE;
                    break;
                }
                const struct fmt_value_ref *value = &area->block.values[i];
                if (property && state->far_tag == FMT_TAG_STRING) {
                    if (value->tag != FMT_TAG_STRING || value->body.len > 8 || !value->body.len) {
                        fallback = true;
                        break;
                    }
                    uint64_t code = 0;
                    memcpy(&code, value->body.ptr, (size_t)value->body.len);
                    code++;
                    status = pc_array_set(table, owner, &code);
                } else if (!property || value->tag == state->far_tag) {
                    if (bits && word != owner / 64) {
                        status = pc_array_set(table, word, &bits);
                        bits = 0;
                    }
                    word = owner / 64;
                    bits |= UINT64_C(1) << (owner % 64);
                }
            }
        }
        if (status == CN_EOF) status = bits ? pc_array_set(table, word, &bits) : CN_OK;
        store_iter_close(&area->build_iter);
    }
    if (fallback) state->far_tag = 0;
    if (status != CN_OK || fallback)
        pc_array_close(table);
    else if (property) {
        area->key_words = pc_array_slabs(table);
        area->key_len = pc_array_size(table);
        state->keys_built = 1;
    } else {
        area->label_words = pc_array_slabs(table);
        area->label_len = pc_array_size(table);
        state->far_built = 1;
    }
    return status;
}

/* Whether the far node has the far label: one bit once the bitmap is built, otherwise one point read, which counts
 * toward building the bitmap under far_cache. */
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
    if (state->far_cache && state->far_tests == FAR_CACHE_AFTER) return far_build(ctx, state, false);
    return CN_OK;
}

static bool type_listed(const struct expand_state *state, uint64_t type)
{
    const struct expand_area *area = area_of(state);
    for (uint32_t i = 0; i < state->n_types; i++)
        if (area->types[i] == type) return true;
    return !state->typed;
}

struct endpoint_test {
    uint64_t graph, key, near, far;
    bool equal;
};

/* A column with long strings or mixed values needs the ordinary property and equality rules. */
static cn_status endpoint_equal(struct exec_ctx *ctx, void *arg)
{
    struct endpoint_test *test = arg;
    val_ref a = exec_element(FMT_TAG_NODE, (const uint64_t[]){test->graph, test->near}, 2);
    val_ref b = exec_element(FMT_TAG_NODE, (const uint64_t[]){test->graph, test->far}, 2);
    val_ref left, right;
    int8_t tri;
    CN_TRY(exec_value_prop(ctx, &a, test->key, &left));
    CN_TRY(exec_value_prop(ctx, &b, test->key, &right));
    CN_TRY(val_equal(&left, &right, VAL_CMP_CYPHER, ctx->vals, &tri));
    test->equal = tri == 1;
    return CN_OK;
}

/* Whether the relationship that was read from tag's side at near is one of the matches for the row, before any
 * condition on the row to output. */
static cn_status entry_fits(exec_op *oper, struct expand_state *state, uint16_t tag, uint64_t near, uint64_t target,
                            const struct exec_adj_entry *entry, bool *fits)
{
    *fits = false;
    // An undirected self-loop is found in both directions: it is matched once, from KS_OUT, or twice when the plan says
    // so.
    if (tag == FMT_KS_IN && state->direction == PLAN_DIR_BOTH && !state->loops_twice && near == entry->far_node)
        return CN_OK;
    if (state->to_bound && entry->far_node != target) return CN_OK;
    if (state->adj_filter && !type_listed(state, entry->type)) return CN_OK;
    if (state->n_prog != 0 &&
        !exec_labels_match(area_of(state)->prog, state->n_prog, &entry->type, 1, area_of(state)->stack))
        return CN_OK;
    if (state->keys_built) {
        struct pc_array *keys = &area_of(state)->keys;
        if (state->far_tag == FMT_TAG_STRING) {
            uint64_t code;
            CN_TRY(pc_array_get(keys, entry->far_node, &code));
            if (!code || code != state->near_code) return CN_OK;
        } else {
            bool hit;
            CN_TRY(pc_bitmap_test(keys, entry->far_node, &hit));
            if (!hit) return CN_OK;
        }
    }
    *fits = true;
    if (state->has_far) CN_TRY(far_has(exec_op_ctx(oper), state, entry->far_node, fits));
    if (*fits && state->count && state->has_where && !state->keys_built) {
        struct endpoint_test test = {state->graph, state->far_key, near, entry->far_node, false};
        CN_TRY(exec_scratch_run(exec_op_ctx(oper), endpoint_equal, &test));
        *fits = test.equal;
    }
    return CN_OK;
}

/* The matches of one range of the row. Rows given before out filled up or a page was refused are not given again: the
 * key to go on from is saved. A count of the range starts over instead. */
static cn_status range_run(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                           uint16_t tag, uint64_t target)
{
    struct expand_area *area = area_of(state);
    for (;;) {
        const struct store_rows *rows = nullptr;
        cn_status status = store_iter_next_rows(&area->iter, &rows);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        cn_slice key = {0};
        for (uint32_t i = 0; i < rows->n; i++) {
            key = rows->row[i].key;
            CN_TRY(exec_adj_key(key));
            const uint64_t near = exec_key_col(key.ptr, 0);
            const struct exec_adj_entry entry = {exec_key_col(key.ptr, 1), exec_key_col(key.ptr, 2),
                                                 exec_key_col(key.ptr, 3)};
            bool fits = false;
            status = entry_fits(oper, state, tag, near, target, &entry, &fits);
            if (status == CN_OK && fits) status = entry_take(oper, state, batch, row, tag, near, &entry);
            if (status == CN_OK) continue;
            if (!state->count) {
                memcpy(area->resume, key.ptr, KEY_BYTES);
                state->resume_len = KEY_BYTES;
            }
            return status;
        }
        if (!state->count) state->resume_len = (uint8_t)exec_key_after_prefix(key.ptr, KEY_BYTES, area->resume);
    }
}

/* Gets the statement's set for every side the operator reads. The first operator that asks builds it; with built_only,
 * only sets that another operator has built are used. The statement writes nothing (the plan's flag), so until it ends
 * a set holds what the ranges of its snapshot would give. Without room for a set, the operator keeps its ranges. */
static cn_status adj_build(struct exec_ctx *ctx, struct expand_state *state, bool built_only)
{
    struct expand_area *area = area_of(state);
    for (uint32_t side = 0; side < 2; side++) {
        area->adj[side] = nullptr;
        if (state->direction == (side == 0 ? PLAN_DIR_IN : PLAN_DIR_OUT)) continue;
        CN_TRY(exec_adj_get(ctx, state->graph, side, area->types, state->typed ? state->n_types : 0, !built_only,
                            &area->adj[side]));
        if (area->adj[side] == nullptr) {
            if (!built_only) state->adj = ADJ_NONE;
            return CN_OK;
        }
    }
    state->adj_filter = state->typed && state->n_types > EXEC_ADJ_TYPES;
    state->adj_into = state->to_bound && state->typed && !state->adj_filter;
    if (state->has_far && state->far_cache && !state->far_none && !state->far_built)
        CN_TRY(far_build(ctx, state, false));
    state->adj = ADJ_BUILT;
    return CN_OK;
}

static uint64_t word_at(const mem_slab *words, uint64_t len, uint64_t i)
{
    const uint64_t n = MEM_SLAB_BYTES / sizeof(uint64_t);
    return i < len ? ((const uint64_t *)words[i / n].ptr)[i % n] : 0;
}

static bool resident_filter(const struct expand_state *state, const struct expand_area *area)
{
    return !state->adj_filter && !state->n_prog && state->direction != PLAN_DIR_BOTH &&
           (!state->has_far || (state->far_built && (!area->label_len || area->label_words))) &&
           (!state->keys_built || !area->key_len || area->key_words);
}

static bool resident_match(const struct expand_state *state, const struct expand_area *area, uint64_t far)
{
    const uint64_t bit = UINT64_C(1) << (far % 64);
    if (state->has_far && !(word_at(area->label_words, area->label_len, far / 64) & bit)) return false;
    if (!state->keys_built) return true;
    if (state->far_tag == FMT_TAG_STRING)
        return state->near_code && word_at(area->key_words, area->key_len, far) == state->near_code;
    return (word_at(area->key_words, area->key_len, far / 64) & bit) != 0;
}

/* Writes the fitting entries of a chunk as output rows, column by column, as many as out has room for; adj_pos moves
 * past the entries handled. CN_PENDING when out was full and has been emitted. */
static cn_status adj_rows(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                          uint32_t side, uint64_t near, const struct exec_adj_entry *chunk, uint32_t n)
{
    struct exec_batch *out = exec_out(oper);
    const uint32_t room = (uint32_t)out->capacity - out->rows;
    uint8_t kept[FMT_BLOCK_ROWS_MAX];
    uint32_t n_kept = 0, used = 0;
    if (room == 0) return exec_emit(oper);
    const struct expand_area *area = area_of(state);
    if (!chunk) {
        for (; used < n && n_kept < room; used++) {
            const uint32_t i = (uint32_t)state->adj_pos + used;
            if (resident_match(state, area, area->block.columns[2][i])) kept[n_kept++] = (uint8_t)i;
        }
    } else if (resident_filter(state, area)) {
        for (; used < n && n_kept < room; used++) {
            if (resident_match(state, area, chunk[used].far_node)) kept[n_kept++] = (uint8_t)used;
        }
    } else {
        for (; used < n && n_kept < room; used++) {
            bool fits = false;
            CN_TRY(entry_fits(oper, state, side == 0 ? FMT_KS_OUT : FMT_KS_IN, near, 0, &chunk[used], &fits));
            if (fits) kept[n_kept++] = (uint8_t)used;
        }
    }
    state->adj_pos += used;
    if (n_kept == 0) return CN_OK;
    const uint32_t first = exec_rows_repeat(batch, row, out, n_kept);
    if (state->rel_col != PLAN_COL_NONE) {
        struct exec_rel *rels = exec_col_rel(out, state->rel_col) + first;
        for (uint32_t i = 0; i < n_kept; i++) {
            const uint32_t k = kept[i];
            const uint64_t far = chunk ? chunk[k].far_node : area->block.columns[2][k];
            const uint64_t type = chunk ? chunk[k].type : area->block.columns[1][k];
            const uint64_t id = chunk ? chunk[k].rel_id : area->block.columns[3][k];
            rels[i] = (struct exec_rel){state->graph, side ? far : near, type, side ? near : far, id};
        }
        exec_rows_valid(out, state->rel_col, first, n_kept);
    }
    if (state->to_col != PLAN_COL_NONE) {
        struct exec_node *nodes = exec_col_node(out, state->to_col) + first;
        for (uint32_t i = 0; i < n_kept; i++) {
            const uint32_t k = kept[i];
            nodes[i] = (struct exec_node){state->graph, chunk ? chunk[k].far_node : area->block.columns[2][k]};
        }
        exec_rows_valid(out, state->to_col, first, n_kept);
    }
    state->matched = 1;
    return CN_OK;
}

/* The matches of the row's span on one side, from adj_pos on. type_idx is the listed type that a to-bound row reads
 * over a typed set, from the first entry of that type to the target. */
static cn_status adj_run(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row,
                         uint32_t side, uint64_t near, uint64_t target, uint32_t type_idx)
{
    struct expand_area *area = area_of(state);
    struct exec_adj *adj = area->adj[side];
    const uint16_t tag = side == 0 ? FMT_KS_OUT : FMT_KS_IN;
    struct exec_adj_span span;
    struct exec_adj_entry chunk[ADJ_CHUNK];
    uint64_t base = 0;
    exec_adj_borrow(exec_op_ctx(oper), adj);
    CN_TRY(exec_adj_span_of(exec_op_ctx(oper), adj, near, &area->build_iter, &area->block, &span));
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

/* Whether the ranges read so far have cost as much as the plan allows before the sets are built: 16 relationships per
 * seek, plus 4,096 for each page the statement's turns waited for since the first row, which is what a cold range
 * costs. */
static bool adj_due(struct exec_ctx *ctx, struct expand_state *state)
{
    uint64_t parked_ns = 0;
    uint32_t reads = 0;
    sch_turn_waits(ctx->sch, &parked_ns, &reads);
    if (state->seeks != 0) state->reads += reads < state->reads_seen ? reads : reads - state->reads_seen;
    state->reads_seen = reads;
    return state->seeks * ADJ_SEEK_COST + (uint64_t)state->reads * ADJ_READ_COST >= state->adj_after;
}

static cn_status expand_row(exec_op *oper, struct expand_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t node = 0;
    uint64_t target = 0;
    bool live = true;
    CN_TRY(node_in(ctx, state, batch, state->from_col, row, &node, &live));
    if (live && state->to_bound) CN_TRY(node_in(ctx, state, batch, state->to_col, row, &target, &live));
    if (live && state->keys_built && state->far_tag == FMT_TAG_STRING)
        CN_TRY(pc_array_get(&area_of(state)->keys, node, &state->near_code));
    // Reuse a set immediately. Only start memoizing new sources after the range threshold.
    if (!state->in_row && state->adj == ADJ_WANTED) {
        const bool due = adj_due(ctx, state);
        if (due || state->seeks == 0) CN_TRY(adj_build(ctx, state, !due));
        state->seeks++;
    }
    if (state->count && !state->in_row) {
        bool repeat = false;
        CN_TRY(bound_read(ctx, state, batch, row, &repeat));
        if (repeat || !live) {
            state->unmatched += state->optional;
            return CN_OK;
        }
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
            // A range that is read again after a wait starts over, and so does its count.
            state->in_range = 0;
            CN_TRY(range_open(ctx, state, tag, node, target));
            CN_TRY(range_run(oper, state, batch, row, tag, target));
            state->resume_len = 0;
        }
        if (state->count && state->in_range) {
            state->total += state->count_of == PLAN_COUNT_SOURCES ? !state->matched : state->in_range;
            state->matched = 1;
        }
        state->in_range = 0;
    }
    if (state->optional && !state->matched) {
        if (state->count)
            state->unmatched++;
        else
            CN_TRY(emit_match(oper, state, batch, row, nullptr, nullptr));
    }
    state->range = 0;
    state->matched = 0;
    state->in_row = 0;
    return CN_OK;
}

/* The counts so far, per row of the batch behind the columns of the row at pos. */
static cn_status emit_total(exec_op *oper, struct expand_state *state, struct exec_batch *batch)
{
    if (state->total || state->unmatched) {
        struct exec_batch *out = exec_out(oper);
        val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(state->total + state->unmatched)};
        CN_TRY(exec_row_begin_or_emit(oper, out));
        cn_status status = CN_OK;
        if (state->count_of == PLAN_COUNT_PER_ROW)
            status = exec_copy_cells(exec_op_ctx(oper), batch, exec_live_row(batch, state->pos), out, 0);
        if (status == CN_OK) status = exec_batch_cell_set(exec_op_ctx(oper), out, state->to_col, &total);
        if (status == CN_OK && state->optional) {
            total.u.i = (int64_t)state->total;
            status = exec_batch_cell_set(exec_op_ctx(oper), out, state->to_col + 1, &total);
        }
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
        state->total = 0;
        state->unmatched = 0;
    }
    return CN_OK;
}

static cn_status open_run(struct exec_ctx *ctx, struct expand_state *state, uint64_t first, uint64_t last,
                          struct bt_pred *pred, uint8_t *type)
{
    struct expand_area *area = area_of(state);
    const uint16_t tag = state->direction == PLAN_DIR_IN ? FMT_KS_IN : FMT_KS_OUT;
    uint8_t low[KEY_BYTES], high[KEY_BYTES];
    uint32_t len = exec_key_make(low, tag, state->graph, &first, first != 0);
    uint32_t end = 0;
    if (last) {
        uint64_t after = last + 1;
        end = exec_key_make(high, tag, state->graph, &after, 1);
    }
    if (state->n_types == 1) base_put_be64(type, area->types[0]);
    *pred = (struct bt_pred){.column = 1, .low = {type, 8}, .high = {type, 8}};
    const cn_slice from = state->resume_len ? (cn_slice){area->resume, state->resume_len} : (cn_slice){low, len};
    CN_TRY(store_iter_open(&area->iter, ctx->txn, &ctx->run, tag, state->graph, 0, from, (cn_slice){high, end},
                           state->n_types == 1 ? pred : nullptr));
    state->iter_open = 1;
    return CN_OK;
}

static void count_add(struct expand_state *state, uint64_t count)
{
    state->total += state->count_of == PLAN_COUNT_SOURCES ? count != 0 : count;
    state->unmatched += state->optional && !count;
}

/* A cached zero is an unvisited source. A degree of zero is stored as one. */
static cn_status cached_counts(exec_op *oper, struct expand_state *state, struct exec_batch *batch,
                               const struct exec_node *nodes)
{
    struct exec_adj_cache *cache = area_of(state)->cache;
    const mem_slab *slabs = pc_array_slabs(cache->degrees);
    const uint64_t n = pc_array_size(cache->degrees);
    const uint16_t *sel = batch->has_sel ? exec_batch_sel(batch) : nullptr;
    const uint32_t rows = exec_live_count(batch);
    for (; state->pos < rows; state->pos++) {
        const uint64_t node = nodes[sel ? sel[state->pos] : state->pos].id;
        const uint64_t value = word_at(slabs, n, node - cache->base);
        if (!value) break;
        count_add(state, value - 1);
        if (state->count_of == PLAN_COUNT_PER_ROW) CN_TRY(emit_total(oper, state, batch));
    }
    return CN_OK;
}

/* An ordered run goes on at the edge at of its block, or after it. */
static void edge_resume(struct expand_state *state, uint16_t tag, uint32_t at, bool after)
{
    struct expand_area *area = area_of(state);
    uint64_t cols[4];
    uint8_t key[KEY_BYTES];
    for (uint32_t i = 0; i < 4; i++) cols[i] = area->block.columns[i][at];
    const uint32_t len = exec_key_make(after ? key : area->resume, tag, state->graph, cols, 4);
    state->resume_len = (uint8_t)(after ? exec_key_after_prefix(key, len, area->resume) : len);
}

/* Merges one ordered batch with its interval. The next key is kept across a full output batch, but never a pin. */
static cn_status ordered_push(exec_op *oper, struct expand_state *state, struct exec_batch *batch)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct expand_area *area = area_of(state);
    const struct exec_node *nodes = exec_col_node(batch, state->from_col);
    const uint32_t n = exec_live_count(batch);
    if (state->cache_hit) CN_TRY(cached_counts(oper, state, batch, nodes));
    if (state->pos == n) return CN_OK;
    if (state->far_tag && !state->keys_built) CN_TRY(far_build(ctx, state, true));
    if (state->has_far && !state->far_built) CN_TRY(far_build(ctx, state, false));
    const bool resident = resident_filter(state, area) && (!state->has_where || state->keys_built);
    const uint64_t first = nodes[exec_live_row(batch, state->pos)].id;
    const uint64_t last = nodes[exec_live_row(batch, n - 1)].id;
    if (!exec_id_valid(first) || !exec_id_valid(last)) return CN_ERR_CORRUPT_PAGE;
    if (state->collecting && !state->base) state->base = first;
    if (state->collecting && last - state->base >= state->cache_bytes / sizeof(uint64_t)) {
        pc_array_close(&area->degrees);
        state->collecting = 0;
    }
    struct bt_pred pred;
    uint8_t type[8];
    CN_TRY(open_run(ctx, state, first, last, &pred, type));
    struct fmt_block *block = &area->block;
    uint32_t at = 0;
    block->n_rows = 0;
    bool eof = false;
    const uint32_t side = state->direction == PLAN_DIR_IN;
    const uint16_t tag = side ? FMT_KS_IN : FMT_KS_OUT;
    for (; state->pos < n; state->pos++) {
        const uint32_t row = exec_live_row(batch, state->pos);
        const uint64_t node = nodes[row].id;
        if (node < first || node > last) return CN_ERR_CORRUPT_PAGE;
        if (state->far_tag == FMT_TAG_STRING) {
            if (area->key_words)
                state->near_code = word_at(area->key_words, area->key_len, node);
            else
                CN_TRY(pc_array_get(&area->keys, node, &state->near_code));
        }
        uint64_t count = 0;
        while (!eof) {
            if (at == block->n_rows) {
                if (at != 0 && !state->count) edge_resume(state, tag, at - 1, true);
                cn_status status = exec_adj_block(ctx, &area->iter, block);
                if (status == CN_EOF) {
                    eof = true;
                    break;
                }
                CN_TRY(status);
                at = 0;
            }
            if (block->columns[0][at] > node) break;
            const uint64_t edge_type = block->columns[1][at];
            if (block->columns[0][at] < node || (state->typed && !type_listed(state, edge_type))) {
                at++;
                continue;
            }
            if (state->count && resident) {
                do {
                    count +=
                        (!state->has_far && !state->keys_built) || resident_match(state, area, block->columns[2][at]);
                    at++;
                } while (at < block->n_rows && block->columns[0][at] == node && block->columns[1][at] == edge_type);
                continue;
            }
            const struct exec_adj_entry entry = {edge_type, block->columns[2][at], block->columns[3][at]};
            cn_status status = CN_OK;
            if (state->fast && resident) {
                uint32_t end = at + 1;
                while (end < block->n_rows && block->columns[0][end] == node && block->columns[1][end] == entry.type)
                    end++;
                state->adj_pos = at;
                status = adj_rows(oper, state, batch, row, side, node, nullptr, end - at);
                at = (uint32_t)state->adj_pos;
            } else {
                bool fits = false;
                status = entry_fits(oper, state, tag, node, 0, &entry, &fits);
                if (fits && state->count)
                    count++;
                else if (fits && status == CN_OK)
                    status = entry_emit(oper, state, batch, row, tag, node, &entry);
                at += status == CN_OK;
            }
            if (status != CN_OK && !state->count) edge_resume(state, tag, at, false);
            CN_TRY(status);
        }
        if (state->count) {
            if (state->collecting) {
                uint64_t encoded = count + 1;
                CN_TRY(pc_array_set(&area->degrees, node - state->base, &encoded));
            }
            count_add(state, count);
        } else if (state->optional && !state->matched) {
            CN_TRY(emit_match(oper, state, batch, row, nullptr, nullptr));
        }
        state->matched = 0;
        state->resume_len = 0;
        if (state->count_of == PLAN_COUNT_PER_ROW) CN_TRY(emit_total(oper, state, batch));
    }
    return CN_OK;
}

/* Each qualifying edge completes the paths whose other half has already been seen. The paged path updates one side at a
 * time and discounts the current loop. */
static cn_status pair_count(struct exec_ctx *ctx, struct expand_state *state)
{
    struct expand_area *area = area_of(state);
    const uint64_t per = MEM_SLAB_BYTES / sizeof(struct degree);
    if (state->cache_hit) {
        struct pc_array *table = area->cache->degrees;
        const mem_slab *slabs = pc_array_slabs(table);
        const uint64_t n = pc_array_size(table);
        for (uint64_t i = 0; i < n; i++) {
            const struct degree *d = slabs[i / per].ptr;
            state->total += d[i % per].in * d[i % per].out;
        }
        state->total -= area->cache->loops;
        return CN_OK;
    }
    if (state->same_label && state->last < state->base) return CN_ERR_CORRUPT_PAGE;
    if (state->has_far && !state->same_label && !state->far_built) CN_TRY(far_build(ctx, state, false));
    CN_TRY(pc_array_open(&area->degrees, &ctx->run, sizeof(struct degree), PC_HINT_GROW));
    state->collecting = 1;
    struct bt_pred pred;
    uint8_t type[8];
    CN_TRY(open_run(ctx, state, state->base, state->last, &pred, type));
    const mem_slab *starts = pc_array_slabs(&area->keys);
    const uint64_t len = pc_array_size(&area->keys);
    const uint64_t width = state->same_label ? state->last - state->base + 1 : len * 64;
    if (starts && width <= state->cache_bytes / sizeof(struct degree)) {
        const struct degree zero = {0};
        CN_TRY(pc_array_set(&area->degrees, width - 1, &zero));
    }
    struct fmt_block *block = &area->block;
    for (;;) {
        cn_status status = exec_adj_block(ctx, &area->iter, block);
        if (status == CN_EOF) break;
        CN_TRY(status);
        const mem_slab *slabs = pc_array_slabs(&area->degrees);
        const uint64_t size = pc_array_size(&area->degrees);
        for (uint32_t i = 0; i < block->n_rows; i++) {
            if (block->columns[1][i] != area->types[0]) continue;
            uint64_t a = block->columns[0][i], b = block->columns[2][i];
            bool start, end = true;
            if (starts)
                start = (word_at(starts, len, a / 64) >> (a % 64)) & 1;
            else
                CN_TRY(pc_bitmap_test(&area->keys, a, &start));
            if (state->same_label) {
                if (!start || a < state->base || a > state->last || b < state->base || b > state->last) continue;
                if (starts)
                    end = (word_at(starts, len, b / 64) >> (b % 64)) & 1;
                else
                    CN_TRY(pc_bitmap_test(&area->keys, b, &end));
                if (!end) continue;
                a -= state->base;
                b -= state->base;
            } else if (state->has_far) {
                if (area->label_words)
                    end = (word_at(area->label_words, area->label_len, b / 64) >> (b % 64)) & 1;
                else
                    CN_TRY(pc_bitmap_test(&area->far_bits, b, &end));
            }
            if (!start && !end) continue;
            uint64_t add = 0;
            if (slabs && a < size && b < size) {
                struct degree *left = (struct degree *)slabs[a / per].ptr + a % per;
                struct degree *right = (struct degree *)slabs[b / per].ptr + b % per;
                add = (start ? right->out : 0) + (end ? left->in : 0);
                right->in += start;
                left->out += end;
                state->loops += start && end && a == b;
            } else {
                slabs = nullptr;
                if (start) {
                    struct degree d;
                    CN_TRY(pc_array_get(&area->degrees, b, &d));
                    add = d.out;
                    d.in++;
                    CN_TRY(pc_array_set(&area->degrees, b, &d));
                }
                if (end) {
                    struct degree d;
                    CN_TRY(pc_array_get(&area->degrees, a, &d));
                    bool loop = start && a == b;
                    add += d.in - loop;
                    state->loops += loop;
                    d.out++;
                    CN_TRY(pc_array_set(&area->degrees, a, &d));
                }
            }
            if (add > INT64_MAX - state->total)
                return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
            state->total += add;
        }
    }
    return CN_OK;
}

static cn_status expand_push(exec_op *oper, struct exec_batch *batch)
{
    struct expand_state *state = expand_of(oper);
    struct exec_batch *out = exec_out(oper);
    cn_status status = CN_OK;
    CN_TRY(names_open(exec_op_ctx(oper), state, oper));
    if (state->pair) {
        if (state->cache_hit) return CN_OK;
        for (; state->pos < exec_live_count(batch); state->pos++) {
            bool live = true;
            uint64_t node = 0;
            CN_TRY(node_in(exec_op_ctx(oper), state, batch, state->from_col, exec_live_row(batch, state->pos), &node,
                           &live));
            if (live) {
                if (!exec_id_valid(node)) return CN_ERR_CORRUPT_PAGE;
                if (state->same_label) {
                    if (!state->base) state->base = node;
                    state->last = node;
                }
                CN_TRY(pc_bitmap_set(&area_of(state)->keys, node));
            }
        }
        state->pos = 0;
        return CN_OK;
    }
    state->fast = !state->count && (!state->has_where || state->keys_built) && !state->to_bound &&
                  exec_batch_fixed_prefix(batch, out) &&
                  (state->rel_col == PLAN_COL_NONE || exec_col_kind_of(out, state->rel_col) == EXEC_COL_REL) &&
                  (state->to_col == PLAN_COL_NONE || exec_col_kind_of(out, state->to_col) == EXEC_COL_NODE);
    const bool per_row = state->count_of == PLAN_COUNT_PER_ROW;
    if (per_row && !state->in_row && (state->total || state->unmatched)) { // counted, but the output was full
        CN_TRY(emit_total(oper, state, batch));
        state->pos++;
    }
    if (state->ordered && exec_col_kind_of(batch, state->from_col) == EXEC_COL_NODE &&
        !exec_col_flags_of(batch, state->from_col)) {
        status = ordered_push(oper, state, batch);
        iter_end(state);
        CN_TRY(status);
        if (!per_row) CN_TRY(emit_total(oper, state, batch));
        state->pos = 0;
        return CN_OK;
    }
    if (state->far_tag && !state->keys_built && (state->count || exec_live_count(batch) >= ADJ_CHUNK))
        CN_TRY(far_build(exec_op_ctx(oper), state, true));
    while (status == CN_OK && state->pos < exec_live_count(batch)) {
        status = expand_row(oper, state, batch, exec_live_row(batch, state->pos));
        if (status == CN_OK && per_row) status = emit_total(oper, state, batch);
        if (status == CN_OK) state->pos++;
    }
    // The iterator serves the whole batch and is closed here, so no pin outlives the call.
    iter_end(state);
    CN_TRY(status);
    if (!per_row) CN_TRY(emit_total(oper, state, batch));
    state->pos = 0;
    return CN_OK;
}

static cn_status expand_finish(exec_op *oper)
{
    struct expand_state *state = expand_of(oper);
    struct expand_area *area = area_of(state);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(names_open(ctx, state, oper));
    if (state->pair == 1 && !state->far_none && state->n_types && (state->cache_hit || pc_array_size(&area->keys))) {
        cn_status status = pair_count(ctx, state);
        iter_end(state);
        CN_TRY(status);
        state->pair = 2;
    }
    if (state->collecting) {
        save_degrees(ctx, state);
        pc_array_close(&area->degrees);
        state->collecting = 0;
    }
    if (state->count_of != PLAN_COUNT_PER_ROW) CN_TRY(emit_total(oper, state, nullptr));
    return CN_EOF;
}

static void expand_close(exec_op *oper)
{
    struct expand_state *state = expand_of(oper);
    if (state->slab.ptr == nullptr) return;
    iter_end(state);
    if (state->far_built) pc_array_close(&area_of(state)->far_bits);
    if (state->keys_built || state->pair) pc_array_close(&area_of(state)->keys);
    state->far_built = 0;
    state->adj = ADJ_NONE;
    if (state->collecting) pc_array_close(&area_of(state)->degrees);
    if (area_of(state)->cache) atomic_store(&area_of(state)->cache->busy, false);
    if (state->has_where && !state->count) exec_expr_close(&state->where);
    state->has_where = 0;
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
}

const exec_vtab exec_expand_vtab = {expand_open, expand_push, expand_finish, exec_no_park, exec_no_park, expand_close};

/* MultiwayExpand: the neighbours common to up to RANGES_MAX sorted ranges, each of one type and direction, found by
 * leapfrog intersection. A node bound from more ranges is checked against the remaining ones by a point probe. */

struct multi_range {
    uint64_t type;
    uint32_t from_col;
    uint16_t tag;
    uint8_t pad[2];
};

enum : uint32_t { MULTI_RANGES_MAX = 64, MULTI_CHUNK = 16, MULTI_MARKS = 8192 };

struct multi_area {
    struct store_iter iter[RANGES_MAX];
    struct store_iter probe;
    struct multi_range ranges[MULTI_RANGES_MAX];
    struct fmt_block block;
    struct exec_adj *adj[RANGES_MAX];
    struct exec_adj_entry entries[RANGES_MAX][MULTI_CHUNK];
    struct pc_array labels;
    uint64_t marks[MULTI_MARKS / 64]; /* the neighbours, modulo MULTI_MARKS, in the list of range marked - 1 */
};
static_assert(sizeof(struct multi_area) <= MEM_SLAB_BYTES);

struct multi_cursor {
    const struct store_rows *rows;
    struct exec_adj_span left;
    uint32_t at;
    uint8_t open, eof, held;
    const struct exec_adj_entry *view; /* what is left of the list, when it lies in one slab */
};

struct multi_state {
    mem_slab slab;
    uint64_t graph;
    uint64_t candidate; /* the smallest neighbour id not yet decided for the row */
    struct multi_cursor cursor[RANGES_MAX];
    uint64_t node[RANGES_MAX];
    uint64_t last[2]; /* the nodes of multi_pair's last row */
    uint32_t marked;
    uint32_t to_col;
    uint32_t n_ranges;
    uint32_t pos;
    uint64_t adj_min_rows;
    uint64_t label;
    bool has_label;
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
    if (params.far_label) {
        CN_TRY(label_id(ctx, params.far_label, &state->label));
        CN_TRY(pc_array_open(&area->labels, &ctx->run, 1, PC_HINT_GROW));
        state->has_label = true;
    }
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

/* Opens range i at the candidate: the keys from (node, type, candidate, *) onward. */
static cn_status cursor_open(struct exec_ctx *ctx, struct multi_state *state, uint32_t idx)
{
    struct multi_area *area = multi_area_of(state);
    const struct multi_range *range = &area->ranges[idx];
    if (area->adj[idx] != nullptr)
        return exec_adj_span_of(ctx, area->adj[idx], state->node[idx], &area->probe, &area->block,
                                &state->cursor[idx].left);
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

/* The first neighbour of range i at or above the candidate; eof is set when none is left. */
static cn_status cursor_seek(struct multi_state *state, uint32_t idx, uint64_t *neighbour)
{
    struct multi_cursor *cursor = &state->cursor[idx];
    struct multi_area *area = multi_area_of(state);
    if (area->adj[idx] != nullptr) {
        struct exec_adj_span *left = &cursor->left;
        if (cursor->view != nullptr) {
            const struct exec_adj_entry *const end = cursor->view + left->count;
            const struct exec_adj_entry *at = cursor->view;
            while (at < end && at->far_node < state->candidate) at++;
            left->count = (uint64_t)(end - at);
            cursor->view = at;
            cursor->eof = at == end;
            if (at < end) *neighbour = at->far_node;
            return CN_OK;
        }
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
            CN_TRY(exec_adj_key(key));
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

/* Whether the relationship (node, type, candidate) exists for a range beyond the first RANGES_MAX. */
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
    if (status == CN_OK) status = rows->n ? exec_adj_key(rows->row[0].key) : CN_ERR_CORRUPT_PAGE;
    store_iter_close(&area->probe);
    if (status == CN_EOF) {
        *found = false;
        return CN_OK;
    }
    CN_TRY(status);
    *found = true;
    return CN_OK;
}

/* The candidate is a neighbour on every range, so it gives a row if it has the label. */
static cn_status multi_emit(exec_op *oper, struct multi_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->has_label) {
        uint8_t hit = 0;
        struct pc_array *labels = &multi_area_of(state)->labels;
        CN_TRY(pc_array_get(labels, state->candidate, &hit));
        if (hit == 0) {
            bool found = false;
            CN_TRY(store_node_has_label(ctx->txn, state->graph, state->candidate, state->label, &found));
            hit = found ? 1 : 2;
            CN_TRY(pc_array_set(labels, state->candidate, &hit));
        }
        if (hit != 1) return CN_OK;
    }
    struct exec_batch *out = exec_out(oper);
    val_ref value = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, state->candidate}, 2);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
    if (status == CN_OK) status = exec_batch_cell_set(ctx, out, state->to_col, &value);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* Whether the two lists can share a neighbour. The rows of a cycle come in runs that keep one of the two nodes: the
 * list of that node is marked once, and the other list of each row is tested against the marks. */
static bool multi_may_meet(struct multi_state *state)
{
    const uint32_t kept = state->node[0] == state->last[0] ? 0 : state->node[1] == state->last[1] ? 1 : 2;
    memcpy(state->last, state->node, sizeof state->last);
    if (kept == 2) {
        state->marked = 0;
        return true;
    }
    uint64_t *marks = multi_area_of(state)->marks;
    if (state->marked != kept + 1) {
        memset(marks, 0, MULTI_MARKS / 8);
        const struct multi_cursor *list = &state->cursor[kept];
        for (uint64_t i = 0; i < list->left.count; i++) {
            const uint64_t mark = list->view[i].far_node % MULTI_MARKS;
            marks[mark / 64] |= UINT64_C(1) << (mark % 64);
        }
        state->marked = kept + 1;
    }
    const struct multi_cursor *other = &state->cursor[1 - kept];
    uint64_t hit = 0;
    for (uint64_t i = 0; i < other->left.count; i++) {
        const uint64_t mark = other->view[i].far_node % MULTI_MARKS;
        hit |= marks[mark / 64] >> (mark % 64);
    }
    return hit & 1;
}

/* The neighbours that two lists share, when both lists are in memory. */
static cn_status multi_pair(exec_op *oper, struct multi_state *state, const struct exec_batch *batch, uint32_t row)
{
    if (!multi_may_meet(state)) return CN_OK;
    const struct exec_adj_entry *left = state->cursor[0].view, *right = state->cursor[1].view;
    const struct exec_adj_entry *const left_end = left + state->cursor[0].left.count;
    const struct exec_adj_entry *const right_end = right + state->cursor[1].left.count;
    while (left < left_end && right < right_end) {
        const uint64_t lhs = left->far_node, rhs = right->far_node;
        if (lhs == rhs && lhs >= state->candidate) {
            state->candidate = lhs;
            CN_TRY(multi_emit(oper, state, batch, row));
            state->candidate++;
        }
        left += lhs <= rhs;
        right += rhs <= lhs;
    }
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
    // Done once every list has been read, because reading one can move the others.
    for (uint32_t i = 0; i < n_seek; i++) {
        struct multi_cursor *cursor = &state->cursor[i];
        if (area->adj[i] != nullptr && cursor->left.count != 0 && cursor->view == nullptr && cursor->held == 0)
            cursor->view = pc_array_view(&area->adj[i]->entries, cursor->left.start, cursor->left.count);
    }
    if (state->n_ranges == 2 && state->cursor[0].view != nullptr && state->cursor[1].view != nullptr)
        return multi_pair(oper, state, batch, row);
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
        if (found) CN_TRY(multi_emit(oper, state, batch, row));
        if (state->candidate == UINT64_MAX) return CN_OK;
        state->candidate++;
    }
}

static cn_status multi_push(exec_op *oper, struct exec_batch *batch)
{
    struct multi_state *state = multi_of(oper);
    struct multi_area *area = multi_area_of(state);
    for (; state->pos < exec_live_count(batch); state->pos++) {
        if (state->adj_min_rows == 1) {
            for (uint32_t i = 0; i < state->n_ranges && i < RANGES_MAX; i++) {
                const struct multi_range *range = &area->ranges[i];
                CN_TRY(exec_adj_get(exec_op_ctx(oper), state->graph, range->tag == FMT_KS_IN, &range->type, 1, true,
                                    &area->adj[i]));
            }
        }
        // Switch only between rows. Random probes of spilled edge lists can cost one temp read per input.
        for (uint32_t i = 0; i < state->n_ranges && i < RANGES_MAX; i++) {
            struct exec_adj *adj = area->adj[i];
            if (adj == nullptr || adj->full) continue;
            exec_adj_borrow(exec_op_ctx(oper), adj);
            if (!exec_adj_entries_resident(adj)) area->adj[i] = nullptr;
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
    if (state->has_label) pc_array_close(&multi_area_of(state)->labels);
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
}

const exec_vtab exec_multiway_vtab = {multi_open, multi_push, nullptr, exec_no_park, exec_no_park, multi_close};
