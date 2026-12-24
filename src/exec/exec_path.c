#include "exec_internal.h"
#include "pc.h"

/* PathSearch: for each input row, a search over (node, automaton state) pairs of the graph or, under a SPARQL plan, of
 * the quads. A breadth-first search with predecessor edges serves reachability, the shortest selectors and the WALK k
 * selectors. When a walk that it rebuilds breaks the mode, the end of that walk goes to a length-ordered depth-first
 * search, which also serves the selectors where the history of a path matters. ALL is a plain depth-first search. Every
 * structure that grows with the graph or the paths is a paged container. */

enum : uint32_t {
    KEY_BYTES = EXEC_KEY_HEAD + 32,
    TERM_BYTES = FMT_INLINE_VALUE_MAX + 64,
    NODE_RAW = 16,
    REL_RAW = 40,
    CANCEL_STEPS = 1024,
    SIDE_DEPTH = 64,
};
enum : uint64_t { NONE = UINT64_MAX, START_ABSENT = UINT64_MAX, TARGET_ABSENT = UINT64_MAX - 1 };
enum : uint8_t { G_DEFAULT = 1, G_NAMED, G_LISTED, G_ONE, G_NONE };
enum : uint64_t { SET_GRAPH = 1, SET_TYPES = 2 };
enum : uint8_t { P_INIT = 0, P_BFS, P_ACCEPTS, P_DFS };
enum : uint8_t { END_KNOWN = 1, END_COMPLETE = 2 };

/* One automaton move; next chains the moves that leave the same state. */
struct move_def {
    uint32_t from, to;
    uint32_t rel_binding;
    uint32_t pred, row_pred; /* expression index + 1, 0 for none */
    uint8_t direction;
    uint8_t pad[3];
    uint64_t next; /* move index + 1 */
    plan_ref types;
    plan_ref node_bindings;
};

/* A path element: the node (or term) reached and the state after the move, with the relationship that the move took. */
struct step {
    uint64_t node;
    uint64_t src, type, dst, rel_id; /* quads: s, p, o, g */
    uint32_t state;
    uint32_t move; /* move index + 1, 0 at the start */
    uint8_t has_rel, reversed;
    uint8_t pad[6];
};

/* Where an adjacency walk resumes: the range, and the key after the last one taken. */
struct adj_cursor {
    uint32_t range;
    uint8_t key_len;
    uint8_t key[KEY_BYTES + 1];
    uint8_t pad[2];
};

/* A depth-first frame; the backward walk over the predecessor edges uses pair, level and edge. */
struct frame {
    struct step step;
    uint64_t len;  /* relationships so far */
    uint64_t move; /* the move being walked, index + 1 */
    uint64_t pair, level, edge;
    struct adj_cursor cur;
    uint8_t entered;
    uint8_t pad[7];
};

struct pair {
    uint64_t node;
    uint32_t state;
    uint32_t n_levels;
    uint64_t last_level;
    uint64_t edges; /* head edge index + 1 */
};

/* A predecessor edge into a pair at level, coming from pair from. */
struct edge {
    uint64_t from, level, next;
    uint64_t src, type, dst, rel_id;
    uint32_t move;
    uint8_t has_rel, reversed;
    uint8_t pad[2];
};

struct qent {
    uint64_t pair, level;
};

struct end_rec {
    uint64_t node, best, count, lengths, last_len, first_best;
    uint32_t flags;
    uint32_t pad;
};

/* Open addressing over a paged array. Slots of an older generation count as empty, so a new row needs no clearing. */
struct hslot {
    uint64_t key1, key2, id1, gen;
};
struct htab {
    struct pc_array slots;
    uint64_t cap, count;
};

/* The handles of the paged containers come first: a park keeps them, up to iter, and rebuilds the rest. */
struct path_area {
    struct pc_array moves, heads, accept, pairs, edges, queue, accepts, ends, frames, bframes, keys;
    struct htab pair_tab, end_tab, excl_tab, set_tab, dup_tab, side_tab, side_ids, walk_tab, walk_ids;
    struct store_iter iter;
    struct exec_label_insn prog[EXEC_LABEL_PROG_MAX];
    bool stack[EXEC_LABEL_PROG_MAX];
    uint64_t types[EXEC_TYPES_MAX];
    struct exec_col_def defs[EXEC_COLS_MAX];
    uint8_t terms[3][TERM_BYTES];
    uint8_t value[FMT_INLINE_VALUE_MAX + 64];
    struct lob_writer lob;
    struct val_items items;
};
static_assert(sizeof(struct path_area) <= MEM_SLAB_BYTES);
enum : uint32_t { KEPT_BYTES = offsetof(struct path_area, iter), N_ARRAYS = 20 };

struct path_state {
    mem_slab slab, eval_slab;
    struct exec_batch *input; /* the batch push runs over */
    const struct store_rows *rows;
    plan_ref exprs; /* compiled: move predicates, then the path predicate, then graph_expr */
    plan_ref bindings, bound_rels, types_ref;
    struct exec_inline *inl; /* the path predicate's subqueries */
    uint64_t graph, row_graph, k, gen, start, target, round, n_pairs, n_edges, n_queue, n_accepts, n_ends, ai, n_open,
        depth, n_key_words, side_gen, walk_gen, min_hops, max_hops;
    uint64_t given; /* paths of the row given */
    uint64_t skip;  /* those of them that a search begun again has yet to pass */
    uint32_t from_col, to_col, path_col, n_out, n_bind, n_moves, path_pred, graph_pred;
    uint32_t pos, row, row_at, n_types, n_prog;
    uint8_t mode, selector, to_bound, rdf, phase, live, types_ready, typed, negated, graph_mode, graph_any;
    uint8_t all_edges, need_edges, known, reached, bfs_k_walk, ambiguous, parked, side_on;
    uint8_t iter_kept; /* the iterator is open between ranges of one push */
    uint8_t end_pred;  /* the path predicate is a test of the end */
    uint16_t iter_tag;
    uint8_t image[TMP_SAVED_BYTES];
};
static_assert(sizeof(struct path_state) <= sizeof(((exec_op *)nullptr)->priv));

static struct path_state *path_of(exec_op *oper)
{
    return (struct path_state *)(void *)oper->priv;
}

static struct path_area *area_of(const struct path_state *state)
{
    return (struct path_area *)state->slab.ptr;
}

static struct exec_batch *eval_of(const struct path_state *state)
{
    return (struct exec_batch *)state->eval_slab.ptr;
}

static void arrays_of(struct path_area *area, struct pc_array *out[N_ARRAYS])
{
    struct pc_array *const arrays[N_ARRAYS] = {
        &area->moves,          &area->heads,          &area->accept,         &area->pairs,
        &area->edges,          &area->queue,          &area->accepts,        &area->ends,
        &area->frames,         &area->bframes,        &area->pair_tab.slots, &area->end_tab.slots,
        &area->excl_tab.slots, &area->set_tab.slots,  &area->dup_tab.slots,  &area->keys,
        &area->side_tab.slots, &area->walk_tab.slots, &area->side_ids.slots, &area->walk_ids.slots};
    for (uint32_t i = 0; i < N_ARRAYS; i++) out[i] = arrays[i];
}

/* Hash tables. */

static uint64_t mix(uint64_t key1, uint64_t key2)
{
    uint64_t hash = key1 * 0x9E3779B97F4A7C15ull ^ (key2 + 0x632BE59BD9B4E019ull + (key1 << 6) + (key1 >> 2));
    hash ^= hash >> 33;
    hash *= 0xFF51AFD7ED558CCDull;
    hash ^= hash >> 33;
    hash *= 0xC4CEB9FE1A85EC53ull;
    return hash ^ (hash >> 33);
}

static cn_status h_open(struct run_ctx *run, struct htab *tab)
{
    tab->cap = 1024;
    tab->count = 0;
    return pc_array_open(&tab->slots, run, sizeof(struct hslot), PC_HINT_GROW);
}

/* The slot of (key1, key2): either found, with its id, or the empty slot where it goes. */
static cn_status h_find(struct htab *tab, uint64_t gen, uint64_t key1, uint64_t key2, uint64_t *slot, uint64_t *id)
{
    *id = NONE;
    for (uint64_t at = mix(key1, key2) & (tab->cap - 1);; at = (at + 1) & (tab->cap - 1)) {
        struct hslot entry;
        CN_TRY(pc_array_get(&tab->slots, at, &entry));
        if (entry.gen != gen) {
            *slot = at;
            return CN_OK;
        }
        if (entry.key1 == key1 && entry.key2 == key2) {
            *slot = at;
            *id = entry.id1 - 1;
            return CN_OK;
        }
    }
}

/* Puts (key1, key2) -> id into the empty slot that h_find gave, and doubles the table when it is half full. */
static cn_status h_put(struct run_ctx *run, struct htab *tab, uint64_t gen, uint64_t slot, uint64_t key1, uint64_t key2,
                       uint64_t id)
{
    CN_TRY(pc_array_set(&tab->slots, slot, &(struct hslot){key1, key2, id + 1, gen}));
    if (++tab->count * 2 < tab->cap) return CN_OK;
    struct htab bigger = {.cap = tab->cap * 2, .count = tab->count};
    CN_TRY(pc_array_open(&bigger.slots, run, sizeof(struct hslot), PC_HINT_GROW));
    cn_status status = CN_OK;
    for (uint64_t at = 0; at < tab->cap && status == CN_OK; at++) {
        struct hslot entry;
        uint64_t dest = 0;
        status = pc_array_get(&tab->slots, at, &entry);
        if (status != CN_OK || entry.gen != gen) continue;
        // A free slot, not a key match: the match set keeps distinct keys whose hashes collide.
        for (dest = mix(entry.key1, entry.key2) & (bigger.cap - 1);; dest = (dest + 1) & (bigger.cap - 1)) {
            struct hslot taken;
            status = pc_array_get(&bigger.slots, dest, &taken);
            if (status != CN_OK || taken.gen != gen) break;
        }
        if (status == CN_OK) status = pc_array_set(&bigger.slots, dest, &entry);
    }
    if (status != CN_OK) {
        pc_array_close(&bigger.slots);
        return status;
    }
    pc_array_close(&tab->slots);
    *tab = bigger;
    return CN_OK;
}

/* A set over (key1, key2) in tab, valid as long as gen is. */
static cn_status set_has(struct htab *tab, uint64_t gen, uint64_t key1, uint64_t key2, bool *has)
{
    uint64_t slot = 0, id = 0;
    CN_TRY(h_find(tab, gen, key1, key2, &slot, &id));
    *has = id != NONE;
    return CN_OK;
}

static cn_status set_add(struct run_ctx *run, struct htab *tab, uint64_t gen, uint64_t key1, uint64_t key2)
{
    uint64_t slot = 0, id = 0;
    CN_TRY(h_find(tab, gen, key1, key2, &slot, &id));
    return id != NONE ? CN_OK : h_put(run, tab, gen, slot, key1, key2, 0);
}

/* Expressions. */

/* A copy of expr whose path columns read the evaluation row: columns 0 and 1 of a move predicate (its relationship and
 * target), or the PLAN_PATH_COL_* columns of a row predicate, become the three columns after those of the output. */
static cn_status remap_copy(struct exec_ctx *ctx, plan_ref expr, bool row_pred, uint32_t base, plan_ref *out)
{
    struct work {
        struct plan_expr copy;
        plan_ref src;
        uint64_t next;
    };
    struct pc_array work;
    uint64_t depth = 0;
    CN_TRY(pc_array_open(&work, &ctx->run, sizeof(struct work), 0));
    struct work top = {.src = expr};
    cn_status status = exec_object_get(ctx, expr, &top.copy, sizeof top.copy);
    top.copy.children = 0;
    while (status == CN_OK) {
        struct plan_expr src;
        status = exec_object_get(ctx, top.src, &src, sizeof src);
        if (status != CN_OK) break;
        if (top.next < src.child_count) {
            plan_ref child = 0;
            status = plan_list_get(ctx->arena, src.children, top.next++, &child);
            if (status == CN_OK) status = pc_array_set(&work, depth++, &top);
            if (status == CN_OK) status = exec_object_get(ctx, child, &top.copy, sizeof top.copy);
            top.src = child;
            top.next = 0;
            top.copy.children = 0;
            continue;
        }
        if (top.copy.kind == PLAN_EXPR_COLUMN) {
            uint64_t col = top.copy.arg;
            if (row_pred && col >= PLAN_PATH_COL_REL && col <= PLAN_PATH_COL_TO)
                top.copy.arg = base + (col - PLAN_PATH_COL_REL);
            else if (!row_pred)
                top.copy.arg = col == 0 ? base : base + 2;
        }
        plan_ref made = 0;
        void *pinned = nullptr;
        status = plan_arena_alloc(ctx->arena, sizeof top.copy, &made);
        if (status == CN_OK) status = plan_arena_pin(ctx->arena, made, &pinned);
        if (status != CN_OK) break;
        memcpy(pinned, &top.copy, sizeof top.copy);
        plan_arena_unpin(ctx->arena, made);
        if (depth == 0) {
            *out = made;
            break;
        }
        status = pc_array_get(&work, --depth, &top);
        if (status == CN_OK) status = plan_list_append(ctx->arena, &top.copy.children, made);
    }
    pc_array_close(&work);
    return status;
}

cn_status exec_term_find(struct exec_ctx *ctx, uint64_t graph, plan_ref expr, bool *found, uint64_t *id)
{
    struct exec_expr prog;
    val_ref value;
    CN_TRY(exec_expr_open(&prog, ctx, expr));
    cn_status status = exec_expr_eval(&prog, nullptr, 0, &value);
    if (status == CN_OK) status = store_term_find(ctx->txn, graph, &value, found, id);
    exec_expr_close(&prog);
    return status;
}

/* Opening. */

static cn_status moves_open(exec_op *oper, const struct plan_path_search *params, plan_ref *list, bool build)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct path_area *area = area_of(state);
    uint64_t count = 0;
    uint32_t n_exprs = 0;
    CN_TRY(plan_list_count(ctx->arena, params->transitions, &count));
    if (count > UINT32_MAX) return CN_ERR_INTERNAL;
    state->n_moves = (uint32_t)count;
    for (uint32_t i = 0; i < state->n_moves; i++) {
        plan_ref ref = 0;
        struct plan_path_transition move;
        CN_TRY(plan_list_get(ctx->arena, params->transitions, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &move, sizeof move));
        if (move.direction > PLAN_DIR_BOTH) return CN_ERR_INTERNAL;
        struct move_def def = {.from = move.from_state,
                               .to = move.to_state,
                               .rel_binding = move.rel_binding,
                               .direction = move.direction,
                               .types = move.types,
                               .node_bindings = move.node_bindings};
        const plan_ref tests[2] = {move.predicate, move.row_predicate};
        for (uint32_t j = 0; j < 2; j++) {
            if (tests[j] == 0) continue;
            if (build) {
                plan_ref copy = 0;
                CN_TRY(remap_copy(ctx, tests[j], j == 1, state->n_out, &copy));
                CN_TRY(plan_list_append(ctx->arena, list, copy));
            }
            *(j == 0 ? &def.pred : &def.row_pred) = ++n_exprs;
        }
        CN_TRY(pc_array_get(&area->heads, def.from, &def.next));
        // Two moves out of one state, or a move without a relationship, can reach the same match twice.
        if (def.next != 0 || def.direction == 0) state->ambiguous = 1;
        CN_TRY(pc_array_set(&area->moves, i, &def));
        CN_TRY(pc_array_set(&area->heads, def.from, &(uint64_t){(uint64_t)i + 1}));
    }
    if (params->predicate != 0) {
        if (build) CN_TRY(plan_list_append(ctx->arena, list, params->predicate));
        state->path_pred = ++n_exprs;
        state->end_pred = params->end_predicate;
    }
    if (params->graph_expr != 0) {
        struct plan_expr graph;
        CN_TRY(exec_object_get(ctx, params->graph_expr, &graph, sizeof graph));
        state->graph_any = graph.kind == PLAN_EXPR_WILDCARD;
        if (!state->graph_any) {
            if (build) CN_TRY(plan_list_append(ctx->arena, list, params->graph_expr));
            state->graph_pred = ++n_exprs;
        }
    }
    return CN_OK;
}

/* The compiled expressions, made once per plan node and kept in the statement's compile cache. */
static cn_status exprs_open(exec_op *oper, const struct plan_path_search *params)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t cached[2];
    CN_TRY(exec_compiled_get(ctx, oper->node, cached));
    plan_ref list = 0;
    CN_TRY(moves_open(oper, params, &list, cached[0] == 0));
    if (cached[0] != 0) {
        state->exprs = cached[0];
        return CN_OK;
    }
    if (list == 0) return CN_OK;
    uint32_t n = 0;
    CN_TRY(exec_exprs_open(ctx, list, &state->exprs, &n));
    return exec_compiled_put(ctx, oper->node, state->exprs, n);
}

static cn_status eval_open(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct path_area *area = area_of(state);
    uint32_t n = 0;
    CN_TRY(exec_out_defs(ctx, oper->node, area->defs, &n));
    state->n_out = n;
    uint32_t total = n + 3;
    uint32_t direct = total > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : total;
    for (uint32_t col = n < EXEC_COLS_MAX - 1 ? n : EXEC_COLS_MAX - 1; col < direct; col++)
        area->defs[col] = (struct exec_col_def){.kind = EXEC_COL_CELL};
    CN_TRY(exec_op_slab(oper, &state->eval_slab));
    return exec_batch_init(eval_of(state), area->defs, total, 0, 0);
}

static cn_status dataset_open(struct exec_ctx *ctx, struct path_state *state, plan_ref dataset)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, dataset, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref expr = 0;
        bool found = false;
        uint64_t id = 0;
        CN_TRY(plan_list_get(ctx->arena, dataset, i, &expr));
        CN_TRY(exec_term_find(ctx, state->graph, expr, &found, &id));
        if (found) CN_TRY(set_add(&ctx->run, &area_of(state)->set_tab, 1, id, SET_GRAPH));
    }
    return CN_OK;
}

static cn_status path_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct path_state *state = path_of(oper);
    struct plan_node node;
    struct plan_path_search params;
    struct plan_sem sem;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    if (params.mode < PLAN_PATH_WALK || params.mode > PLAN_PATH_ACYCLIC || params.selector < PLAN_SELECT_ALL ||
        params.selector > PLAN_SELECT_REACHABLE)
        return CN_ERR_INTERNAL;
    uint64_t n_bind = 0;
    CN_TRY(plan_list_count(ctx->arena, params.bindings, &n_bind));
    if (n_bind > UINT32_MAX) return CN_ERR_INTERNAL;
    *state = (struct path_state){.graph = params.graph,
                                 .k = params.k,
                                 .min_hops = params.min_hops,
                                 .max_hops = params.max_hops ? params.max_hops : NONE,
                                 .from_col = params.from_col,
                                 .to_col = params.to_col,
                                 .path_col = params.path_col,
                                 .bindings = params.bindings,
                                 .bound_rels = params.bound_rels,
                                 .n_bind = (uint32_t)n_bind,
                                 .mode = params.mode,
                                 .selector = params.selector,
                                 .to_bound = (params.flags & PLAN_PARAM_TO_BOUND) != 0,
                                 .rdf = sem.cmp_mode == VAL_CMP_SPARQL_TERM || sem.cmp_mode == VAL_CMP_SPARQL_VALUE};
    if (node.child_count > 1) CN_TRY(exec_inline_open(oper, &state->inl));
    CN_TRY(exec_op_slab(oper, &state->slab));
    struct path_area *area = area_of(state);
    memset(area, 0, sizeof *area);
    struct pc_array *const arrays[] = {&area->moves,   &area->heads, &area->pairs,  &area->edges,   &area->queue,
                                       &area->accepts, &area->ends,  &area->frames, &area->bframes, &area->keys};
    const uint32_t sizes[] = {sizeof(struct move_def), 8,
                              sizeof(struct pair),     sizeof(struct edge),
                              sizeof(struct qent),     sizeof(struct qent),
                              sizeof(struct end_rec),  sizeof(struct frame),
                              sizeof(struct frame),    8};
    for (uint32_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        CN_TRY(pc_array_open(arrays[i], &ctx->run, sizes[i], PC_HINT_GROW));
    CN_TRY(pc_array_open(&area->accept, &ctx->run, 8, PC_HINT_GROW));
    CN_TRY(h_open(&ctx->run, &area->pair_tab));
    CN_TRY(h_open(&ctx->run, &area->end_tab));
    CN_TRY(h_open(&ctx->run, &area->excl_tab));
    CN_TRY(h_open(&ctx->run, &area->set_tab));
    CN_TRY(h_open(&ctx->run, &area->dup_tab));
    CN_TRY(h_open(&ctx->run, &area->side_tab));
    CN_TRY(h_open(&ctx->run, &area->walk_tab));
    CN_TRY(h_open(&ctx->run, &area->side_ids));
    CN_TRY(h_open(&ctx->run, &area->walk_ids));
    CN_TRY(eval_open(oper));
    CN_TRY(exprs_open(oper, &params));
    uint64_t n_accepting = 0;
    CN_TRY(plan_list_count(ctx->arena, params.accepting, &n_accepting));
    for (uint64_t i = 0; i < n_accepting; i++) {
        uint64_t accepting = 0;
        CN_TRY(plan_list_get(ctx->arena, params.accepting, i, &accepting));
        CN_TRY(pc_bitmap_set(&area->accept, accepting));
    }
    if (state->rdf && params.graph_expr == 0) {
        state->graph_mode = params.dataset == 0 ? G_DEFAULT : G_LISTED;
        if (params.dataset != 0) CN_TRY(dataset_open(ctx, state, params.dataset));
    }
    if (state->graph_any) state->graph_mode = G_NAMED;
    return CN_OK;
}

/* The relationship types of a move: either listed ids, read as ranges (typed), or one range tested by the label program
 * or, for quads, against the negated ids. */
static cn_status types_load(exec_op *oper, plan_ref types)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct path_area *area = area_of(state);
    if (state->types_ready && state->types_ref == types) return CN_OK;
    state->types_ready = 0;
    state->typed = state->negated = 0;
    state->n_types = state->n_prog = 0;
    state->types_ref = types;
    if (types != 0 && state->rdf) {
        struct plan_expr top;
        CN_TRY(exec_object_get(ctx, types, &top, sizeof top));
        plan_ref list = top.children;
        uint64_t count = 1;
        if (top.kind == PLAN_EXPR_NOT) {
            struct plan_expr inner;
            CN_TRY(plan_list_get(ctx->arena, top.children, 0, &list));
            CN_TRY(exec_object_get(ctx, list, &inner, sizeof inner));
            if (inner.kind != PLAN_EXPR_LIST) return CN_ERR_INTERNAL;
            list = inner.children;
            count = inner.child_count;
            state->negated = 1;
        } else if (top.kind != PLAN_EXPR_CONST) {
            return CN_ERR_INTERNAL;
        }
        state->typed = !state->negated;
        for (uint64_t i = 0; i < count; i++) {
            plan_ref expr = types;
            bool found = false;
            uint64_t id = 0;
            if (state->negated) CN_TRY(plan_list_get(ctx->arena, list, i, &expr));
            CN_TRY(exec_term_find(ctx, state->graph, expr, &found, &id));
            if (!found) continue;
            if (state->negated)
                CN_TRY(set_add(&ctx->run, &area->set_tab, 1, id, SET_TYPES + types));
            else
                area->types[state->n_types++] = id;
        }
    } else if (types != 0) {
        bool typed = false;
        CN_TRY(exec_types_compile(ctx, types, area->prog, &state->n_prog, area->types, &state->n_types, &typed));
        state->typed = typed;
    }
    state->types_ready = 1;
    return CN_OK;
}

/* Values of elements. */

/* A node (or term) as a value; a term borrows from buf. The start reads back as the value from the input. */
static cn_status node_value(exec_op *oper, uint64_t node, uint8_t *buf, val_ref *out)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (!state->rdf) {
        *out = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, node}, 2);
        return CN_OK;
    }
    if (node == state->start) return exec_cell_read(ctx, state->input, state->from_col, state->row, buf, out);
    return store_term_value(ctx->txn, state->graph, node, buf, out);
}

/* The relationship of a step; under quads, its predicate. */
static cn_status rel_value(exec_op *oper, const struct step *step, uint8_t *buf, val_ref *out)
{
    struct path_state *state = path_of(oper);
    if (!step->has_rel) {
        *out = (val_ref){.tag = FMT_TAG_NULL};
        return CN_OK;
    }
    if (state->rdf) return node_value(oper, step->type, buf, out);
    *out = exec_element(FMT_TAG_RELATIONSHIP,
                        (const uint64_t[]){state->graph, step->src, step->type, step->dst, step->rel_id}, 5);
    return CN_OK;
}

static cn_status test_index(exec_op *oper, uint32_t idx, bool *pass)
{
    struct path_state *state = path_of(oper);
    val_ref value;
    CN_TRY(exec_exprs_eval(exec_op_ctx(oper), state->exprs, idx - 1, eval_of(state), 0, &value));
    *pass = value.tag == FMT_TAG_TRUE;
    return CN_OK;
}

static void eval_reset(exec_op *oper)
{
    const struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    exec_batch_unref(ctx->lobs, eval_of(state));
    exec_batch_clear(eval_of(state));
}

/* The tests of a move itself over the evaluation row: the input (for a row predicate), its relationship, from and
 * to. */
static cn_status move_test(exec_op *oper, const struct move_def *def, uint64_t from, const struct step *step,
                           bool *pass)
{
    const struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct path_area *area = area_of(state);
    struct exec_batch *eval = eval_of(state);
    *pass = true;
    if (def->pred == 0 && def->row_pred == 0) return CN_OK;
    val_ref cells[3];
    CN_TRY(rel_value(oper, step, area->terms[0], &cells[0]));
    CN_TRY(node_value(oper, from, area->terms[1], &cells[1]));
    CN_TRY(node_value(oper, step->node, area->terms[2], &cells[2]));
    CN_TRY(exec_batch_row_begin(eval));
    cn_status status = def->row_pred != 0 ? exec_copy_cells(ctx, state->input, state->row, eval, 0) : CN_OK;
    for (uint32_t i = 0; i < 3 && status == CN_OK; i++)
        status = exec_batch_cell_set(ctx, eval, state->n_out + i, &cells[i]);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, eval);
        return status;
    }
    CN_TRY(exec_batch_row_end(ctx, eval));
    if (def->pred != 0) status = test_index(oper, def->pred, pass);
    if (status == CN_OK && *pass && def->row_pred != 0) status = test_index(oper, def->row_pred, pass);
    eval_reset(oper);
    return status;
}

/* Adjacency. */

static void iter_end(struct path_state *state)
{
    if (state->iter_kept) store_iter_close(&area_of(state)->iter);
    state->live = state->iter_kept = 0;
    state->rows = nullptr;
}

/* The range is done; the iterator stays open for the next range of the push (store_iter_range). */
static void range_end(struct path_state *state)
{
    state->live = 0;
    state->rows = nullptr;
}

static uint32_t ranges_of(const struct path_state *state, uint8_t direction)
{
    uint32_t per = state->typed ? state->n_types : 1;
    return direction == PLAN_DIR_BOTH ? 2 * per : per;
}

static cn_status range_open(exec_op *oper, uint64_t node, uint8_t direction, const struct adj_cursor *cur)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct path_area *area = area_of(state);
    uint32_t per = state->typed ? state->n_types : 1;
    bool inbound = direction == PLAN_DIR_IN || (direction == PLAN_DIR_BOTH && cur->range >= per);
    uint64_t cols[2] = {node};
    uint32_t n_cols = 1;
    uint16_t tag = 0;
    if (state->rdf) {
        tag = inbound ? (state->typed ? FMT_KS_POSG : FMT_KS_OSPG) : FMT_KS_SPOG;
        if (state->typed) {
            uint64_t type = area->types[cur->range % per];
            cols[0] = inbound ? type : node;
            cols[1] = inbound ? node : type;
            n_cols = 2;
        }
    } else {
        tag = inbound ? FMT_KS_IN : FMT_KS_OUT;
        if (state->typed) cols[n_cols++] = area->types[cur->range % per];
    }
    uint8_t low[KEY_BYTES];
    uint8_t high[KEY_BYTES];
    uint32_t len = exec_key_make(low, tag, state->graph, cols, n_cols);
    uint32_t high_len = exec_key_after_prefix(low, len, high);
    cn_slice from = cur->key_len != 0 ? (cn_slice){cur->key, cur->key_len} : (cn_slice){low, len};
    if (state->iter_kept && state->iter_tag == tag) {
        CN_TRY(store_iter_range(&area->iter, from, (cn_slice){high, high_len}));
    } else {
        iter_end(state);
        CN_TRY(store_iter_open(&area->iter, ctx->txn, &ctx->run, tag, state->graph, 0, from, (cn_slice){high, high_len},
                               nullptr));
        state->iter_kept = 1;
        state->iter_tag = tag;
    }
    state->live = 1;
    state->rows = nullptr;
    state->row_at = 0;
    return CN_OK;
}

/* A key of the range as a step from node; false when the key is to be skipped. */
static bool key_step(const struct path_state *state, const struct path_area *area, uint16_t tag, cn_slice key,
                     uint8_t direction, struct step *out)
{
    uint64_t col[4];
    for (uint32_t i = 0; i < 4; i++) col[i] = exec_key_col(key.ptr, i);
    uint64_t near = col[0], far = col[2], type = col[1], fourth = col[3];
    if (tag == FMT_KS_OSPG) near = col[0], far = col[1], type = col[2];
    if (tag == FMT_KS_POSG) near = col[1], far = col[2], type = col[0];
    bool inbound = tag == FMT_KS_IN || tag == FMT_KS_OSPG || tag == FMT_KS_POSG;
    // An undirected self-loop is in both ranges and is taken once, as outbound.
    if (inbound && direction == PLAN_DIR_BOTH && near == far) return false;
    if (state->n_prog != 0 && !exec_labels_match(area->prog, state->n_prog, &type, 1, (bool *)area->stack))
        return false;
    *out = (struct step){.node = far,
                         .src = inbound ? far : near,
                         .type = type,
                         .dst = inbound ? near : far,
                         .rel_id = fourth,
                         .has_rel = 1,
                         .reversed = inbound};
    return true;
}

/* Whether to skip a quad: it is outside the graphs of the walk, or its predicate is negated. */
static cn_status quad_skip(exec_op *oper, const struct step *step, bool *skip)
{
    struct path_state *state = path_of(oper);
    struct htab *set = &area_of(state)->set_tab;
    uint64_t name = step->rel_id;
    *skip = false;
    if (state->negated) CN_TRY(set_has(set, 1, step->type, SET_TYPES + state->types_ref, skip));
    if (*skip) return CN_OK;
    switch (state->graph_mode) {
    case G_DEFAULT: *skip = name != 0; return CN_OK;
    case G_NAMED: *skip = name == 0; return CN_OK;
    case G_ONE: *skip = name != state->row_graph; return CN_OK;
    case G_LISTED: {
        bool listed = false;
        CN_TRY(set_has(set, 1, name, SET_GRAPH, &listed));
        *skip = !listed;
        return CN_OK;
    }
    default: *skip = true; return CN_OK;
    }
}

/* The next step of move def from node after cur: CN_OK with *found, the step set and cur moved past it. */
static cn_status adj_next(exec_op *oper, uint64_t node, uint32_t move, struct adj_cursor *cur, struct step *out,
                          bool *found, bool reverse)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct move_def def;
    *found = false;
    CN_TRY(pc_array_get(&area->moves, move, &def));
    if (reverse && (def.direction == PLAN_DIR_IN || def.direction == PLAN_DIR_OUT))
        def.direction = def.direction == PLAN_DIR_IN ? PLAN_DIR_OUT : PLAN_DIR_IN;
    if (def.direction == 0) {
        while (cur->range == 0 && !*found) {
            cur->range = 1;
            *out = (struct step){.node = node, .state = def.to, .move = move + 1};
            CN_TRY(move_test(oper, &def, node, out, found));
        }
        return CN_OK;
    }
    CN_TRY(types_load(oper, def.types));
    for (; cur->range < ranges_of(state, def.direction); cur->range++, cur->key_len = 0) {
        if (!state->live) CN_TRY(range_open(oper, node, def.direction, cur));
        for (;;) {
            if (state->rows == nullptr || state->row_at == state->rows->n) {
                cn_status status = store_iter_next_rows(&area->iter, &state->rows);
                state->row_at = 0;
                if (status == CN_EOF) break;
                CN_TRY(status);
            }
            cn_slice key = state->rows->row[state->row_at].key;
            if (key.len != KEY_BYTES) return CN_ERR_CORRUPT_PAGE;
            uint16_t tag = (uint16_t)(key.ptr[0] << 8 | key.ptr[1]);
            if (!state->rdf) CN_TRY(exec_adj_key(key));
            bool skip = !key_step(state, area, tag, key, def.direction, out);
            out->state = def.to;
            out->move = move + 1;
            if (!skip && state->rdf)
                CN_TRY(quad_skip(oper, out, &skip));
            else if (!skip && area->excl_tab.count != 0)
                CN_TRY(set_has(&area->excl_tab, state->gen, out->rel_id, 0, &skip));
            if (!skip) CN_TRY(move_test(oper, &def, node, out, found));
            // Only now: the call after a refused page takes the same key.
            state->row_at++;
            memcpy(cur->key, key.ptr, KEY_BYTES);
            cur->key[KEY_BYTES] = 0;
            cur->key_len = KEY_BYTES + 1;
            if (*found) return CN_OK;
        }
        range_end(state);
    }
    return CN_OK;
}

/* Paths. */

static bool same_rel(const struct step *left, const struct step *right)
{
    return left->rel_id == right->rel_id && left->src == right->src && left->type == right->type &&
           left->dst == right->dst;
}

/* Long paths: past SIDE_DEPTH frames, a per-path count of each member (a relationship in TRAIL, otherwise a node)
 * answers membership instead of a walk over the path. side_tab is for the path being walked, walk_tab for a path that
 * is checked whole. */
static bool side_keyed(const struct path_state *state)
{
    return state->mode != PLAN_PATH_WALK;
}

/* The table, pair ids and generation of the set of the current path (walk false) or of a whole path. */
static struct htab *side_tab(const struct path_state *state, bool walk, struct htab **ids, uint64_t *gen)
{
    struct path_area *area = area_of(state);
    *ids = walk ? &area->walk_ids : &area->side_ids;
    *gen = walk ? state->walk_gen : state->side_gen;
    return walk ? &area->walk_tab : &area->side_tab;
}

/* The id of the pair (left, right). When add is set, ids are given in order of first sight; NONE for a pair never
 * seen. */
static cn_status pair_id(exec_op *oper, bool walk, uint64_t left, uint64_t right, bool add, uint64_t *id)
{
    struct htab *ids;
    uint64_t gen = 0, slot = 0;
    (void)side_tab(path_of(oper), walk, &ids, &gen);
    CN_TRY(h_find(ids, gen, left, right, &slot, id));
    if (*id != NONE || !add) return CN_OK;
    *id = ids->count;
    return h_put(&exec_op_ctx(oper)->run, ids, gen, slot, left, right, *id);
}

/* The member a step adds, * has false when none. ACYCLIC also counts the start, which is at frame 0. A quad is
 * identified by its four ids, so its key is the ids of the pairs (s,p) and (o,g); a pair was never seen when a quad
 * was never on the path. */
static cn_status side_key(exec_op *oper, bool walk, const struct step *step, bool first, bool add, uint64_t key[2],
                          bool *has)
{
    const struct path_state *state = path_of(oper);
    key[0] = state->mode == PLAN_PATH_TRAIL ? step->rel_id : step->node;
    key[1] = 0;
    *has = step->has_rel || (first && state->mode == PLAN_PATH_ACYCLIC);
    if (!*has || !state->rdf || state->mode != PLAN_PATH_TRAIL) return CN_OK;
    CN_TRY(pair_id(oper, walk, step->src, step->type, add, &key[0]));
    return pair_id(oper, walk, step->dst, step->rel_id, add, &key[1]);
}

/* Adds delta to the count of key; *before is the count it had. A key whose count reaches 0 keeps its slot, because htab
 * has no delete. */
static cn_status side_count(exec_op *oper, bool walk, const uint64_t key[2], int delta, uint64_t *before)
{
    struct htab *ids;
    uint64_t gen = 0, slot = 0, count = 0;
    struct htab *tab = side_tab(path_of(oper), walk, &ids, &gen);
    CN_TRY(h_find(tab, gen, key[0], key[1], &slot, &count));
    *before = count == NONE ? 0 : count;
    if (delta == 0) return CN_OK;
    if (count == NONE) return h_put(&exec_op_ctx(oper)->run, tab, gen, slot, key[0], key[1], 1);
    count = delta > 0 ? count + 1 : count - 1;
    return pc_array_set(&tab->slots, slot, &(struct hslot){key[0], key[1], count + 1, gen});
}

/* Frame idx of arr joins (delta 1) or leaves (delta -1) the set of the path. The set starts, from frames 0 to idx, once
 * idx reaches SIDE_DEPTH, and ends below that depth. */
static cn_status side_track(exec_op *oper, struct pc_array *arr, uint64_t idx, int delta)
{
    struct path_state *state = path_of(oper);
    struct frame frame;
    uint64_t key[2], before = 0;
    bool has = false;
    if (!side_keyed(state)) return CN_OK;
    if (idx < SIDE_DEPTH) {
        state->side_on = 0;
        return CN_OK;
    }
    if (state->side_on) {
        CN_TRY(pc_array_get(arr, idx, &frame));
        CN_TRY(side_key(oper, false, &frame.step, idx == 0, true, key, &has));
        return has ? side_count(oper, false, key, delta, &before) : CN_OK;
    }
    if (delta < 0) return CN_OK;
    state->side_gen++;
    area_of(state)->side_tab.count = area_of(state)->side_ids.count = 0;
    for (uint64_t i = 0; i <= idx; i++) {
        CN_TRY(pc_array_get(arr, i, &frame));
        CN_TRY(side_key(oper, false, &frame.step, i == 0, true, key, &has));
        if (has) CN_TRY(side_count(oper, false, key, 1, &before));
    }
    state->side_on = 1;
    return CN_OK;
}

/* Whether a rebuilt walk's steps, held last first, keep the mode: no relationship twice in TRAIL, no node twice in
 * ACYCLIC, none and a closing return in SIMPLE. */
static cn_status path_valid(exec_op *oper, struct pc_array *arr, uint64_t n, bool *valid)
{
    struct path_state *state = path_of(oper);
    *valid = true;
    if (state->mode == PLAN_PATH_WALK) return CN_OK;
    struct frame first, other;
    uint64_t last = 0;
    for (uint64_t i = 1; i < n; i++) {
        CN_TRY(pc_array_get(arr, n - 1 - i, &other));
        if (other.step.has_rel) last = i;
    }
    if (n > SIDE_DEPTH && side_keyed(state)) {
        // A fresh set over the whole walk. The start counts for SIMPLE too, whose only allowed repeat is a closing one.
        area_of(state)->walk_tab.count = area_of(state)->walk_ids.count = 0;
        state->walk_gen++;
        CN_TRY(pc_array_get(arr, n - 1, &first));
        for (uint64_t i = 0; i < n && *valid; i++) {
            uint64_t key[2], before = 0;
            bool has = false;
            CN_TRY(pc_array_get(arr, n - 1 - i, &other));
            CN_TRY(side_key(oper, true, &other.step, i == 0 && state->mode != PLAN_PATH_TRAIL, true, key, &has));
            if (!has && !(i == 0 && state->mode == PLAN_PATH_SIMPLE)) continue;
            CN_TRY(side_count(oper, true, key, 1, &before));
            *valid = before == 0 ||
                     (state->mode == PLAN_PATH_SIMPLE && i == last && key[0] == first.step.node && before == 1);
        }
        return CN_OK;
    }
    for (uint64_t i = 0; i < n && *valid; i++) {
        CN_TRY(pc_array_get(arr, n - 1 - i, &first));
        if (i != 0 && !first.step.has_rel) continue;
        for (uint64_t j = i + 1; j < n && *valid; j++) {
            CN_TRY(pc_array_get(arr, n - 1 - j, &other));
            if (!other.step.has_rel) continue;
            if (state->mode == PLAN_PATH_TRAIL)
                *valid = i == 0 || !same_rel(&first.step, &other.step);
            else if (other.step.node == first.step.node)
                *valid = state->mode == PLAN_PATH_SIMPLE && i == 0 && j == last;
        }
    }
    return CN_OK;
}

/* Whether step may extend the forward path frames[0..depth]: it must satisfy the membership rule of the mode and must
 * not close a loop of moves without a relationship. */
static cn_status may_extend(exec_op *oper, const struct step *step, bool *fits)
{
    const struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct frame frame, start;
    *fits = true;
    if (!step->has_rel) {
        for (uint64_t i = state->depth + 1; i > 0 && *fits; i--) {
            CN_TRY(pc_array_get(&area->frames, i - 1, &frame));
            *fits = frame.step.state != step->state;
            if (frame.step.has_rel) break;
        }
        return CN_OK;
    }
    if (state->mode == PLAN_PATH_WALK) return CN_OK;
    CN_TRY(pc_array_get(&area->frames, 0, &start));
    if (state->side_on) {
        uint64_t key[2], before = 0;
        bool has = false;
        CN_TRY(side_key(oper, false, step, false, false, key, &has));
        CN_TRY(side_count(oper, false, key, 0, &before));
        *fits = before == 0;
        // SIMPLE: nothing may follow a return to the start.
        if (*fits && state->mode == PLAN_PATH_SIMPLE)
            CN_TRY(side_count(oper, false, (const uint64_t[]){start.step.node, 0}, 0, &before));
        *fits = *fits && before == 0;
        return CN_OK;
    }
    for (uint64_t i = 0; i <= state->depth && *fits; i++) {
        CN_TRY(pc_array_get(&area->frames, i, &frame));
        if (i != 0 && !frame.step.has_rel) continue;
        if (state->mode == PLAN_PATH_TRAIL)
            *fits = i == 0 || !same_rel(&frame.step, step);
        else if (state->mode == PLAN_PATH_ACYCLIC)
            *fits = frame.step.node != step->node;
        else /* SIMPLE: a return to the start closes the path */
            *fits = i == 0 || (frame.step.node != step->node && frame.step.node != start.step.node);
    }
    return CN_OK;
}

/* Values made in parts: inline up to FMT_INLINE_VALUE_MAX, and otherwise written to a temp large value as the parts
 * come. */
struct vout {
    uint8_t *buf;
    uint32_t len;
    bool large;
    struct lob_writer *lob;
};

static cn_status vout_begin(exec_op *oper, struct vout *out, uint8_t tag, uint64_t total)
{
    struct path_area *area = area_of(path_of(oper));
    *out = (struct vout){.buf = area->value, .large = total > FMT_INLINE_VALUE_MAX, .lob = &area->lob};
    if (!out->large) return CN_OK;
    return lob_write_begin(out->lob, &(struct lob_target){.ctx = &exec_op_ctx(oper)->run}, tag);
}

static cn_status vout_put(struct vout *out, const void *bytes, uint32_t n)
{
    if (out->large) return lob_write(out->lob, (cn_slice){bytes, n});
    memcpy(out->buf + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static cn_status vout_leb(struct vout *out, uint64_t value)
{
    uint8_t bytes[10];
    base_wcursor cursor = {bytes, bytes + sizeof bytes};
    if (!base_wr_leb128(&cursor, value)) return CN_ERR_INTERNAL;
    return vout_put(out, bytes, (uint32_t)(cursor.p - bytes));
}

/* Sets col to the value; a large one goes in as a counted temp value, and the writer's reference is given back. */
static cn_status vout_finish(exec_op *oper, struct vout *out, uint8_t tag, struct exec_batch *batch, uint32_t col)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (!out->large) return exec_batch_cell_set(ctx, batch, col, &(val_ref){.tag = tag, .u.s = {out->buf, out->len}});
    lob_loc loc;
    cn_status status = lob_write_end(out->lob, &loc);
    if (status != CN_OK) {
        lob_write_abort(out->lob);
        return status;
    }
    status = exec_lob_ref(ctx->lobs, &loc);
    if (status != CN_OK) {
        lob_drop_temp(&ctx->run, &loc);
        return status;
    }
    val_ref value = {.tag = FMT_TAG_LOB_REF};
    memcpy(value.u.raw, &loc, sizeof loc);
    status = exec_batch_cell_set(ctx, batch, col, &value);
    exec_lob_unref(ctx->lobs, &loc);
    return status;
}

static void raw_put(uint8_t *out, const uint64_t *ids, uint32_t n)
{
    val_ref value = exec_element(FMT_TAG_NODE, ids, n);
    memcpy(out, value.u.raw, 8 * (size_t)n);
}

/* The path being emitted, by position from its start. */
struct path_view {
    struct pc_array *arr;
    uint64_t n;
    bool reversed;
};

static cn_status view_step(const struct path_view *view, uint64_t idx, struct step *out)
{
    struct frame frame;
    CN_TRY(pc_array_get(view->arr, view->reversed ? view->n - 1 - idx : idx, &frame));
    *out = frame.step;
    return CN_OK;
}

/* The encoding of a value, only counted (out null) or written to out. */
struct enc_sink {
    struct val_sink base;
    struct vout *out;
    uint64_t len;
};

static cn_status enc_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct enc_sink *enc = (struct enc_sink *)sink;
    enc->len += n;
    return enc->out != nullptr ? vout_put(enc->out, bytes, n) : CN_OK;
}

/* Encodes a term by its id; id 0, the default graph, gives null. */
static cn_status term_encode(exec_op *oper, uint64_t id, struct val_sink *sink)
{
    val_ref value = {.tag = FMT_TAG_NULL};
    if (id != 0) CN_TRY(node_value(oper, id, area_of(path_of(oper))->terms[0], &value));
    return val_encode(&value, sink);
}

/* A quad as the list [s, p, o, g]; its items are counted first to get the byte length of the list. */
static cn_status quad_encode(exec_op *oper, const struct step *step, struct val_sink *sink)
{
    const uint64_t ids[] = {step->src, step->type, step->dst, step->rel_id};
    struct enc_sink size = {{enc_write}, nullptr, 0};
    for (uint32_t i = 0; i < 4; i++) CN_TRY(term_encode(oper, ids[i], &size.base));
    uint8_t head[21];
    base_wcursor cursor = {head, head + sizeof head};
    if (!base_wr_u8(&cursor, FMT_TAG_LIST) || !base_wr_leb128(&cursor, 4) || !base_wr_leb128(&cursor, size.len))
        return CN_ERR_INTERNAL;
    CN_TRY(sink->write(sink, head, (uint32_t)(cursor.p - head)));
    for (uint32_t i = 0; i < 4; i++) CN_TRY(term_encode(oper, ids[i], sink));
    return CN_OK;
}

/* Over quads, the path is a list: the start term, then for each quad taken, the quad as a list and the term reached. */
static cn_status quads_put(exec_op *oper, const struct path_view *view, struct exec_batch *batch)
{
    struct enc_sink size = {{enc_write}, nullptr, 0};
    struct vout out;
    struct enc_sink sink = {{enc_write}, &out, 0};
    struct step step;
    uint64_t count = 0;
    for (uint32_t pass = 0; pass < 2; pass++) {
        struct val_sink *dest = pass == 0 ? &size.base : &sink.base;
        cn_status status = CN_OK;
        if (pass == 1) {
            CN_TRY(
                vout_begin(oper, &out, FMT_TAG_LIST, base_leb128_size(count) + base_leb128_size(size.len) + size.len));
            status = vout_leb(&out, count);
            if (status == CN_OK) status = vout_leb(&out, size.len);
        }
        for (uint64_t i = 0; i < view->n && status == CN_OK; i++) {
            status = view_step(view, i, &step);
            if (status != CN_OK || (i != 0 && !step.has_rel)) continue;
            if (pass == 0) count += i == 0 ? 1 : 2;
            if (i != 0) status = quad_encode(oper, &step, dest);
            if (status == CN_OK) status = term_encode(oper, step.node, dest);
        }
        if (pass == 1 && status == CN_OK) return vout_finish(oper, &out, FMT_TAG_LIST, batch, path_of(oper)->path_col);
        if (pass == 1 && out.large) lob_write_abort(out.lob);
        CN_TRY(status);
    }
    return CN_OK;
}

static cn_status path_put(exec_op *oper, const struct path_view *view, struct exec_batch *batch)
{
    struct path_state *state = path_of(oper);
    struct step step;
    uint64_t count = 0;
    if (state->rdf) return quads_put(oper, view, batch);
    for (uint64_t i = 1; i < view->n; i++) {
        CN_TRY(view_step(view, i, &step));
        count += step.has_rel;
    }
    struct vout out;
    CN_TRY(vout_begin(oper, &out, FMT_TAG_PATH, base_leb128_size(count) + NODE_RAW + count * (REL_RAW + 1 + NODE_RAW)));
    uint8_t raw[REL_RAW + 1 + NODE_RAW];
    cn_status status = vout_leb(&out, count);
    for (uint64_t i = 0; i < view->n && status == CN_OK; i++) {
        status = view_step(view, i, &step);
        if (status != CN_OK || (i != 0 && !step.has_rel)) continue;
        uint32_t len = 0;
        if (i != 0) {
            raw_put(raw, (const uint64_t[]){state->graph, step.src, step.type, step.dst, step.rel_id}, 5);
            raw[REL_RAW] = step.reversed;
            len = REL_RAW + 1;
        }
        raw_put(raw + len, (const uint64_t[]){state->graph, step.node}, 2);
        status = vout_put(&out, raw, len + NODE_RAW);
    }
    if (status == CN_OK) return vout_finish(oper, &out, FMT_TAG_PATH, batch, state->path_col);
    if (out.large) lob_write_abort(out.lob);
    return status;
}

/* Whether the move of a step binds idx (1-based): its relationship, or its node. */
static cn_status binds(exec_op *oper, const struct step *step, uint64_t idx, bool *rel, bool *node)
{
    struct path_area *area = area_of(path_of(oper));
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct move_def def;
    *rel = *node = false;
    if (step->move == 0) return CN_OK;
    CN_TRY(pc_array_get(&area->moves, step->move - 1, &def));
    *rel = step->has_rel && def.rel_binding == idx;
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, def.node_bindings, &count));
    for (uint64_t i = 0; i < count && !*node; i++) {
        uint64_t bound = 0;
        CN_TRY(plan_list_get(ctx->arena, def.node_bindings, i, &bound));
        *node = bound == idx;
    }
    return CN_OK;
}

static cn_status item_value(exec_op *oper, const struct step *step, bool rel, val_ref *out)
{
    uint8_t *buf = area_of(path_of(oper))->terms[0];
    return rel ? rel_value(oper, step, buf, out) : node_value(oper, step->node, buf, out);
}

/* The elements of a binding, in path order: a list, or only the last of them with PLAN_PATH_BIND_ONE; with
 * PLAN_PATH_BIND_POS, the positions of their steps instead. */
static cn_status binding_put(exec_op *oper, const struct path_view *view, uint64_t entry, struct exec_batch *batch)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t idx = 0;
    CN_TRY(plan_list_get(ctx->arena, path_of(oper)->bindings, entry, &idx));
    bool one = (idx & PLAN_PATH_BIND_ONE) != 0, pos = (idx & PLAN_PATH_BIND_POS) != 0;
    uint32_t col = (uint32_t)idx;
    struct enc_sink sizes = {{enc_write}, nullptr, 0};
    uint64_t count = 0;
    val_ref last = {.tag = FMT_TAG_NULL};
    struct step step;
    for (uint32_t pass = 0; pass < (one ? 1u : 2u); pass++) {
        struct vout out;
        struct enc_sink sink = {{enc_write}, &out, 0};
        if (pass == 1) {
            CN_TRY(vout_begin(oper, &out, FMT_TAG_LIST,
                              base_leb128_size(count) + base_leb128_size(sizes.len) + sizes.len));
            cn_status status = vout_leb(&out, count);
            if (status == CN_OK) status = vout_leb(&out, sizes.len);
            if (status != CN_OK) {
                if (out.large) lob_write_abort(out.lob);
                return status;
            }
        }
        cn_status status = CN_OK;
        for (uint64_t i = 1; i < view->n && status == CN_OK; i++) {
            bool rel = false, node = false;
            status = view_step(view, i, &step);
            if (status == CN_OK) status = binds(oper, &step, entry + 1, &rel, &node);
            for (uint32_t part = 0; part < 2 && status == CN_OK; part++) {
                if (!(part == 0 ? rel : node)) continue;
                if (pos)
                    last = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)i};
                else
                    status = item_value(oper, &step, part == 0, &last);
                if (status != CN_OK || one) continue;
                if (pass == 0) {
                    count++;
                    status = val_encode(&last, &sizes.base);
                } else {
                    status = val_encode(&last, &sink.base);
                }
            }
        }
        if (pass == 1 && status == CN_OK) return vout_finish(oper, &out, FMT_TAG_LIST, batch, col);
        if (pass == 1 && out.large) lob_write_abort(out.lob);
        CN_TRY(status);
    }
    if (!one) return CN_OK;
    return exec_batch_cell_set(ctx, batch, col, &last);
}

static cn_status row_fill(exec_op *oper, const struct path_view *view, struct exec_batch *batch)
{
    const struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(exec_copy_cells(ctx, state->input, state->row, batch, 0));
    struct step last;
    CN_TRY(view_step(view, view->n - 1, &last));
    if (!state->to_bound && state->to_col != PLAN_COL_NONE) {
        val_ref value;
        CN_TRY(node_value(oper, last.node, area_of(state)->terms[0], &value));
        CN_TRY(exec_batch_cell_set(ctx, batch, state->to_col, &value));
    }
    if (state->path_col != PLAN_COL_NONE) CN_TRY(path_put(oper, view, batch));
    for (uint32_t i = 0; i < state->n_bind; i++) CN_TRY(binding_put(oper, view, i, batch));
    return CN_OK;
}

/* Tests the path predicate over the would-be output row. CN_CALL when one of its subqueries must run first; the search
 * then offers the same path again, which replays the test. */
static cn_status path_test(exec_op *oper, const struct path_view *view, bool *pass)
{
    const struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *eval = eval_of(state);
    *pass = true;
    if (state->path_pred == 0) return CN_OK;
    CN_TRY(exec_batch_row_begin(eval));
    cn_status status = row_fill(oper, view, eval);
    if (status != CN_OK) {
        exec_batch_row_abort(ctx, eval);
        return status;
    }
    CN_TRY(exec_batch_row_end(ctx, eval));
    if (state->inl != nullptr) status = exec_inline_begin(state->inl);
    if (status == CN_OK) status = test_index(oper, state->path_pred, pass);
    ctx->subqueries = nullptr;
    if (status == CN_OK && state->inl != nullptr) exec_inline_row_done(state->inl);
    eval_reset(oper);
    return status;
}

static cn_status emit(exec_op *oper, const struct path_view *view)
{
    struct path_state *state = path_of(oper);
    struct exec_batch *out = exec_out(oper);
    if (state->skip != 0) {
        state->skip--;
        return CN_OK;
    }
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = row_fill(oper, view, out);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    CN_TRY(exec_row_end_or_emit(oper, out));
    state->given++;
    return CN_OK;
}

/* Selection per end node. */

static cn_status end_get(exec_op *oper, uint64_t node, uint64_t *id, struct end_rec *rec)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    uint64_t slot = 0;
    CN_TRY(h_find(&area->end_tab, state->gen, node, 0, &slot, id));
    if (*id != NONE) return pc_array_get(&area->ends, *id, rec);
    *id = state->n_ends++;
    *rec = (struct end_rec){.node = node, .best = NONE, .last_len = NONE, .first_best = NONE};
    CN_TRY(pc_array_set(&area->ends, *id, rec));
    return h_put(&exec_op_ctx(oper)->run, &area->end_tab, state->gen, slot, node, 0, *id);
}

static bool end_done(const struct path_state *state, const struct end_rec *rec, uint64_t len)
{
    switch (state->selector) {
    case PLAN_SELECT_ALL: return false;
    case PLAN_SELECT_REACHABLE:
    case PLAN_SELECT_ANY_SHORTEST: return rec->count > 0;
    case PLAN_SELECT_ALL_SHORTEST: return rec->count > 0 && len > rec->best;
    case PLAN_SELECT_SHORTEST_K_GROUP: return rec->lengths >= state->k && len != rec->last_len;
    default: return rec->count >= state->k;
    }
}

/* Whether the end needs nothing more once the current length is done. */
static bool end_complete(const struct path_state *state, const struct end_rec *rec)
{
    switch (state->selector) {
    case PLAN_SELECT_ALL: return false;
    case PLAN_SELECT_SHORTEST_K_GROUP: return rec->lengths >= state->k;
    case PLAN_SELECT_ANY_K:
    case PLAN_SELECT_SHORTEST_K: return rec->count >= state->k;
    default: return rec->count > 0;
    }
}

/* The exact key of a match, word by word. For each position (the start, then each relationship) it holds the step, the
 * binding that takes the relationship, then each binding that takes the node with the number of moves there that take
 * it, and 0. An automaton may reach one match through two state sequences, so the row keeps the keys that it has
 * emitted. */
enum : uint8_t { KEY_HASH, KEY_CMP, KEY_PUT };
struct key_walk {
    uint64_t hash[2], at, n;
    uint8_t op;
    bool equal;
};

uint64_t exec_path_key_mask = UINT64_MAX;

static cn_status key_word(struct path_area *area, struct key_walk *walk, uint64_t word)
{
    uint64_t kept = 0;
    switch (walk->op) {
    case KEY_HASH:
        walk->hash[0] = mix(walk->hash[0], word);
        walk->hash[1] = mix(word, walk->hash[1]);
        break;
    case KEY_CMP:
        if (walk->equal) CN_TRY(pc_array_get(&area->keys, walk->at, &kept));
        walk->equal = walk->equal && kept == word;
        break;
    default: CN_TRY(pc_array_set(&area->keys, walk->at, &word)); break;
    }
    walk->at++;
    walk->n++;
    return CN_OK;
}

static cn_status match_key(exec_op *oper, const struct path_view *view, struct key_walk *walk)
{
    const struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct step step;
    // A comparison stops at the first word that differs.
    for (uint64_t pos = 0, end = 0; pos < view->n && (walk->op != KEY_CMP || walk->equal); pos = end) {
        CN_TRY(view_step(view, pos, &step));
        uint32_t rel_binding = 0;
        if (pos != 0) {
            struct move_def def;
            CN_TRY(pc_array_get(&area->moves, step.move - 1, &def));
            rel_binding = def.rel_binding;
        }
        const uint64_t ids[] = {step.src, step.type, step.dst, step.rel_id, step.reversed, rel_binding, step.node};
        for (uint32_t j = pos == 0 ? 6 : 0; j < 7; j++) CN_TRY(key_word(area, walk, ids[j]));
        for (end = pos + 1; end < view->n; end++) {
            CN_TRY(view_step(view, end, &step));
            if (step.has_rel) break;
        }
        for (uint32_t idx = 1; idx <= state->n_bind; idx++) {
            uint64_t count = 0, entry = 0;
            // Positions only tell how the groups split the match, and a different split is not a different match.
            CN_TRY(plan_list_get(exec_op_ctx(oper)->arena, state->bindings, idx - 1, &entry));
            if (entry & PLAN_PATH_BIND_POS) continue;
            for (uint64_t i = pos; i < end; i++) {
                bool rel = false, node = false;
                CN_TRY(view_step(view, i, &step));
                CN_TRY(binds(oper, &step, idx, &rel, &node));
                count += node;
            }
            if (count == 0) continue;
            CN_TRY(key_word(area, walk, idx));
            CN_TRY(key_word(area, walk, count));
        }
        CN_TRY(key_word(area, walk, 0));
    }
    return CN_OK;
}

/* Whether the row has already emitted the match: a hash hit counts only when the kept key is equal word by word. Gives
 * the free slot and the hashes and length of the key for dup_keep. */
static cn_status dup_find(exec_op *oper, const struct path_view *view, struct key_walk *key, uint64_t *slot, bool *seen)
{
    const struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct htab *tab = &area->dup_tab;
    *key = (struct key_walk){.hash = {0x6A09E667F3BCC908ull, 0xBB67AE8584CAA73Bull}, .op = KEY_HASH};
    CN_TRY(match_key(oper, view, key));
    key->hash[0] &= exec_path_key_mask;
    key->hash[1] &= exec_path_key_mask;
    *seen = false;
    for (uint64_t at = mix(key->hash[0], key->hash[1]) & (tab->cap - 1);; at = (at + 1) & (tab->cap - 1)) {
        struct hslot entry;
        uint64_t len = 0;
        CN_TRY(pc_array_get(&tab->slots, at, &entry));
        if (entry.gen != state->gen) {
            *slot = at;
            return CN_OK;
        }
        if (entry.key1 != key->hash[0] || entry.key2 != key->hash[1]) continue;
        CN_TRY(pc_array_get(&area->keys, entry.id1 - 1, &len));
        if (len != key->n) continue;
        struct key_walk cmp = {.at = entry.id1, .op = KEY_CMP, .equal = true};
        CN_TRY(match_key(oper, view, &cmp));
        if (cmp.equal) {
            *seen = true;
            return CN_OK;
        }
    }
}

/* Keeps the key of the emitted match, its length and then its words, in the row's key spill. */
static cn_status dup_keep(exec_op *oper, const struct path_view *view, const struct key_walk *key, uint64_t slot)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    uint64_t first = state->n_key_words;
    CN_TRY(pc_array_set(&area->keys, first, &key->n));
    struct key_walk put = {.at = first + 1, .op = KEY_PUT};
    CN_TRY(match_key(oper, view, &put));
    state->n_key_words = put.at;
    return h_put(&exec_op_ctx(oper)->run, &area->dup_tab, state->gen, slot, key->hash[0], key->hash[1], first);
}

/* Offers a complete path that reached an accepting state. It is emitted when its end still wants a path of that length
 * and the path predicate keeps it. CN_PENDING when out was emitted first; the path must then be offered again. */
static cn_status offer(exec_op *oper, const struct path_view *view, uint64_t len)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct step last;
    uint64_t id = 0;
    struct end_rec rec;
    bool valid = true;
    CN_TRY(view_step(view, view->n - 1, &last));
    CN_TRY(end_get(oper, last.node, &id, &rec));
    if (state->known && !(rec.flags & END_KNOWN)) return CN_OK;
    if (end_done(state, &rec, len)) return CN_OK;
    // A depth-first path keeps the mode as it grows; a rebuilt walk is checked whole.
    if (view->reversed) CN_TRY(path_valid(oper, view->arr, view->n, &valid));
    struct key_walk key = {0};
    uint64_t slot = 0;
    bool seen = false;
    if (valid && state->ambiguous) CN_TRY(dup_find(oper, view, &key, &slot, &seen));
    // The end of a rebuilt walk has passed before the walk was rebuilt.
    if (valid && !seen && !(state->end_pred && view->reversed)) CN_TRY(path_test(oper, view, &valid));
    if (!valid || seen) return CN_OK;
    // The key is kept only once the match is emitted, because a full batch makes the next push offer the same match
    // again.
    CN_TRY(emit(oper, view));
    if (state->ambiguous) CN_TRY(dup_keep(oper, view, &key, slot));
    if (rec.best == NONE) rec.best = len;
    if (len != rec.last_len) rec.lengths++, rec.last_len = len;
    rec.count++;
    if ((rec.flags & END_KNOWN) && !(rec.flags & END_COMPLETE) && end_complete(state, &rec)) {
        rec.flags |= END_COMPLETE;
        state->n_open--;
    }
    return pc_array_set(&area->ends, id, &rec);
}

static cn_status cancelled(exec_op *oper, uint64_t *steps)
{
    const struct run_ctx *run = &exec_op_ctx(oper)->run;
    if (++*steps % CANCEL_STEPS == 0 && run->cancel != nullptr && atomic_load(run->cancel) != 0)
        return CN_ERR_CANCELLED;
    return CN_OK;
}

static cn_status accepting(exec_op *oper, uint32_t at_state, uint64_t node, bool *out)
{
    struct path_state *state = path_of(oper);
    CN_TRY(pc_bitmap_test(&area_of(state)->accept, at_state, out));
    *out = *out && (!state->to_bound || node == state->target);
    return CN_OK;
}

/* Breadth-first search over (node, state). */

/* Reaches (node, state) at level from pair from over the step. A new pair, or a new level of a known one, is queued,
 * and an accepting one is listed; edges keep its predecessors. */
static cn_status reach(exec_op *oper, const struct step *step, uint64_t from, uint64_t level)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct run_ctx *run = &exec_op_ctx(oper)->run;
    uint64_t slot = 0, id = 0;
    struct pair pair;
    CN_TRY(h_find(&area->pair_tab, state->gen, step->node, step->state, &slot, &id));
    bool queue = true;
    if (id == NONE) {
        id = state->n_pairs++;
        pair = (struct pair){.node = step->node, .state = step->state, .n_levels = 1, .last_level = level};
        CN_TRY(h_put(run, &area->pair_tab, state->gen, slot, step->node, step->state, id));
    } else {
        CN_TRY(pc_array_get(&area->pairs, id, &pair));
        queue = pair.last_level != level;
        if (queue && pair.n_levels >= (state->bfs_k_walk ? state->k : 1)) return CN_OK;
        if (!queue && !state->all_edges) return CN_OK;
        if (queue) pair.n_levels++, pair.last_level = level;
    }
    if (from != NONE && state->need_edges) {
        struct edge edge = {.from = from,
                            .level = level,
                            .next = pair.edges,
                            .src = step->src,
                            .type = step->type,
                            .dst = step->dst,
                            .rel_id = step->rel_id,
                            .move = step->move,
                            .has_rel = step->has_rel,
                            .reversed = step->reversed};
        CN_TRY(pc_array_set(&area->edges, state->n_edges, &edge));
        pair.edges = ++state->n_edges;
    }
    CN_TRY(pc_array_set(&area->pairs, id, &pair));
    if (!queue) return CN_OK;
    CN_TRY(pc_array_set(&area->queue, state->n_queue++, &(struct qent){id, level}));
    bool accepted = false;
    CN_TRY(accepting(oper, step->state, step->node, &accepted));
    if (accepted) CN_TRY(pc_array_set(&area->accepts, state->n_accepts++, &(struct qent){id, level}));
    return CN_OK;
}

static cn_status expand_pair(exec_op *oper, const struct qent *entry, bool rels, uint64_t *steps)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct pair pair;
    uint64_t head = 0;
    CN_TRY(pc_array_get(&area->pairs, entry->pair, &pair));
    CN_TRY(pc_array_get(&area->heads, pair.state, &head));
    for (uint64_t move = head; move != 0;) {
        struct move_def def;
        CN_TRY(pc_array_get(&area->moves, move - 1, &def));
        if ((def.direction != 0) == rels) {
            struct adj_cursor cur = {0};
            for (;;) {
                struct step step;
                bool found = false;
                CN_TRY(cancelled(oper, steps));
                CN_TRY(adj_next(oper, pair.node, (uint32_t)(move - 1), &cur, &step, &found, false));
                if (!found) break;
                CN_TRY(reach(oper, &step, entry->pair, entry->level + (rels ? 1 : 0)));
            }
            range_end(state);
        }
        move = def.next;
    }
    return CN_OK;
}

/* The reverse queue uses the match-key array until enumeration begins. The high bit is used to separate reverse
 * distances from the forward pair ids in the same paged table. */
static constexpr uint64_t REVERSE_STATE = UINT64_C(1) << 63;

struct reverse_search {
    uint64_t first, end, depth;
    bool met;
};

static cn_status reverse_add(exec_op *oper, struct reverse_search *back, uint64_t node, uint64_t at)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    uint64_t slot, id;
    CN_TRY(h_find(&area->pair_tab, state->gen, node, at | REVERSE_STATE, &slot, &id));
    if (id != NONE) return CN_OK;
    CN_TRY(h_put(&exec_op_ctx(oper)->run, &area->pair_tab, state->gen, slot, node, at | REVERSE_STATE, back->depth));
    CN_TRY(pc_array_set(&area->keys, back->end++, &node));
    CN_TRY(pc_array_set(&area->keys, back->end++, &at));
    CN_TRY(h_find(&area->pair_tab, state->gen, node, at, &slot, &id));
    if (id != NONE) back->met = true;
    return CN_OK;
}

static cn_status reverse_level(exec_op *oper, struct reverse_search *back, bool rels, uint64_t *steps)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    const uint64_t end = back->end;
    if (rels) back->depth++;
    for (uint64_t pos = back->first; pos < (rels ? end : back->end); pos += 2) {
        uint64_t node, at;
        CN_TRY(pc_array_get(&area->keys, pos, &node));
        CN_TRY(pc_array_get(&area->keys, pos + 1, &at));
        for (uint32_t i = 0; i < state->n_moves; i++) {
            struct move_def def;
            CN_TRY(pc_array_get(&area->moves, i, &def));
            if (def.to != at || (def.direction != 0) != rels) continue;
            struct adj_cursor cur = {0};
            for (;;) {
                struct step step;
                bool found;
                CN_TRY(cancelled(oper, steps));
                CN_TRY(adj_next(oper, node, i, &cur, &step, &found, true));
                if (!found) break;
                CN_TRY(reverse_add(oper, back, step.node, def.from));
            }
            range_end(state);
        }
    }
    if (rels) back->first = end;
    return CN_OK;
}

static cn_status reverse_start(exec_op *oper, struct reverse_search *back, uint64_t *steps)
{
    struct path_state *state = path_of(oper);
    if (!state->to_bound || state->rdf || (state->path_pred && !state->end_pred) ||
        (state->selector != PLAN_SELECT_ANY_SHORTEST && state->selector != PLAN_SELECT_ALL_SHORTEST))
        return CN_OK;
    struct path_area *area = area_of(state);
    for (uint32_t i = 0; i < state->n_moves; i++) {
        struct move_def def;
        CN_TRY(pc_array_get(&area->moves, i, &def));
        if (def.pred || def.row_pred) return CN_OK;
    }
    for (uint32_t i = 0; i < state->n_moves; i++) {
        struct move_def def;
        bool accept;
        CN_TRY(pc_array_get(&area->moves, i, &def));
        CN_TRY(pc_bitmap_test(&area->accept, def.to, &accept));
        if (accept) CN_TRY(reverse_add(oper, back, state->target, def.to));
    }
    return reverse_level(oper, back, false, steps);
}

static cn_status reverse_distance(const struct path_state *state, const struct qent *entry, uint64_t *distance)
{
    struct path_area *area = area_of(state);
    struct pair pair;
    uint64_t slot;
    CN_TRY(pc_array_get(&area->pairs, entry->pair, &pair));
    return h_find(&area->pair_tab, state->gen, pair.node, pair.state | REVERSE_STATE, &slot, distance);
}

/* Level by level: first the moves without a relationship within the level, then the next level. It stops early once a
 * bound target is reached under a shortest selector. */
static cn_status bfs_run(exec_op *oper)
{
    const struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    uint64_t steps = 0;
    struct step start = {.node = state->start};
    CN_TRY(reach(oper, &start, NONE, 0));
    struct reverse_search back = {0};
    CN_TRY(reverse_start(oper, &back, &steps));
    for (uint64_t level_start = 0; level_start < state->n_queue;) {
        struct qent entry;
        CN_TRY(pc_array_get(&area->queue, level_start, &entry));
        uint64_t level = entry.level;
        uint64_t pos = level_start;
        for (; pos < state->n_queue; pos++) {
            CN_TRY(pc_array_get(&area->queue, pos, &entry));
            if (entry.level != level) break;
            CN_TRY(expand_pair(oper, &entry, false, &steps));
        }
        if (level >= state->max_hops || (state->to_bound && !state->bfs_k_walk && state->n_accepts > 0)) break;
        uint64_t level_end = pos;
        if (back.end && !back.met) {
            for (pos = level_start; pos < level_end && !back.met; pos++) {
                uint64_t distance;
                CN_TRY(pc_array_get(&area->queue, pos, &entry));
                CN_TRY(reverse_distance(state, &entry, &distance));
                back.met = distance != NONE;
            }
            while (!back.met && (back.end - back.first) / 2 < level_end - level_start) {
                CN_TRY(reverse_level(oper, &back, true, &steps));
                if (back.first == back.end) return CN_OK;
                CN_TRY(reverse_level(oper, &back, false, &steps));
            }
        }
        // All shortest walks cross the meeting level. Keep the order of their forward predecessors for ties.
        for (pos = level_start; pos < level_end; pos++) {
            CN_TRY(pc_array_get(&area->queue, pos, &entry));
            if (back.met) {
                uint64_t distance;
                CN_TRY(reverse_distance(state, &entry, &distance));
                if (distance != back.depth) continue;
            }
            CN_TRY(expand_pair(oper, &entry, true, &steps));
        }
        if (back.met && back.depth) back.depth--;
        level_start = level_end;
    }
    return CN_OK;
}

/* Pops the top of the backward walk. The frame below it takes another edge, so its relationship leaves the set of the
 * trail. */
static cn_status back_pop(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    if (state->depth == 0) {
        state->depth = NONE;
        state->side_on = 0;
        return CN_OK;
    }
    if (state->mode == PLAN_PATH_TRAIL) CN_TRY(side_track(oper, &area_of(state)->bframes, state->depth - 1, -1));
    state->depth--;
    return CN_OK;
}

/* Walks the predecessor edges back from the accept entry, offering every path that reaches the start at level 0. */
static cn_status accept_paths(exec_op *oper, const struct qent *entry)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct pc_array *arr = &area->bframes;
    struct frame top;
    uint64_t steps = 0;
    if (state->depth == NONE) {
        struct pair pair;
        CN_TRY(pc_array_get(&area->pairs, entry->pair, &pair));
        top = (struct frame){.step = {.node = pair.node, .state = pair.state},
                             .pair = entry->pair,
                             .level = entry->level,
                             .edge = pair.edges};
        CN_TRY(pc_array_set(arr, 0, &top));
        state->depth = 0;
    }
    while (state->depth != NONE) {
        CN_TRY(cancelled(oper, &steps));
        CN_TRY(pc_array_get(arr, state->depth, &top));
        if (top.pair == 0 && top.level == 0) {
            top.step.has_rel = 0;
            top.step.move = 0;
            CN_TRY(pc_array_set(arr, state->depth, &top));
            struct path_view view = {arr, state->depth + 1, true};
            CN_TRY(offer(oper, &view, entry->level));
            CN_TRY(back_pop(oper));
            struct frame end;
            struct end_rec rec;
            uint64_t id = 0;
            CN_TRY(pc_array_get(arr, 0, &end));
            CN_TRY(end_get(oper, end.step.node, &id, &rec));
            if (end_done(state, &rec, entry->level)) {
                state->depth = NONE;
                state->side_on = 0;
            }
            continue;
        }
        bool pushed = false;
        while (top.edge != 0 && !pushed) {
            struct edge edge;
            CN_TRY(pc_array_get(&area->edges, top.edge - 1, &edge));
            top.edge = edge.next;
            if (edge.level != top.level) continue;
            top.step.src = edge.src, top.step.type = edge.type, top.step.dst = edge.dst, top.step.rel_id = edge.rel_id;
            top.step.move = edge.move, top.step.has_rel = edge.has_rel, top.step.reversed = edge.reversed;
            bool ok = true;
            // A trail has no relationship twice, and no pair twice at one level (a loop of moves without a
            // relationship).
            if (state->side_on && edge.has_rel && state->mode == PLAN_PATH_TRAIL) {
                uint64_t key[2], before = 0;
                bool has = false;
                CN_TRY(side_key(oper, false, &top.step, false, false, key, &has));
                CN_TRY(side_count(oper, false, key, 0, &before));
                ok = before == 0;
            }
            for (uint64_t i = state->depth;
                 i > 0 && ok && !state->side_on && edge.has_rel && state->mode == PLAN_PATH_TRAIL; i--) {
                struct frame below;
                CN_TRY(pc_array_get(arr, i - 1, &below));
                ok = !below.step.has_rel || !same_rel(&below.step, &top.step);
            }
            for (uint64_t i = state->depth + 1; i > 0 && ok && !edge.has_rel; i--) {
                struct frame below;
                CN_TRY(pc_array_get(arr, i - 1, &below));
                if (below.level != top.level) break;
                ok = below.pair != edge.from;
            }
            if (!ok) continue;
            struct pair pred;
            CN_TRY(pc_array_get(&area->pairs, edge.from, &pred));
            CN_TRY(pc_array_set(arr, state->depth, &top));
            if (state->mode == PLAN_PATH_TRAIL) CN_TRY(side_track(oper, arr, state->depth, 1));
            struct frame next = {.step = {.node = pred.node, .state = pred.state},
                                 .pair = edge.from,
                                 .level = top.level - edge.has_rel,
                                 .edge = pred.edges};
            CN_TRY(pc_array_set(arr, ++state->depth, &next));
            pushed = true;
        }
        if (!pushed) CN_TRY(back_pop(oper));
    }
    return CN_OK;
}

/* The path of no step at node, enough for what reads only an end. */
static cn_status end_view(const struct path_state *state, uint64_t node, struct path_view *view)
{
    struct pc_array *arr = &area_of(state)->bframes;
    *view = (struct path_view){arr, 1, false};
    return pc_array_set(arr, 0, &(struct frame){.step = {.node = node}});
}

/* Offers the paths of each accept entry in level order. Under a mode other than WALK, an end whose shortest walks all
 * break the mode is left to the length-ordered search. */
static cn_status accepts_run(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    bool shortest = state->selector == PLAN_SELECT_REACHABLE || state->selector == PLAN_SELECT_ANY_SHORTEST ||
                    state->selector == PLAN_SELECT_ALL_SHORTEST;
    for (; state->ai < state->n_accepts; state->ai++) {
        struct qent entry;
        struct pair pair;
        struct end_rec rec;
        uint64_t id = 0;
        CN_TRY(pc_array_get(&area->accepts, state->ai, &entry));
        CN_TRY(pc_array_get(&area->pairs, entry.pair, &pair));
        CN_TRY(end_get(oper, pair.node, &id, &rec));
        if (end_done(state, &rec, entry.level)) continue;
        if (state->end_pred && state->depth == NONE) {
            struct path_view end;
            bool pass = false;
            CN_TRY(end_view(state, pair.node, &end));
            CN_TRY(path_test(oper, &end, &pass));
            if (!pass) continue;
        }
        if (shortest) {
            if (rec.first_best == NONE) rec.first_best = entry.level;
            CN_TRY(pc_array_set(&area->ends, id, &rec));
            if (entry.level != rec.first_best) continue;
        }
        CN_TRY(accept_paths(oper, &entry));
        state->depth = NONE;
        state->side_on = 0;
    }
    if (state->mode == PLAN_PATH_WALK || !shortest) return CN_OK;
    state->round = NONE;
    for (uint64_t i = 0; i < state->n_ends; i++) {
        struct end_rec rec;
        CN_TRY(pc_array_get(&area->ends, i, &rec));
        if (rec.count != 0 || rec.first_best == NONE) continue;
        rec.flags |= END_KNOWN;
        rec.best = NONE;
        state->n_open++;
        if (rec.first_best < state->round) state->round = rec.first_best;
        CN_TRY(pc_array_set(&area->ends, i, &rec));
    }
    state->known = 1;
    return CN_OK;
}

/* Depth-first search. When round is NONE, it gives every accepted path (ALL); otherwise it goes round by round and
 * gives the accepted paths of exactly round relationships, until the known ends are served or no path reaches the
 * round's length. */
static cn_status dfs_run(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    struct pc_array *arr = &area->frames;
    uint64_t steps = 0;
    for (;;) {
        if (state->depth == NONE) {
            struct frame start = {.step = {.node = state->start}};
            CN_TRY(pc_array_set(arr, 0, &start));
            state->depth = 0;
            state->reached = 0;
        }
        while (state->depth != NONE) {
            struct frame top;
            CN_TRY(cancelled(oper, &steps));
            CN_TRY(pc_array_get(arr, state->depth, &top));
            if (!top.entered) {
                bool accepted = false;
                CN_TRY(accepting(oper, top.step.state, top.step.node, &accepted));
                if (state->round == NONE || top.len == state->round) {
                    state->reached = 1;
                    struct path_view view = {arr, state->depth + 1, false};
                    if (accepted && top.len >= state->min_hops) CN_TRY(offer(oper, &view, top.len));
                }
                top.entered = 1;
                if (top.move == 0) CN_TRY(pc_array_get(&area->heads, top.step.state, &top.move));
            }
            bool pushed = false;
            while (top.move != 0 && !pushed) {
                struct move_def def;
                CN_TRY(pc_array_get(&area->moves, top.move - 1, &def));
                struct step step;
                bool found = false;
                if (def.direction == 0 || (top.len < state->max_hops && top.len < state->round))
                    CN_TRY(adj_next(oper, top.step.node, (uint32_t)(top.move - 1), &top.cur, &step, &found, false));
                if (!found) {
                    range_end(state);
                    top.move = def.next;
                    top.cur = (struct adj_cursor){0};
                    continue;
                }
                bool ok = false;
                CN_TRY(may_extend(oper, &step, &ok));
                if (!ok) continue;
                range_end(state);
                CN_TRY(pc_array_set(arr, state->depth, &top));
                struct frame child = {.step = step, .len = top.len + step.has_rel};
                CN_TRY(pc_array_set(arr, ++state->depth, &child));
                CN_TRY(side_track(oper, arr, state->depth, 1));
                pushed = true;
            }
            if (!pushed) {
                range_end(state);
                CN_TRY(side_track(oper, arr, state->depth, -1));
                state->depth = state->depth == 0 ? NONE : state->depth - 1;
            }
        }
        if (state->round >= state->max_hops || !state->reached || (state->known && state->n_open == 0)) return CN_OK;
        state->round++;
    }
}

/* Per input row. */

/* The node or term in col; *live is false for null, unbound or a node of another graph. */
static cn_status node_in(exec_op *oper, uint32_t col, uint64_t absent, uint64_t *node, bool *live)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    val_ref value;
    uint8_t *buf = area_of(state)->terms[0];
    CN_TRY(exec_cell_read(ctx, state->input, col, state->row, buf, &value));
    if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND) {
        *live = false;
        return CN_OK;
    }
    if (!state->rdf) {
        *live = *live && value.tag == FMT_TAG_NODE && exec_u64_at(value.u.raw, 0) == state->graph;
        if (*live) *node = exec_u64_at(value.u.raw, 1);
        return CN_OK;
    }
    bool found = false;
    CN_TRY(store_term_find(ctx->txn, state->graph, &value, &found, node));
    if (!found) *node = absent;
    return CN_OK;
}

static cn_status excluded_add(exec_op *oper, const val_ref *value)
{
    const struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    if (value->tag != FMT_TAG_RELATIONSHIP) return CN_OK;
    uint64_t rel_id = exec_u64_at(value->u.raw, 4);
    return set_add(&exec_op_ctx(oper)->run, &area->excl_tab, state->gen, rel_id, 0);
}

/* The relationships bound elsewhere in the uniqueness scope, either single ones or lists. */
static cn_status excluded_load(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, state->bound_rels, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t col = 0;
        val_ref value;
        CN_TRY(plan_list_get(ctx->arena, state->bound_rels, i, &col));
        CN_TRY(exec_cell_read(ctx, state->input, (uint32_t)col, state->row, area_of(state)->value, &value));
        if (value.tag != FMT_TAG_LIST && !(value.tag == FMT_TAG_LOB_REF)) {
            CN_TRY(excluded_add(oper, &value));
            continue;
        }
        struct val_items *items = &area_of(state)->items;
        CN_TRY(val_items_open(items, &value, ctx->run.pool));
        for (;;) {
            val_ref key, item;
            cn_status status = val_items_next(items, &key, &item);
            if (status == CN_EOF) break;
            CN_TRY(status);
            CN_TRY(excluded_add(oper, &item));
        }
    }
    return CN_OK;
}

/* The graph of the walk for this row: the value of graph_expr, or else what open set. */
static cn_status graph_load(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->graph_pred == 0) return CN_OK;
    val_ref value;
    bool found = false;
    uint64_t id = 0;
    CN_TRY(exec_exprs_eval(ctx, state->exprs, state->graph_pred - 1, state->input, state->row, &value));
    state->graph_mode = G_NONE;
    if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND) return CN_OK;
    CN_TRY(store_term_find(ctx->txn, state->graph, &value, &found, &id));
    if (found) {
        state->graph_mode = G_ONE;
        state->row_graph = id;
    }
    return CN_OK;
}

static cn_status row_init(exec_op *oper, bool *live)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    *live = true;
    CN_TRY(node_in(oper, state->from_col, START_ABSENT, &state->start, live));
    if (*live && state->to_bound) CN_TRY(node_in(oper, state->to_col, TARGET_ABSENT, &state->target, live));
    if (!*live) return CN_OK;
    state->gen++;
    area->pair_tab.count = area->end_tab.count = area->excl_tab.count = area->dup_tab.count = 0;
    state->n_pairs = state->n_edges = state->n_queue = state->n_accepts = state->n_ends = 0;
    state->ai = 0;
    state->n_key_words = 0;
    state->n_open = 0;
    state->known = 0;
    state->depth = NONE;
    state->side_on = 0;
    state->round = NONE;
    if (!state->rdf) CN_TRY(excluded_load(oper));
    CN_TRY(graph_load(oper));
    bool walk = state->mode == PLAN_PATH_WALK;
    bool shortest = state->selector == PLAN_SELECT_REACHABLE || state->selector == PLAN_SELECT_ANY_SHORTEST ||
                    state->selector == PLAN_SELECT_ALL_SHORTEST;
    state->bfs_k_walk = !shortest && walk;
    if (state->selector == PLAN_SELECT_ALL || (state->path_pred != 0 && !state->end_pred) || state->min_hops ||
        (!shortest && !walk)) {
        state->phase = P_DFS;
        state->round = state->selector == PLAN_SELECT_ALL ? NONE : 0;
        if (state->to_bound && state->selector != PLAN_SELECT_ALL) {
            uint64_t id = 0;
            struct end_rec rec;
            CN_TRY(end_get(oper, state->target, &id, &rec));
            rec.flags |= END_KNOWN;
            CN_TRY(pc_array_set(&area->ends, id, &rec));
            state->known = 1;
            state->n_open = 1;
        }
        if (state->round == NONE) return CN_OK;
        // A walk search runs first: no path is shorter than the shortest walk, so the rounds start at that length.
        state->phase = P_BFS;
        state->need_edges = state->all_edges = state->bfs_k_walk = 0;
        return CN_OK;
    }
    bool output = state->path_col != PLAN_COL_NONE || state->n_bind != 0;
    state->need_edges = !(state->selector == PLAN_SELECT_REACHABLE && walk && !output);
    state->all_edges = !walk || state->selector == PLAN_SELECT_ALL_SHORTEST || !shortest;
    state->phase = P_BFS;
    return CN_OK;
}

/* The length of the shortest walk to an end that the search may serve, or NONE when there is none. */
static cn_status first_round(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct path_area *area = area_of(state);
    for (uint64_t i = 0; i < state->n_accepts; i++) {
        struct qent entry;
        struct pair pair;
        CN_TRY(pc_array_get(&area->accepts, i, &entry));
        CN_TRY(pc_array_get(&area->pairs, entry.pair, &pair));
        if (state->to_bound && pair.node != state->target) continue;
        state->round = entry.level;
        return CN_OK;
    }
    state->round = NONE;
    return CN_OK;
}

static cn_status run_row(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    if (state->phase == P_INIT) {
        bool live = false;
        CN_TRY(row_init(oper, &live));
        if (!live) return CN_OK;
    }
    if (state->phase == P_BFS) {
        CN_TRY(bfs_run(oper));
        state->phase = P_ACCEPTS;
        if (state->round != NONE) {
            CN_TRY(first_round(oper));
            if (state->round == NONE) return CN_OK;
            state->phase = P_DFS;
        }
    }
    if (state->phase == P_ACCEPTS) {
        if (!state->need_edges) {
            // Reachability without paths: one row per end, using the start's own one-step view.
            for (; state->ai < state->n_accepts; state->ai++) {
                struct qent entry;
                struct pair pair;
                struct path_view end;
                CN_TRY(pc_array_get(&area_of(state)->accepts, state->ai, &entry));
                CN_TRY(pc_array_get(&area_of(state)->pairs, entry.pair, &pair));
                CN_TRY(end_view(state, pair.node, &end));
                CN_TRY(offer(oper, &end, entry.level));
            }
            return CN_OK;
        }
        CN_TRY(accepts_run(oper));
        if (state->n_open == 0) return CN_OK;
        state->depth = NONE;
        state->side_on = 0;
        state->phase = P_DFS;
    }
    if (state->phase == P_DFS) CN_TRY(dfs_run(oper));
    return CN_OK;
}

static cn_status path_push(exec_op *oper, struct exec_batch *batch)
{
    struct path_state *state = path_of(oper);
    state->input = batch;
    cn_status status = CN_OK;
    while (status == CN_OK && state->pos < exec_live_count(batch)) {
        state->row = exec_live_row(batch, state->pos);
        status = run_row(oper);
        range_end(state);
        if (status == CN_ERR_NO_FRAME) {
            // Refused at any point of the search: it finds the same paths in the same order from the start of the row.
            state->phase = P_INIT;
            state->skip = state->given;
            if (state->inl != nullptr) exec_inline_row_done(state->inl);
        }
        if (status != CN_OK) break;
        state->phase = P_INIT;
        state->given = 0;
        state->pos++;
    }
    // Adjacency is read again from the kept key, so no pin outlives the call.
    iter_end(state);
    CN_TRY(status);
    state->pos = 0;
    return CN_OK;
}

/* When parked, the handles of the containers live in one forward stream and every slab goes back. The search resumes
 * from them as it does after a full output batch, since adjacency resumes from kept keys and the rest is rebuilt. */
static cn_status path_park(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->parked || state->slab.ptr == nullptr) return CN_OK;
    struct path_area *area = area_of(state);
    struct pc_array *arrays[N_ARRAYS];
    iter_end(state);
    arrays_of(area, arrays);
    for (uint32_t i = 0; i < N_ARRAYS; i++) CN_TRY(pc_array_park(arrays[i]));
    struct tmp_stream image;
    CN_TRY(tmp_stream_create(&ctx->run, TMP_FORWARD, &image));
    cn_status status = tmp_stream_append(&image, (cn_slice){(const uint8_t *)area, KEPT_BYTES});
    if (status == CN_OK) status = tmp_stream_seal(&image);
    if (status != CN_OK) {
        tmp_stream_drop(&image);
        return status;
    }
    tmp_stream_save(&image, state->image);
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
    if (state->eval_slab.ptr != nullptr) {
        eval_reset(oper);
        exec_op_slab_put(oper, state->eval_slab);
        state->eval_slab = (mem_slab){0};
    }
    state->types_ready = 0;
    state->parked = 1;
    return CN_OK;
}

/* Loads the handles back into a fresh area. The image is dropped either way: a failed load leaves no handle, and the
 * pages of the containers go with the statement's temp space. */
static cn_status kept_load(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct tmp_stream image;
    struct tmp_reader reader;
    state->parked = 0;
    CN_TRY(tmp_stream_load(&ctx->run, state->image, &image));
    cn_status status = state->slab.ptr == nullptr ? exec_op_slab(oper, &state->slab) : CN_OK;
    if (status == CN_OK) {
        memset(area_of(state), 0, KEPT_BYTES);
        status = tmp_reader_open(&image, &reader);
    }
    if (status != CN_OK) {
        tmp_stream_drop(&image);
        return status;
    }
    uint8_t *area = (uint8_t *)area_of(state);
    for (uint32_t done = 0; done < KEPT_BYTES && status == CN_OK;) {
        uint32_t got = 0;
        status = tmp_stream_read(&reader, area + done, KEPT_BYTES - done, &got);
        if (status == CN_EOF) status = CN_ERR_CORRUPT_TEMP;
        done += got;
    }
    tmp_reader_close(&reader);
    tmp_stream_drop(&image);
    if (status != CN_OK) memset(area, 0, KEPT_BYTES);
    return status;
}

static cn_status path_unpark(exec_op *oper)
{
    const struct path_state *state = path_of(oper);
    if (state->parked) CN_TRY(kept_load(oper));
    return state->eval_slab.ptr != nullptr ? CN_OK : eval_open(oper);
}

static void path_close(exec_op *oper)
{
    struct path_state *state = path_of(oper);
    if (state->parked) (void)kept_load(oper);
    if (state->slab.ptr != nullptr) {
        struct pc_array *arrays[N_ARRAYS];
        iter_end(state);
        arrays_of(area_of(state), arrays);
        for (uint32_t i = 0; i < N_ARRAYS; i++) pc_array_close(arrays[i]);
        exec_op_slab_put(oper, state->slab);
        state->slab = (mem_slab){0};
    }
    if (state->eval_slab.ptr != nullptr) {
        eval_reset(oper);
        exec_op_slab_put(oper, state->eval_slab);
        state->eval_slab = (mem_slab){0};
    }
    exec_inline_close(state->inl);
    state->inl = nullptr;
}

const exec_vtab exec_path_vtab = {path_open, path_push, nullptr, path_park, path_unpark, path_close};
