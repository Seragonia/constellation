#include "exec_internal.h"

/* Scan and Seek: one key range at a time through a store iterator, resumed from its last key after a full output
 * batch. A Scan or Seek with a child runs its ranges once per input row and keeps the row's cells in front. */

enum : uint32_t { PROBE_BYTES = FMT_INLINE_VALUE_MAX + 16 };
enum : uint8_t { SRC_NODES = 1, SRC_LABEL, SRC_RELS, SRC_RTYPE, SRC_SEEK, SRC_INDEX, SRC_QUAD };
/* Quads: the graph column holds the default graph (0), any named graph, or the listed graphs. With merge, the default
 * graph is the merge of the listed ones (FROM), so a triple found in an earlier listed graph is not repeated. */
enum : uint8_t { G_DEFAULT = 1, G_NAMED, G_LISTED };
enum : uint32_t { TERM_BYTES = FMT_INLINE_VALUE_MAX + 1 };

struct scan_area {
    struct store_iter iter;
    struct store_iter side;
    union {
        uint64_t types[EXEC_TYPES_MAX];
        struct {
            struct fn_iter each_iter;
            struct pc_array seen;
            val_ref each_list;
            uint8_t each_bytes[FMT_INLINE_VALUE_MAX];
        };
    };
    union {
        struct exec_label_insn prog[EXEC_LABEL_PROG_MAX]; /* a label program: a Scan with one has no column batches */
        struct fmt_block block; /* a column Scan's element block: no label program is compiled */
    };
    bool stack[EXEC_LABEL_PROG_MAX];
    uint64_t labels[EXEC_LABEL_PROG_MAX + 1]; /* of the node tested: its first label and those the program names */
    val_ref probe[CAT_PROPS_MAX];
    uint8_t probe_bytes[CAT_PROPS_MAX][PROBE_BYTES];
    uint8_t low[FMT_KEY_MAX];
    uint8_t high[FMT_KEY_MAX];
    uint8_t resume[FMT_KEY_MAX];
    uint64_t quad[3];       /* the bound s, p, o term ids */
    struct pc_array graphs; /* the listed graphs the database holds: their distinct ids, in list order */
    uint64_t listed;        /* the id of the range's listed graph */
    uint8_t terms[4][TERM_BYTES];
    struct exec_vprog vprog; /* the predicate as batch steps, for a column Scan's finished batch */
};
static_assert(sizeof(struct scan_area) <= MEM_SLAB_BYTES);

struct scan_state {
    mem_slab slab;
    struct exec_expr pred;
    uint64_t graph;
    uint64_t label;     /* SRC_LABEL: the range's label; SRC_INDEX: the index's label or type */
    uint64_t key_index; /* SRC_INDEX: the KS_KEY index component */
    uint64_t src;       /* SRC_RTYPE: the source whose range runs; next_src the first not yet read */
    uint64_t next_src;
    plan_ref keys; /* SRC_SEEK, SRC_INDEX: the compiled key expressions */
    uint32_t n_keys;
    uint32_t out_col;
    uint32_t n_prog;
    uint32_t n_types;
    uint32_t pos;
    uint64_t range;
    uint32_t n_labels;
    uint16_t tag; /* the keyspace a SRC_SEEK reads */
    uint16_t low_len, high_len, resume_len;
    uint64_t n_graphs;
    uint8_t kind, element, bounds, has_pred, has_child, iter_open, range_ready, emitted_once;
    uint8_t bound, graph_mode, merge, none; /* quads: s, p, o bits; none when a constant term is absent */
    bool each_open;
    bool each_held;  /* probe[0] is the list's item, not yet tested */
    bool whole;      /* SRC_INDEX: the row's key failed, and its range is the whole label */
    uint8_t each;    /* PLAN_NODE_SEEK_EACH: range is the position in the key's list */
    uint8_t count;   /* plan_scan.count */
    uint8_t columns; /* 0 undecided, 1 the column path, 2 the row path */
    bool early, exact;
    uint16_t unused;
    uint8_t kinds_set, row_mode; /* the properties' kinds are decided; the batches go row by row */
    uint8_t userids;             /* a Gremlin node Seek: a key is a user-supplied id first */
    uint16_t n_props_read;       /* plan_scan.props, listed in prop_slab */
    uint16_t n_cursors;          /* fewer than the properties: the last one serves the rest in turn */
    mem_slab prop_slab;
    bool checked;
    exec_op *counter; /* an Aggregate of nothing but count(*): it takes the number of rows kept */
    exec_op *consumer;
    uint32_t projected[2], n_projected, project_base;
};
static_assert(sizeof(struct scan_state) <= sizeof(((exec_op *)nullptr)->priv));

/* A property that a node Scan reads beside its elements: one forward cursor over its KS_NPROP range (property, node),
 * read one decoded block at a time and merged with the elements in node order. The scan therefore reads the range once
 * instead of descending once per node. */
struct scan_prop {
    struct store_iter iter;
    struct fmt_block block;
    struct fmt_numbers numbers;
    uint64_t key;
    uint32_t at;
    uint8_t open, done, has_low, has_high;
    uint8_t fixed;           /* the FIXED8 tag its column has in the batches, 0 for a cell column */
    struct bt_pred pred;     /* from plan_scan.prop_bounds: the first 8 bytes of the bounds' openCypher keys */
    uint8_t low[8], high[8]; /* the pred's bounds, inclusive */
    int64_t first, last;
    uint8_t test, prefix, text[FMT_INLINE_VALUE_MAX], matches[FMT_BLOCK_ROWS_MAX + 1];
    uint32_t len;
    uint32_t offsets[FMT_BLOCK_ROWS_MAX + 1];
    bool generic;
    uint8_t enc[1 + FMT_INLINE_VALUE_MAX]; /* a value's tag and body together, for val_decode */
    struct exec_group_slot groups[EXEC_GROUP_SLOTS];
};
static_assert(sizeof(struct scan_prop) <= MEM_SLAB_BYTES);
enum : uint32_t { SCAN_CURSORS_MAX = 64 };
struct scan_props {
    mem_slab slab[SCAN_CURSORS_MAX];
    uint64_t key[EXEC_SCAN_PROPS_MAX];
    uint8_t fixed[EXEC_SCAN_PROPS_MAX]; /* of a property the last cursor left */
    bool generic[EXEC_SCAN_PROPS_MAX];
    uint32_t shared; /* the property the last cursor reads, when it serves several */
};
static_assert(sizeof(struct scan_props) <= MEM_SLAB_BYTES);
/* A cursor whose rows end this far below the next node is opened again at that node, so a sparse label scan seeks. */
enum : uint64_t { PROP_GAP = FMT_BLOCK_ROWS_MAX };

static struct scan_state *scan_of(exec_op *oper)
{
    return (struct scan_state *)(void *)oper->priv;
}

static struct scan_area *area_of(const struct scan_state *state)
{
    return (struct scan_area *)state->slab.ptr;
}

static struct scan_prop *cursor_of(const struct scan_state *state, uint32_t i)
{
    return (struct scan_prop *)((const struct scan_props *)state->prop_slab.ptr)->slab[i].ptr;
}

static bool cursor_own(const struct scan_state *state, uint32_t i)
{
    return i + 1 < state->n_cursors || state->n_cursors == state->n_props_read;
}

static void prop_close(struct scan_prop *prop)
{
    if (prop->open) store_iter_close(&prop->iter);
    prop->open = 0;
}

/* The cursor of property i, at most until the next call for another property. */
static struct scan_prop *prop_of(const struct scan_state *state, uint32_t i)
{
    if (cursor_own(state, i)) return cursor_of(state, i);
    struct scan_props *props = state->prop_slab.ptr;
    struct scan_prop *prop = cursor_of(state, state->n_cursors - 1u);
    if (props->shared == i) return prop;
    prop_close(prop);
    props->fixed[props->shared] = prop->fixed;
    props->generic[props->shared] = prop->generic;
    props->shared = i;
    prop->key = props->key[i];
    prop->fixed = props->fixed[i];
    prop->generic = props->generic[i];
    prop->at = prop->block.n_rows = 0;
    prop->done = 0;
    return prop;
}

/* Opening. */

/* A LABEL that is a direct child of the program's root, with its id as compiled from its name. The program is in
 * postfix order, so each child's subtree ends at its own root, right before the next subtree or the root of the
 * program. */
static bool top_label(const struct exec_label_insn *prog, uint32_t n, uint64_t *id)
{
    for (uint32_t child = 0, at = n - 1; child < prog[n - 1].n_children; child++) {
        at--;
        if (prog[at].kind == PLAN_EXPR_LABEL) {
            *id = prog[at].id;
            return true;
        }
        for (uint32_t open = prog[at].n_children; open > 0; open += prog[at].n_children - 1) at--;
    }
    return false;
}

/* Node labels: one known LABEL reads its KS_LABEL range; an AND with a known LABEL child reads that range and tests the
 * rest; anything else scans KS_NODE and tests. */
static cn_status node_labels_open(struct exec_ctx *ctx, struct scan_state *state, plan_ref labels)
{
    struct scan_area *area = area_of(state);
    state->kind = SRC_NODES;
    if (labels == 0) return CN_OK;
    struct plan_expr top;
    CN_TRY(exec_object_get(ctx, labels, &top, sizeof top));
    CN_TRY(exec_labels_compile(ctx, labels, area->prog, EXEC_LABEL_PROG_MAX, &state->n_prog));
    if (top.kind == PLAN_EXPR_LABEL) {
        state->kind = SRC_LABEL;
        state->label = area->prog[0].id; /* resolved from its name; top.arg may be PLAN_ID_ANY */
        state->n_prog = 0;
        return CN_OK;
    }
    if (top.kind == PLAN_EXPR_AND && top_label(area->prog, state->n_prog, &state->label)) state->kind = SRC_LABEL;
    return CN_OK;
}

/* Relationship types: a plain list (one LABEL, or an OR of LABELs) reads KS_RTYPE for each type; anything else scans
 * KS_OUT and tests each type. */
static cn_status rel_types_open(struct exec_ctx *ctx, struct scan_state *state, plan_ref types)
{
    struct scan_area *area = area_of(state);
    state->kind = SRC_RELS;
    if (types == 0) return CN_OK;
    bool typed = false;
    CN_TRY(exec_types_compile(ctx, types, area->prog, &state->n_prog, area->types, &state->n_types, &typed));
    if (typed) state->kind = SRC_RTYPE;
    return CN_OK;
}

/* The graphs of list the database holds, or of them only the graph id when only is not 0, into area->graphs. */
static cn_status graphs_add(struct exec_ctx *ctx, struct scan_state *state, plan_ref list, uint64_t only)
{
    struct scan_area *area = area_of(state);
    struct pc_array seen;
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, list, &count));
    CN_TRY(pc_array_open(&seen, &ctx->run, sizeof(struct in_slot), PC_HINT_GROW));
    cn_status status = CN_OK;
    for (uint64_t i = 0; i < count && status == CN_OK; i++) {
        plan_ref expr = 0;
        bool found = false, again = false;
        uint64_t id = 0;
        status = plan_list_get(ctx->arena, list, i, &expr);
        if (status == CN_OK) status = exec_term_find(ctx, state->graph, expr, &found, &id);
        if (status != CN_OK || !found || (only != 0 && id != only)) continue;
        // The dataset is a set of graphs: a graph named twice is read once.
        const val_ref key = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)id};
        status = exec_in_probe(ctx, &seen, 0, count, VAL_CMP_CYPHER, &key, true, &again);
        if (status == CN_OK && !again) status = pc_array_set(&area->graphs, state->n_graphs++, &id);
    }
    pc_array_close(&seen);
    return status;
}

static cn_status graph_at(struct scan_state *state, uint64_t i, uint64_t *id)
{
    return pc_array_get(&area_of(state)->graphs, i, id);
}

/* The key column order of the three quad keyspaces, as positions of (s, p, o); the graph is the fourth column. */
static const uint8_t quad_order[3][3] = {{0, 1, 2}, {1, 2, 0}, {2, 0, 1}};

static uint32_t quad_index(uint16_t tag)
{
    return tag == FMT_KS_SPOG ? 0 : tag == FMT_KS_POSG ? 1 : 2;
}

static cn_status quad_open(struct exec_ctx *ctx, struct scan_state *state, const struct plan_scan *params)
{
    struct scan_area *area = area_of(state);
    struct plan_quad quad;
    CN_TRY(exec_object_get(ctx, params->quad, &quad, sizeof quad));
    state->kind = SRC_QUAD;
    area->graphs = (struct pc_array){0};
    const plan_ref terms[3] = {quad.s, quad.p, quad.o};
    for (uint32_t i = 0; i < 3; i++) {
        bool found = false;
        if (terms[i] == 0) continue;
        CN_TRY(exec_term_find(ctx, state->graph, terms[i], &found, &area->quad[i]));
        if (!found) state->none = 1;
        state->bound |= (uint8_t)(1u << i);
    }
    state->tag = (state->bound & 1) != 0   ? FMT_KS_SPOG
                 : (state->bound & 2) != 0 ? FMT_KS_POSG
                 : (state->bound & 4) != 0 ? FMT_KS_OSPG
                                           : FMT_KS_SPOG;
    if (params->graph_names) state->tag = FMT_KS_GRAPHS;
    CN_TRY(pc_array_open(&area->graphs, &ctx->run, sizeof(uint64_t), PC_HINT_GROW));
    if (quad.g == 0) {
        state->graph_mode = params->dataset == 0 ? G_DEFAULT : G_LISTED;
        state->merge = params->dataset != 0;
        return params->dataset == 0 ? CN_OK : graphs_add(ctx, state, params->dataset, 0);
    }
    struct plan_expr graph_expr;
    CN_TRY(exec_object_get(ctx, quad.g, &graph_expr, sizeof graph_expr));
    if (graph_expr.kind == PLAN_EXPR_WILDCARD) {
        state->graph_mode = params->dataset == 0 ? G_NAMED : G_LISTED;
        return params->dataset == 0 ? CN_OK : graphs_add(ctx, state, params->dataset, 0);
    }
    // One named graph, which must be among the FROM NAMED graphs when the query lists them.
    bool found = false;
    uint64_t id = 0;
    state->graph_mode = G_LISTED;
    CN_TRY(exec_term_find(ctx, state->graph, quad.g, &found, &id));
    if (!found) return CN_OK;
    if (params->dataset != 0) return graphs_add(ctx, state, params->dataset, id);
    state->n_graphs = 1;
    return pc_array_set(&area->graphs, 0, &id);
}

struct head_sink {
    struct val_sink base;
    uint8_t head[8];
    uint32_t len;
};

static cn_status head_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct head_sink *out = (struct head_sink *)(void *)sink;
    for (uint32_t i = 0; i < n && out->len < 8; i++) out->head[out->len++] = bytes[i];
    return CN_OK;
}

/* Limits the cursor zone-map range to Filter comparison of its property and a value: first 8 bytes of value's
 * openCypher key, zero-padded as the leaves' summaries, so outside the leaf's zone-map range it contains no value that
 * can compare true. Only numbers and strings, whose keys are ordered as openCypher compares them. NaN can't bound, nor
 * a call that fails: the Filter raises its error at the first row that needs it. */
static cn_status bound_add(struct exec_ctx *ctx, struct scan_state *state, plan_ref ref, bool early)
{
    struct plan_scan_bound bound;
    val_ref value;
    CN_TRY(exec_object_get(ctx, ref, &bound, sizeof bound));
    if (bound.prop >= state->n_props_read) return CN_ERR_INTERNAL;
    if (!cursor_own(state, bound.prop)) {
        state->exact = false;
        return CN_OK;
    }
    struct exec_expr program;
    CN_TRY(exec_expr_open(&program, ctx, bound.value));
    cn_status status = exec_expr_eval(&program, nullptr, 0, &value);
    if (status != CN_OK) {
        struct plan_expr expr;
        CN_TRY(exec_object_get(ctx, bound.value, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_CALL) {
            state->exact = false;
            exec_expr_close(&program);
            return CN_OK;
        }
    }
    struct head_sink sink = {{head_write}, {0}, 0};
    const bool keyed =
        status == CN_OK && (value.tag == FMT_TAG_STRING || value.tag == FMT_TAG_INTEGER || value.tag == FMT_TAG_DATE ||
                            (value.tag == FMT_TAG_FLOAT && value.u.f == value.u.f));
    if (status == CN_OK && keyed) status = val_key(&value, VAL_CMP_CYPHER, ctx->run.pool, &sink.base);
    struct scan_prop *prop = prop_of(state, bound.prop);
    if (status == CN_OK && early) {
        if (value.tag == FMT_TAG_STRING && (bound.op == PLAN_CMP_EQ || !bound.op) &&
            value.u.s.len <= sizeof prop->text && !prop->test) {
            prop->len = (uint32_t)value.u.s.len;
            if (prop->len) memcpy(prop->text, value.u.s.ptr, prop->len);
            prop->prefix = !bound.op;
            prop->test = value.tag;
        } else if (bound.op == PLAN_CMP_EQ && !prop->test &&
                   (value.tag == FMT_TAG_TRUE || value.tag == FMT_TAG_FALSE)) {
            prop->test = value.tag;
        } else if ((value.tag == FMT_TAG_INTEGER || value.tag == FMT_TAG_DATE) && bound.op &&
                   (!prop->test || prop->test == value.tag)) {
            int64_t v;
            memcpy(&v, value.u.raw, sizeof v);
            prop->test = value.tag;
            if ((bound.op == PLAN_CMP_LT && v == INT64_MIN) || (bound.op == PLAN_CMP_GT && v == INT64_MAX)) {
                prop->first = 1;
                prop->last = 0;
            } else {
                if (bound.op == PLAN_CMP_GT) v++;
                if (bound.op == PLAN_CMP_LT) v--;
                if (bound.op != PLAN_CMP_LE && bound.op != PLAN_CMP_LT && v > prop->first) prop->first = v;
                if (bound.op != PLAN_CMP_GE && bound.op != PLAN_CMP_GT && v < prop->last) prop->last = v;
            }
        } else {
            state->exact = false;
        }
    }
    exec_expr_close(&program);
    CN_TRY(status);
    if (!keyed || !bound.op) return CN_OK;
    if (bound.op != PLAN_CMP_LT && bound.op != PLAN_CMP_LE && (!prop->has_low || memcmp(sink.head, prop->low, 8) > 0)) {
        memcpy(prop->low, sink.head, 8);
        prop->has_low = 1;
    }
    if (bound.op != PLAN_CMP_GT && bound.op != PLAN_CMP_GE &&
        (!prop->has_high || memcmp(sink.head, prop->high, 8) < 0)) {
        memcpy(prop->high, sink.head, 8);
        prop->has_high = 1;
    }
    prop->pred = (struct bt_pred){
        .column = 2, .low = {prop->low, prop->has_low ? 8u : 0u}, .high = {prop->high, prop->has_high ? 8u : 0u}};
    return CN_OK;
}

static cn_status props_open(exec_op *oper, struct exec_ctx *ctx, struct scan_state *state, plan_ref list,
                            plan_ref bounds, uint16_t early)
{
    uint64_t n = 0;
    CN_TRY(plan_list_count(ctx->arena, list, &n));
    if (n == 0 || n > EXEC_SCAN_PROPS_MAX || state->has_child) return CN_ERR_INTERNAL;
    CN_TRY(exec_op_slab(oper, &state->prop_slab));
    struct scan_props *props = state->prop_slab.ptr;
    memset(props, 0, sizeof *props);
    // A slab for the elements' iterator, and two per cursor: its own and its iterator's.
    const uint32_t spare = oper->slabs_budget - oper->slabs_held;
    uint32_t cursors = spare > 2 ? (spare - 1) / 2 : 0;
    if (cursors == 0) return CN_ERR_INTERNAL;
    if (cursors > SCAN_CURSORS_MAX) cursors = SCAN_CURSORS_MAX;
    if (cursors > n) cursors = (uint32_t)n;
    for (uint32_t i = 0; i < n; i++) CN_TRY(plan_list_get(ctx->arena, list, i, &props->key[i]));
    for (uint32_t i = 0; i < cursors; i++) {
        CN_TRY(exec_op_slab(oper, &props->slab[i]));
        state->n_cursors = (uint16_t)(i + 1);
        struct scan_prop *prop = cursor_of(state, i);
        memset(prop, 0, offsetof(struct scan_prop, enc));
        prop->first = INT64_MIN;
        prop->last = INT64_MAX;
        prop->key = props->key[i];
    }
    state->n_props_read = (uint16_t)n;
    props->shared = cursors - 1;
    struct plan_sem sem;
    uint64_t n_bounds = 0;
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    state->early = state->exact = early && (sem.cmp_mode == 0 || sem.cmp_mode == VAL_CMP_CYPHER);
    CN_TRY(plan_list_count(ctx->arena, bounds, &n_bounds));
    for (uint64_t i = 0; i < n_bounds && (sem.cmp_mode == 0 || sem.cmp_mode == VAL_CMP_CYPHER); i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(ctx->arena, bounds, i, &ref));
        CN_TRY(bound_add(ctx, state, ref, i < early));
    }
    return CN_OK;
}

static cn_status scan_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct scan_state *state = scan_of(oper);
    struct plan_node node;
    struct plan_scan params;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    *state = (struct scan_state){.graph = params.graph, .out_col = params.out_col, .has_child = node.child_count > 0};
    CN_TRY(exec_op_slab(oper, &state->slab));
    if (params.predicate != 0) {
        CN_TRY(exec_expr_open(&state->pred, ctx, params.predicate));
        state->has_pred = 1;
    }
    if (params.props != 0 && params.element != PLAN_ELEMENT_NODE) return CN_ERR_INTERNAL;
    if (params.props != 0) CN_TRY(props_open(oper, ctx, state, params.props, params.prop_bounds, params.early_bounds));
    if (ctx->read_only) state->unused = params.unused;
    if (params.element == PLAN_ELEMENT_QUAD) return quad_open(ctx, state, &params);
    if (params.count != 0) {
        if (state->has_child || state->has_pred || params.props != 0) return CN_ERR_INTERNAL;
        if (params.element == PLAN_ELEMENT_RELATIONSHIP) {
            CN_TRY(rel_types_open(ctx, state, params.labels));
            if (state->n_types > 1) return CN_ERR_INTERNAL;
        } else if (params.element == PLAN_ELEMENT_NODE) {
            CN_TRY(node_labels_open(ctx, state, params.labels));
        } else
            return CN_ERR_INTERNAL;
        if (state->n_prog != 0) return CN_ERR_INTERNAL;
        state->count = 1;
        return CN_OK;
    }
    if (params.element == PLAN_ELEMENT_NODE) return node_labels_open(ctx, state, params.labels);
    if (params.element == PLAN_ELEMENT_RELATIONSHIP) return rel_types_open(ctx, state, params.labels);
    return CN_ERR_INTERNAL;
}

static cn_status seek_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct scan_state *state = scan_of(oper);
    struct plan_node node;
    struct plan_seek params;
    if (ctx->txn == nullptr) return CN_ERR_INTERNAL;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    *state = (struct scan_state){.graph = params.graph,
                                 .out_col = params.out_col,
                                 .has_child = node.child_count > 0,
                                 .kind = params.index != 0 ? SRC_INDEX : SRC_SEEK,
                                 .tag = (uint16_t)params.keyspace,
                                 .each = (node.flags & PLAN_NODE_SEEK_EACH) != 0};
    CN_TRY(exec_op_slab(oper, &state->slab));
    area_of(state)->seen = (struct pc_array){0};
    CN_TRY(exec_exprs_open(ctx, params.keys, &state->keys, &state->n_keys));
    if (state->each && state->n_keys != 1) return CN_ERR_INTERNAL;
    struct plan_sem sem;
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    state->userids = sem.cmp_mode == VAL_CMP_GREMLIN && params.keyspace == FMT_KS_NODE && params.index == 0;
    if (params.index == 0) {
        static const uint8_t cols[] = {[0] = 0,
                                       [FMT_KS_NODE & 0xFF] = 1,
                                       [FMT_KS_OUT & 0xFF] = 4,
                                       [FMT_KS_IN & 0xFF] = 4,
                                       [FMT_KS_LABEL & 0xFF] = 2,
                                       [FMT_KS_RTYPE & 0xFF] = 3};
        bool known =
            params.keyspace >= FMT_KS_NODE && params.keyspace <= FMT_KS_RTYPE && cols[params.keyspace & 0xFF] != 0;
        if (!known || state->n_keys == 0 || state->n_keys > cols[params.keyspace & 0xFF]) return CN_ERR_INTERNAL;
        return CN_OK;
    }
    struct cat_entry entry;
    struct cat_index index;
    /* Catalog ids come from one sequence, so an id names the KS_KEY entries of either an index or a constraint. */
    cn_status status = store_catalog_get(ctx->txn, CAT_INDEX, params.index, &entry);
    if (status == CN_OK) {
        CN_TRY(store_cat_index_decode(&entry, &index));
    } else {
        struct cat_constraint con;
        if (status != CN_ERR_ENTITY_NOT_FOUND) return status;
        CN_TRY(store_catalog_get(ctx->txn, CAT_CONSTRAINT, params.index, &entry));
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        index = (struct cat_index){
            .key_index = con.key_index, .label = con.label, .element = con.element, .n_props = con.n_props};
        memcpy(index.props, con.props, sizeof index.props);
    }
    const uint8_t ends = params.bounds & (PLAN_SEEK_LOW | PLAN_SEEK_HIGH);
    const uint32_t want = params.bounds == 0 ? index.n_props : ends == (PLAN_SEEK_LOW | PLAN_SEEK_HIGH) ? 2 : 1;
    if (index.key_index == 0 || state->n_keys != want || (params.bounds != 0 && index.n_props != 1))
        return CN_ERR_INTERNAL;
    state->key_index = index.key_index;
    state->label = index.label;
    state->element = index.element;
    state->bounds = params.bounds;
    return CN_OK;
}

/* Ranges. */

/* Block iterators own their value bytes and hold no pin between calls. */
static void iter_end(struct scan_state *state)
{
    if (state->iter_open) store_iter_close(&area_of(state)->iter);
    state->iter_open = 0;
    for (uint32_t i = 0; i < state->n_cursors; i++) prop_close(cursor_of(state, i));
}

static void range_prefix(struct scan_state *state, uint16_t tag, const uint64_t *cols, uint32_t n)
{
    struct scan_area *area = area_of(state);
    state->tag = tag;
    state->low_len = (uint16_t)exec_key_make(area->low, tag, state->graph, cols, n);
    state->high_len = (uint16_t)exec_key_after_prefix(area->low, state->low_len, area->high);
}

uint64_t exec_scan_size(exec_op *oper)
{
    struct scan_state *s = scan_of(oper);
    if (s->count || s->has_child || s->n_prog || (s->kind != SRC_NODES && s->kind != SRC_LABEL)) return 0;
    int64_t rows = 0;
    const uint64_t subject[3] = {s->kind == SRC_LABEL ? s->label : 0};
    if (store_stat_estimate(exec_op_ctx(oper)->txn, s->graph, STAT_NODES, subject, &rows) != CN_OK || rows <= 0)
        return 0;
    return (uint64_t)rows;
}

static uint16_t node_bound(const struct scan_state *s, uint8_t *key, uint64_t id)
{
    const uint64_t cols[] = {s->label, id};
    return (uint16_t)exec_key_make(key, s->tag, s->graph, cols + (s->kind == SRC_NODES), s->kind == SRC_NODES ? 1 : 2);
}

cn_status exec_scan_cuts(exec_op *oper, uint32_t n, uint64_t *cuts)
{
    struct scan_state *s = scan_of(oper);
    struct scan_area *area = area_of(s);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const bool label = s->kind == SRC_LABEL;
    range_prefix(s, label ? FMT_KS_LABEL : FMT_KS_NODE, &s->label, label);
    cuts[0] = cuts[n] = 0;
    cn_slice prefix = {area->low, s->low_len};
    CN_TRY(store_iter_open(&area->side, ctx->txn, &ctx->run, s->tag, s->graph, 0, prefix,
                           (cn_slice){area->high, s->high_len}, nullptr));
    cn_status status = store_iter_next_block(&area->side, &area->block);
    uint64_t last = 0;
    if (status == CN_OK) {
        last = area->block.columns[label][area->block.n_rows - 1];
        status = store_iter_node_end(&area->side, prefix, &last);
    }
    store_iter_close(&area->side);
    CN_TRY(status);
    const uint64_t first = area->block.columns[label][0], step = (last - first) / n;
    if (!step) return CN_EOF;
    for (uint32_t i = 1; i < n; i++) cuts[i] = first + step * i;
    return CN_OK;
}

void exec_scan_range(exec_op *oper, uint64_t low, uint64_t high)
{
    struct scan_state *s = scan_of(oper);
    struct scan_area *area = area_of(s);
    const bool label = s->kind == SRC_LABEL;
    range_prefix(s, label ? FMT_KS_LABEL : FMT_KS_NODE, &s->label, label);
    s->emitted_once = 0;
    if (low) s->low_len = node_bound(s, area->low, low);
    if (high) s->high_len = node_bound(s, area->high, high);
    s->range_ready = 1;
}

/* The digits of text from *at up to stop or the end, as a number; false when there are none or they overflow. */
static bool key_digits(cn_slice text, size_t *at, uint8_t stop, uint64_t *out)
{
    size_t start = *at;
    *out = 0;
    for (; *at < text.len && text.ptr[*at] != stop; (*at)++) {
        uint8_t digit = (uint8_t)(text.ptr[*at] - '0');
        if (digit > 9 || *out > (UINT64_MAX - digit) / 10) return false;
        *out = *out * 10 + digit;
    }
    return *at > start;
}

/* id from a key value: non-negative integer, float that's one, node or relationship's id, or node part of node's
 * element id n<graph>:<node>; the Filter checks the graph part; */
static bool key_id(const val_ref *value, uint64_t *id)
{
    if (value->tag == FMT_TAG_STRING && value->u.s.len > 1 && value->u.s.ptr[0] == 'n') {
        size_t at = 1;
        uint64_t graph = 0;
        if (!key_digits(value->u.s, &at, ':', &graph) || at == value->u.s.len) return false;
        at++;
        return key_digits(value->u.s, &at, 0xFF, id) && at == value->u.s.len;
    }
    if (value->tag == FMT_TAG_INTEGER && value->u.i >= 0) {
        *id = (uint64_t)value->u.i;
        return true;
    }
    if (value->tag == FMT_TAG_FLOAT && value->u.f >= 0 && value->u.f < 0x1p63 &&
        (double)(uint64_t)value->u.f == value->u.f) {
        *id = (uint64_t)value->u.f;
        return true;
    }
    if (value->tag == FMT_TAG_NODE) {
        *id = exec_u64_at(value->u.raw, 1);
        return true;
    }
    if (value->tag == FMT_TAG_RELATIONSHIP) {
        *id = exec_u64_at(value->u.raw, 4);
        return true;
    }
    return false;
}

/* The node id of a Seek from a key value. A Gremlin key first names the node that has it as its user-supplied id
 * (06-model.md). */
static cn_status seek_id(struct exec_ctx *ctx, const struct scan_state *state, const val_ref *value, uint64_t *id,
                         bool *usable)
{
    if (state->userids && value->tag != FMT_TAG_NODE && value->tag != FMT_TAG_RELATIONSHIP &&
        value->tag != FMT_TAG_NULL) {
        struct store_owner owner;
        CN_TRY(store_userid_find(ctx->txn, state->graph, FMT_TAG_NODE, value, usable, &owner));
        *id = owner.node;
        if (*usable) return CN_OK;
    }
    val_ref number = {.tag = FMT_TAG_FLOAT};
    const bool decimal = fn_tag(value) == FMT_TAG_DECIMAL && fn_number_of(ctx, value, &number.u.f);
    *usable = key_id(decimal ? &number : value, id);
    return CN_OK;
}

struct probe_sink {
    struct val_sink base;
    uint8_t *buf;
    uint32_t len;
};

static cn_status probe_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct probe_sink *probe = (struct probe_sink *)sink;
    if (n > PROBE_BYTES - probe->len) return CN_ERR_INTERNAL;
    memcpy(probe->buf + probe->len, bytes, n);
    probe->len += n;
    return CN_OK;
}

/* The row's index probe. Each inline key value is copied into the area, because an evaluation borrows from the worker's
 * scratch; a large one is counted until probe_drop. */
static cn_status probe_values(struct exec_ctx *ctx, struct scan_state *state, const struct exec_batch *batch,
                              uint32_t row, uint32_t *n)
{
    struct scan_area *area = area_of(state);
    for (*n = 0; *n < state->n_keys; ++*n) {
        val_ref *value = &area->probe[*n];
        const uint64_t made = exec_lobs_mark(ctx->lobs);
        CN_TRY(exec_exprs_eval(ctx, state->keys, *n, batch, row, value));
        CN_TRY(exec_lob_own(ctx, made, value));
        if (value->tag == FMT_TAG_NULL || value->tag == FMT_TAG_UNBOUND) return CN_OK;
        if (value->tag == FMT_TAG_LOB_REF) continue;
        struct probe_sink sink = {{probe_sink_write}, area->probe_bytes[*n], 0};
        CN_TRY(val_encode(value, &sink.base));
        base_cursor cursor = {area->probe_bytes[*n], area->probe_bytes[*n] + sink.len};
        if (!val_decode(&cursor, value)) return CN_ERR_INTERNAL;
    }
    return CN_OK;
}

static void key_drop(struct exec_ctx *ctx, const val_ref *key)
{
    if (key->tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, key))
        exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)key->u.raw);
}

static void probe_drop(struct exec_ctx *ctx, struct scan_state *state, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) key_drop(ctx, &area_of(state)->probe[i]);
}

/* The keys of the index that the probe asks for; any false when no value can be there: a null, or a value that no index
 * holds. */
static cn_status index_range(struct exec_ctx *ctx, struct scan_state *state, uint32_t n, bool *any)
{
    struct scan_area *area = area_of(state);
    const val_ref *probe = area->probe;
    uint32_t low_len = 0, high_len = 0;
    *any = n == state->n_keys;
    if (!*any) return CN_OK;
    const bool prefix = (state->bounds & PLAN_SEEK_PREFIX) != 0;
    const val_ref *to = state->bounds & PLAN_SEEK_HIGH ? &probe[n - 1] : nullptr;
    const val_ref *from = prefix || (state->bounds & PLAN_SEEK_LOW) ? probe : nullptr;
    cn_status status = state->bounds != 0 ? store_index_span(ctx->txn, state->graph, state->key_index, from, to, prefix,
                                                             area->low, &low_len, area->high, &high_len, any)
                                          : store_index_range(ctx->txn, state->graph, state->key_index, probe, n,
                                                              area->low, &low_len, area->high, &high_len);
    if (status == CN_ERR_TYPE)
        *any = false;
    else
        CN_TRY(status);
    state->tag = FMT_KS_KEY;
    state->low_len = (uint16_t)low_len;
    state->high_len = (uint16_t)high_len;
    return CN_OK;
}

static void each_close(struct exec_ctx *ctx, struct scan_state *state)
{
    if (!state->each_open) return;
    struct scan_area *area = area_of(state);
    pc_array_close(&area->seen);
    fn_iter_close(&area->each_iter);
    key_drop(ctx, &area->each_list);
    state->each_open = state->each_held = false;
}

/* The list's next item in probe[0], once per value, or in a Seek once per element, as its id: two keys can name one
 * element. */
static cn_status each_item(struct exec_ctx *ctx, struct scan_state *state, const struct exec_batch *batch, uint32_t row,
                           bool *have)
{
    struct scan_area *area = area_of(state);
    *have = false;
    if (!state->each_open) {
        val_ref *list = &area->each_list;
        const uint64_t made = exec_lobs_mark(ctx->lobs);
        CN_TRY(exec_exprs_eval(ctx, state->keys, 0, batch, row, list));
        CN_TRY(exec_lob_own(ctx, made, list));
        if (fn_is_null(list)) return CN_OK;
        if (fn_tag(list) != FMT_TAG_LIST) {
            key_drop(ctx, list);
            return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
        }
        if (list->tag == FMT_TAG_LIST) {
            if (list->u.s.len > sizeof area->each_bytes) return CN_ERR_INTERNAL;
            memcpy(area->each_bytes, list->u.s.ptr, list->u.s.len);
            list->u.s.ptr = area->each_bytes;
        }
        CN_TRY(fn_iter_open(&area->each_iter, ctx, list));
        state->each_open = true;
        CN_TRY(pc_array_open(&area->seen, &ctx->run, sizeof(struct in_slot), PC_HINT_GROW));
    }
    for (;;) {
        if (!state->each_held) {
            val_ref key, item;
            cn_status status = fn_iter_next(&area->each_iter, &key, &item);
            if (status == CN_EOF) {
                each_close(ctx, state);
                return CN_OK;
            }
            CN_TRY(status);
            if (fn_is_null(&item)) continue;
            area->probe[0] = item; // borrowed until the next item, past its last use
            state->each_held = true;
        }
        val_ref item = area->probe[0];
        bool usable = true, seen = false;
        if (state->kind == SRC_SEEK) {
            uint64_t id = 0;
            CN_TRY(seek_id(ctx, state, &item, &id, &usable));
            item = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)id};
        }
        if (usable)
            CN_TRY(exec_in_probe(ctx, &area->seen, 0, area->each_iter.count, VAL_CMP_CYPHER, &item, true, &seen));
        state->each_held = false;
        if (!usable || seen) continue;
        area->probe[0] = item;
        *have = true;
        return CN_OK;
    }
}

/* Lays out the next range of the row; false when the row has none left. */
static cn_status range_next(exec_op *oper, struct scan_state *state, const struct exec_batch *batch, uint32_t row,
                            bool *more)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct scan_area *area = area_of(state);
    *more = false;
    switch (state->kind) {
    case SRC_NODES:
        *more = state->range == 0;
        if (*more) range_prefix(state, FMT_KS_NODE, nullptr, 0);
        return CN_OK;
    case SRC_LABEL:
        *more = state->range == 0 && state->label != PLAN_ID_ANY;
        if (*more) range_prefix(state, FMT_KS_LABEL, &state->label, 1);
        return CN_OK;
    case SRC_RELS:
        *more = state->range == 0;
        if (*more) range_prefix(state, FMT_KS_OUT, nullptr, 0);
        return CN_OK;
    case SRC_RTYPE:
        // Finds the next source that has a relationship of the type, from KS_RTYPE (type, src, rel_id), and then reads
        // its KS_OUT range.
        while (state->range < state->n_types) {
            uint64_t type = area->types[state->range];
            uint8_t low[FMT_KEY_MAX];
            uint8_t high[FMT_KEY_MAX];
            uint32_t low_len =
                exec_key_make(low, FMT_KS_RTYPE, state->graph, (const uint64_t[]){type, state->next_src}, 2);
            uint32_t high_len = exec_key_after_prefix(low, EXEC_KEY_HEAD + 8, high);
            CN_TRY(store_iter_open(&area->side, ctx->txn, &ctx->run, FMT_KS_RTYPE, state->graph, 0,
                                   (cn_slice){low, low_len}, (cn_slice){high, high_len}, nullptr));
            const struct store_rows *rows = nullptr;
            cn_status status = store_iter_next_rows(&area->side, &rows);
            uint64_t src = 0;
            if (status == CN_OK) {
                cn_slice key = rows->row[0].key;
                if (key.len != EXEC_KEY_HEAD + 24 || !exec_id_valid(exec_key_col(key.ptr, 0)) ||
                    !exec_id_valid(exec_key_col(key.ptr, 1)) || !exec_id_valid(exec_key_col(key.ptr, 2)))
                    status = CN_ERR_CORRUPT_PAGE;
                else
                    src = exec_key_col(key.ptr, 1);
            }
            store_iter_close(&area->side);
            if (status == CN_OK) {
                state->src = src;
                range_prefix(state, FMT_KS_OUT, (const uint64_t[]){src, type}, 2);
                *more = true;
                return CN_OK;
            }
            if (status != CN_EOF) return status;
            state->range++;
            state->next_src = 0;
        }
        return CN_OK;
    case SRC_QUAD: {
        bool listed = state->graph_mode == G_LISTED;
        if (state->none || state->range >= (listed ? state->n_graphs : 1)) return CN_OK;
        if (listed) CN_TRY(graph_at(state, state->range, &area->listed));
        if (state->tag == FMT_KS_GRAPHS) {
            range_prefix(state, state->tag, listed ? &area->listed : nullptr, listed ? 1 : 0);
            *more = true;
            return CN_OK;
        }
        uint64_t cols[3] = {0};
        uint32_t n = 0;
        const uint8_t *order = quad_order[quad_index(state->tag)];
        while (n < 3 && (state->bound & (1u << order[n])) != 0) {
            cols[n] = area->quad[order[n]];
            n++;
        }
        range_prefix(state, state->tag, cols, n);
        *more = true;
        return CN_OK;
    }
    case SRC_SEEK: {
        uint64_t cols[EXEC_KEY_COLS_MAX] = {0};
        bool usable = false;
        if (state->each) {
            CN_TRY(each_item(ctx, state, batch, row, more));
            if (!*more) return CN_OK;
            cols[0] = (uint64_t)area->probe[0].u.i;
            range_prefix(state, state->tag, cols, 1);
            return CN_OK;
        }
        if (state->range != 0) return CN_OK;
        for (uint32_t i = 0; i < state->n_keys; i++) {
            val_ref value;
            CN_TRY(exec_exprs_eval(ctx, state->keys, i, batch, row, &value));
            CN_TRY(seek_id(ctx, state, &value, &cols[i], &usable));
            if (!usable) return CN_OK;
        }
        range_prefix(state, state->tag, cols, state->n_keys);
        *more = true;
        return CN_OK;
    }
    default: {
        const bool whole = state->whole;
        state->whole = false;
        if (whole || (!state->each && state->range != 0)) return CN_OK;
        cn_status status = CN_OK;
        for (bool have = true; state->each && !*more;) {
            status = each_item(ctx, state, batch, row, &have);
            if (status != CN_OK) break;
            if (!have) return CN_OK;
            CN_TRY(index_range(ctx, state, 1, more));
        }
        if (!state->each) {
            uint32_t n = 0;
            status = probe_values(ctx, state, batch, row, &n);
            if (status == CN_OK) status = index_range(ctx, state, n, more);
            probe_drop(ctx, state, n);
        }
        if (!exec_error_taken(ctx, status)) return status;
        // The Filter above raises the key's error on the first element it tests, and none where there is no element.
        range_prefix(state, state->element == CAT_ELEM_NODE ? FMT_KS_LABEL : FMT_KS_RTYPE, &state->label, 1);
        *more = state->whole = true;
        return CN_OK;
    }
    }
}

/* Moves past a finished range. */
static void range_done(struct scan_state *state)
{
    state->range_ready = 0;
    state->resume_len = 0;
    if (state->kind == SRC_RTYPE && state->src != UINT64_MAX) {
        state->next_src = state->src + 1;
        return;
    }
    state->range++;
    state->next_src = 0;
}

/* Elements. */

/* A node may have any number of labels. The test needs only those that its program names, and one label of any name for
 * a wildcard. */
static cn_status label_add(void *ctx, uint64_t label)
{
    struct scan_state *state = ctx;
    struct scan_area *area = area_of(state);
    bool kept = state->n_labels == 0;
    for (uint32_t i = 0; i < state->n_prog && !kept; i++)
        kept = area->prog[i].kind == PLAN_EXPR_LABEL && area->prog[i].id == label;
    if (kept) area->labels[state->n_labels++] = label;
    return CN_OK;
}

/* Whether node passes the label test; a node that is not visible to the statement does not pass. */
static cn_status node_passes(struct exec_ctx *ctx, struct scan_state *state, uint64_t node, bool *pass)
{
    struct scan_area *area = area_of(state);
    *pass = true;
    if (state->n_prog == 0) return CN_OK;
    state->n_labels = 0;
    const struct store_owner owner = {.kind = FMT_TAG_NODE, .graph = state->graph, .node = node};
    cn_status status = store_element_labels(ctx->txn, &owner, label_add, state);
    if (status == CN_ERR_ENTITY_NOT_FOUND) {
        *pass = false;
        return CN_OK;
    }
    CN_TRY(status);
    *pass = exec_labels_match(area->prog, state->n_prog, area->labels, state->n_labels, area->stack);
    return CN_OK;
}

/* Finds the relationship rel_id of (src, type, *) in KS_OUT, for a KS_RTYPE seek, which lacks the target. */
static cn_status rel_target(struct exec_ctx *ctx, struct scan_state *state, uint64_t src, uint64_t type,
                            uint64_t rel_id, bool *found, uint64_t *dst)
{
    struct scan_area *area = area_of(state);
    uint8_t low[FMT_KEY_MAX];
    uint8_t high[FMT_KEY_MAX];
    uint32_t low_len = exec_key_make(low, FMT_KS_OUT, state->graph, (const uint64_t[]){src, type}, 2);
    uint32_t high_len = exec_key_after_prefix(low, low_len, high);
    *found = false;
    CN_TRY(store_iter_open(&area->side, ctx->txn, &ctx->run, FMT_KS_OUT, state->graph, 0, (cn_slice){low, low_len},
                           (cn_slice){high, high_len}, nullptr));
    cn_status status = CN_OK;
    while (!*found && status == CN_OK) {
        const struct store_rows *rows = nullptr;
        status = store_iter_next_rows(&area->side, &rows);
        for (uint32_t i = 0; status == CN_OK && i < rows->n && !*found; i++) {
            status = exec_adj_key(rows->row[i].key);
            if (status == CN_OK && exec_key_col(rows->row[i].key.ptr, 3) == rel_id) {
                *dst = exec_key_col(rows->row[i].key.ptr, 2);
                *found = true;
            }
        }
    }
    store_iter_close(&area->side);
    return status == CN_EOF ? CN_OK : status;
}

/* The element that a key names; false to skip the key. */
/* Whether the quad (s, p, o) is also in a listed graph that comes before the range's graph, for the merged default
 * graph. */
static cn_status quad_seen(struct exec_ctx *ctx, struct scan_state *state, const uint64_t *spog, bool *seen)
{
    struct scan_area *area = area_of(state);
    *seen = false;
    for (uint64_t i = 0; i < state->range && !*seen; i++) {
        uint8_t low[FMT_KEY_MAX];
        uint8_t high[FMT_KEY_MAX];
        uint64_t graph = 0;
        CN_TRY(graph_at(state, i, &graph));
        uint32_t low_len =
            exec_key_make(low, FMT_KS_SPOG, state->graph, (const uint64_t[]){spog[0], spog[1], spog[2], graph}, 4);
        uint32_t high_len = exec_key_after_prefix(low, low_len, high);
        CN_TRY(store_iter_open(&area->side, ctx->txn, &ctx->run, FMT_KS_SPOG, state->graph, 0, (cn_slice){low, low_len},
                               (cn_slice){high, high_len}, nullptr));
        const struct store_rows *rows = nullptr;
        cn_status status = store_iter_next_rows(&area->side, &rows);
        store_iter_close(&area->side);
        if (status != CN_EOF && status != CN_OK) return status;
        *seen = status == CN_OK;
    }
    return CN_OK;
}

/* Reads a quad key as its four term values; false to skip the key. */
static cn_status quad_values(struct exec_ctx *ctx, struct scan_state *state, cn_slice key, val_ref *out, bool *keep)
{
    struct scan_area *area = area_of(state);
    *keep = false;
    if (key.len != EXEC_KEY_HEAD + 32) return CN_ERR_CORRUPT_PAGE;
    uint64_t spog[4] = {0};
    const uint8_t *order = quad_order[quad_index(state->tag)];
    for (uint32_t i = 0; i < 3; i++) spog[order[i]] = exec_key_col(key.ptr, i);
    spog[3] = exec_key_col(key.ptr, 3);
    for (uint32_t i = 0; i < 3; i++)
        if ((state->bound & (1u << i)) != 0 && spog[i] != area->quad[i]) return CN_OK;
    if (state->graph_mode == G_DEFAULT ? spog[3] != 0
        : state->graph_mode == G_NAMED ? spog[3] == 0
                                       : spog[3] != area->listed)
        return CN_OK;
    if (state->merge) {
        bool seen = false;
        CN_TRY(quad_seen(ctx, state, spog, &seen));
        if (seen) return CN_OK;
    }
    for (uint32_t i = 0; i < 4; i++) {
        out[i] = (val_ref){.tag = FMT_TAG_NULL};
        if (i == 3 && (spog[3] == 0 || state->merge)) continue; /* the default graph has no name */
        CN_TRY(store_term_value(ctx->txn, state->graph, spog[i], area->terms[i], &out[i]));
    }
    *keep = true;
    return CN_OK;
}

static cn_status key_element(struct exec_ctx *ctx, struct scan_state *state, cn_slice key, val_ref *out, bool *keep)
{
    if (state->kind == SRC_QUAD) return quad_values(ctx, state, key, out, keep);
    const uint8_t *bytes = key.ptr;
    uint64_t graph = state->graph;
    *keep = false;
    switch (state->tag) {
    case FMT_KS_NODE:
    case FMT_KS_LABEL: {
        uint32_t col = state->tag == FMT_KS_NODE ? 0 : 1;
        if (key.len != EXEC_KEY_HEAD + 8 * (col + 1)) return CN_ERR_CORRUPT_PAGE;
        uint64_t node = exec_key_col(bytes, col);
        if (!exec_id_valid(node)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(node_passes(ctx, state, node, keep));
        *out = exec_element(FMT_TAG_NODE, (const uint64_t[]){graph, node}, 2);
        return CN_OK;
    }
    case FMT_KS_OUT:
    case FMT_KS_IN: {
        CN_TRY(exec_adj_key(key));
        uint64_t near = exec_key_col(bytes, 0);
        uint64_t type = exec_key_col(bytes, 1);
        uint64_t far = exec_key_col(bytes, 2);
        bool out_key = state->tag == FMT_KS_OUT;
        if (state->n_prog != 0 &&
            !exec_labels_match(area_of(state)->prog, state->n_prog, &type, 1, area_of(state)->stack))
            return CN_OK;
        *out = exec_element(
            FMT_TAG_RELATIONSHIP,
            (const uint64_t[]){graph, out_key ? near : far, type, out_key ? far : near, exec_key_col(bytes, 3)}, 5);
        *keep = true;
        return CN_OK;
    }
    case FMT_KS_RTYPE: {
        if (key.len != EXEC_KEY_HEAD + 24) return CN_ERR_CORRUPT_PAGE;
        uint64_t type = exec_key_col(bytes, 0);
        uint64_t src = exec_key_col(bytes, 1);
        uint64_t rel_id = exec_key_col(bytes, 2);
        if (!exec_id_valid(type) || !exec_id_valid(src) || !exec_id_valid(rel_id)) return CN_ERR_CORRUPT_PAGE;
        uint64_t dst = 0;
        CN_TRY(rel_target(ctx, state, src, type, rel_id, keep, &dst));
        if (!*keep) return CN_ERR_CORRUPT_PAGE;
        *out = exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){graph, src, type, dst, rel_id}, 5);
        return CN_OK;
    }
    default: {
        // A KS_KEY key ends with its owner: a node id, or (src, type, dst, rel_id).
        bool node = state->element == CAT_ELEM_NODE;
        uint32_t owner_bytes = node ? 8 : 32;
        if (key.len < EXEC_KEY_HEAD + 8 + owner_bytes) return CN_ERR_CORRUPT_PAGE;
        uint64_t ids[4];
        for (uint32_t i = 0; i < owner_bytes / 8; i++) {
            ids[i] = base_be64(bytes + key.len - owner_bytes + (size_t)8 * i);
            if (!exec_id_valid(ids[i])) return CN_ERR_CORRUPT_PAGE;
        }
        *out = node ? exec_element(FMT_TAG_NODE, (const uint64_t[]){graph, ids[0]}, 2)
                    : exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){graph, ids[0], ids[1], ids[2], ids[3]}, 5);
        *keep = true;
        return CN_OK;
    }
    }
}

static const struct fmt_value_ref *prop_ref_at(struct scan_prop *prop, uint32_t at)
{
    if (prop->numbers.tag) prop->block.values[at] = fmt_value_at(&prop->numbers, at);
    return &prop->block.values[at];
}

/* The stored value of property i of node, borrowed from the cursor's block until its next call, or nullptr: the cursor
 * moves forward to node, or opens at node when it starts or its block ended far below. Nodes come in increasing order.
 */
static cn_status prop_seek(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, uint64_t node,
                           const struct fmt_value_ref **out)
{
    struct scan_prop *prop = prop_of(state, i);
    struct fmt_block *block = &prop->block;
    *out = nullptr;
    for (;;) {
        if (!prop->open) {
            uint8_t low[FMT_KEY_MAX];
            uint8_t high[FMT_KEY_MAX];
            uint32_t low_len = exec_key_make(low, FMT_KS_NPROP, state->graph, (const uint64_t[]){prop->key, node}, 2);
            uint32_t high_len = exec_key_after_prefix(low, EXEC_KEY_HEAD + 8, high);
            CN_TRY(store_iter_open(&prop->iter, ctx->txn, &ctx->run, FMT_KS_NPROP, state->graph, 0,
                                   (cn_slice){low, low_len}, (cn_slice){high, high_len},
                                   prop->has_low || prop->has_high ? &prop->pred : nullptr));
            prop->open = 1;
            prop->done = 0;
            prop->at = block->n_rows = 0;
        }
        if (prop->at < block->n_rows && block->columns[1][block->n_rows - 1] < node) prop->at = block->n_rows;
        if (prop->at == block->n_rows) {
            if (prop->done) return CN_OK;
            if (block->n_rows != 0 && node - block->columns[1][block->n_rows - 1] > PROP_GAP) {
                prop_close(prop);
                continue;
            }
            cn_status status = store_iter_next_column(&prop->iter, block, &prop->numbers);
            if (prop->test == FMT_TAG_STRING) memset(prop->matches, 0, sizeof prop->matches);
            if (!prop->fixed) memset(prop->offsets, 0, sizeof prop->offsets);
            prop->at = 0;
            if (status == CN_EOF) {
                block->n_rows = 0;
                prop->done = 1;
                return CN_OK;
            }
            CN_TRY(status);
            if (block->arity != 2 || !block->has_value || !block->n_rows || block->n_rows > FMT_BLOCK_ROWS_MAX)
                return CN_ERR_CORRUPT_PAGE;
            if (!exec_ids_valid(block->columns[1], block->n_rows)) return CN_ERR_CORRUPT_PAGE;
            continue;
        }
        const uint64_t *owners = block->columns[1];
        // Ids increase by at least one per row, so node is at most node - owner rows ahead, and exactly that far in a
        // dense run.
        const uint64_t ahead = node - owners[prop->at];
        if (owners[prop->at] < node && ahead < block->n_rows - prop->at && owners[prop->at + ahead] == node)
            prop->at += (uint32_t)ahead;
        while (owners[prop->at] < node) prop->at++; // the last owner is not below node
        if (owners[prop->at] > node) return CN_OK;
        *out = prop_ref_at(prop, prop->at);
        return CN_OK;
    }
}

/* The value a stored value decodes to. */
static cn_status prop_cell(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, const struct fmt_value_ref *val,
                           val_ref *out)
{
    struct scan_prop *prop = prop_of(state, i);
    if (val->body.len == 0 && (val->tag == FMT_TAG_INTEGER || val->tag == FMT_TAG_FLOAT)) {
        *out = (val_ref){.tag = val->tag};
        memcpy(out->u.raw, &val->scalar, sizeof val->scalar);
        return CN_OK;
    }
    if (val->tag == FMT_TAG_LOB_REF) return store_row_value(ctx->txn, val->body, true, out);
    if (val->body.len > FMT_INLINE_VALUE_MAX) return CN_ERR_CORRUPT_PAGE;
    prop->enc[0] = val->tag;
    if (val->body.len != 0) memcpy(prop->enc + 1, val->body.ptr, val->body.len);
    base_cursor cursor = {prop->enc, prop->enc + 1 + val->body.len};
    if (!val_decode(&cursor, out) || cursor.p != cursor.end) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

/* The value of property i of node; null when the node has none there. */
static cn_status prop_value(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, uint64_t node, val_ref *out)
{
    const struct fmt_value_ref *val = nullptr;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    CN_TRY(prop_seek(ctx, state, i, node, &val));
    return val == nullptr ? CN_OK : prop_cell(ctx, state, i, val, out);
}

/* The same without a cursor: for one row, that is cheaper than moving the shared one. */
static cn_status prop_point(struct exec_ctx *ctx, const struct scan_state *state, uint32_t i, const val_ref *node,
                            val_ref *out)
{
    const uint64_t key = ((const struct scan_props *)state->prop_slab.ptr)->key[i];
    const struct store_owner owner = exec_owner_of(node);
    uint8_t *enc = cursor_of(state, state->n_cursors - 1u)->enc;
    uint32_t len = 0;
    bool is_lob = false, found = false;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    const cn_status status = store_element_prop(ctx->txn, &owner, key, enc, &len, &is_lob, &found);
    if (status == CN_ERR_ENTITY_NOT_FOUND) return CN_OK;
    CN_TRY(status);
    return found ? store_row_value(ctx->txn, (cn_slice){enc, len}, is_lob, out) : CN_OK;
}

/* The stored value of node at the cursor's place, read without a call; nullptr when the cursor has to move first. */
static inline const struct fmt_value_ref *prop_here(struct scan_prop *prop, uint64_t node)
{
    const struct fmt_block *block = &prop->block;
    if (!prop->open || prop->at >= block->n_rows || block->columns[1][prop->at] != node) return nullptr;
    return prop_ref_at(prop, prop->at);
}

/* The FIXED8 tag of a column whose values have this stored tag; 0 when the value is not a number or a boolean. */
static uint8_t fixed_tag(uint8_t tag)
{
    if (tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT) return tag;
    return tag == FMT_TAG_TRUE || tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : 0;
}

/* The 8 bytes of a stored value with the FIXED8 tag, as val_decode reads them. false when val_decode would give another
 * value (a body of another length, another tag); the column then becomes a cell column. */
static bool fixed_bits(const struct fmt_value_ref *val, uint8_t tag, uint64_t *bits)
{
    if (tag == FMT_TAG_TRUE) {
        if (val->body.len != 0 || (val->tag != FMT_TAG_TRUE && val->tag != FMT_TAG_FALSE)) return false;
        *bits = val->tag == FMT_TAG_TRUE;
        return true;
    }
    if (val->tag != tag || (val->body.len != 0 && val->body.len != 8)) return false;
    if (val->body.len == 0)
        *bits = val->scalar;
    else
        memcpy(bits, val->body.ptr, 8);
    return true;
}

static bool value_bits(const val_ref *value, uint8_t tag, uint64_t *bits)
{
    if (fixed_tag(value->tag) != tag) return false;
    if (tag == FMT_TAG_TRUE)
        *bits = value->tag == FMT_TAG_TRUE;
    else
        memcpy(bits, value->u.raw, 8);
    return true;
}

static void bit_set(uint64_t *words, uint32_t idx)
{
    words[idx / 64] |= 1ull << (idx % 64);
}

static void bits_set(uint64_t *words, uint32_t from, uint32_t n)
{
    for (uint32_t bit = from; bit < from + n;) {
        const uint32_t take = 64 - bit % 64 < from + n - bit ? 64 - bit % 64 : from + n - bit;
        words[bit / 64] |= (UINT64_MAX >> (64 - take)) << (bit % 64);
        bit += take;
    }
}

/* Running. */

static cn_status emit(exec_op *oper, struct scan_state *state, const struct exec_batch *batch, uint32_t row,
                      const val_ref *elements)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = batch != nullptr ? exec_copy_cells(ctx, batch, row, out, 0) : CN_OK;
    for (uint32_t i = 0; i < (state->kind == SRC_QUAD ? 4u : 1u) && status == CN_OK; i++)
        status = exec_batch_cell_set(ctx, out, state->out_col + i, &elements[i]);
    for (uint32_t i = 0; i < state->n_props_read && status == CN_OK; i++) {
        val_ref value;
        status = cursor_own(state, i) ? prop_value(ctx, state, i, exec_u64_at(elements[0].u.raw, 1), &value)
                                      : prop_point(ctx, state, i, &elements[0], &value);
        if (status == CN_OK) status = exec_batch_cell_set(ctx, out, state->out_col + 1 + i, &value);
    }
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    if (state->has_pred && !exec_batch_row_overflow(out)) {
        int8_t tri = 0;
        status = exec_expr_test(&state->pred, out, out->rows, &tri);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        if (tri != 1) {
            exec_batch_row_abort(ctx, out);
            return CN_OK;
        }
    }
    return exec_row_end_or_emit(oper, out);
}

/* The element of one row of the range, emitted when it passes. */
static cn_status range_row(exec_op *oper, struct scan_state *state, const struct exec_batch *batch, uint32_t row,
                           const struct store_row *found)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const cn_slice key = found->key;
    val_ref element[4];
    bool keep = false;
    if (key.len > FMT_KEY_MAX) return CN_ERR_CORRUPT_PAGE;
    if (state->tag == FMT_KS_GRAPHS) {
        base_cursor cur = {found->value.ptr, found->value.ptr + found->value.len};
        struct fmt_graphs_row graph;
        if (found->value_is_lob || key.len != EXEC_KEY_HEAD + 8 || !fmt_graphs_row_decode(&cur, &graph) ||
            cur.p != cur.end)
            return CN_ERR_CORRUPT_PAGE;
        uint64_t named = exec_key_col(key.ptr, 0);
        if (named == 0 || (graph.flags & FMT_GRAPHS_DROPPED)) return CN_OK;
        if (!(graph.flags & FMT_GRAPHS_EXPLICIT)) {
            int64_t quads = 0;
            CN_TRY(store_stat_read(ctx->txn, state->graph, STAT_QUADS, (const uint64_t[]){0, named, 0}, &quads));
            if (quads <= 0) return CN_OK;
        }
        for (uint32_t j = 0; j < 3; j++) element[j] = (val_ref){.tag = FMT_TAG_NULL};
        CN_TRY(store_term_value(ctx->txn, state->graph, named, area_of(state)->terms[3], &element[3]));
        keep = true;
    } else {
        CN_TRY(key_element(ctx, state, key, element, &keep));
    }
    return keep ? emit(oper, state, batch, row, element) : CN_OK;
}

/* Ended before the range does, by a full output or a refused page, it leaves the key to go on from. */
static cn_status range_run(exec_op *oper, struct scan_state *state, const struct exec_batch *batch, uint32_t row)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct scan_area *area = area_of(state);
    cn_slice from =
        state->resume_len != 0 ? (cn_slice){area->resume, state->resume_len} : (cn_slice){area->low, state->low_len};
    CN_TRY(store_iter_open(&area->iter, ctx->txn, &ctx->run, state->tag, state->graph,
                           state->tag == FMT_KS_KEY ? state->key_index : 0, from,
                           (cn_slice){area->high, state->high_len}, nullptr));
    state->iter_open = 1;
    for (;;) {
        const struct store_rows *rows = nullptr;
        cn_status status = store_iter_next_rows(&area->iter, &rows);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        for (uint32_t i = 0; i < rows->n; i++) {
            status = range_row(oper, state, batch, row, &rows->row[i]);
            if (status == CN_OK) continue;
            const cn_slice key = rows->row[i].key;
            if (key.len <= FMT_KEY_MAX) memcpy(area->resume, key.ptr, key.len);
            state->resume_len = (uint16_t)key.len;
            return status;
        }
        const cn_slice last = rows->row[rows->n - 1].key;
        state->resume_len = (uint16_t)exec_key_after_prefix(last.ptr, (uint32_t)last.len, area->resume);
    }
}

static cn_status scan_row(exec_op *oper, struct scan_state *state, const struct exec_batch *batch, uint32_t row)
{
    for (;;) {
        if (!state->range_ready) {
            bool more = false;
            CN_TRY(range_next(oper, state, batch, row, &more));
            if (!more) break;
            state->range_ready = 1;
        }
        cn_status status = range_run(oper, state, batch, row);
        iter_end(state);
        CN_TRY(status);
        range_done(state);
    }
    state->range = 0;
    state->next_src = 0;
    return CN_OK;
}

static cn_status scan_push(exec_op *oper, struct exec_batch *batch)
{
    struct scan_state *state = scan_of(oper);
    for (; state->pos < exec_live_count(batch); state->pos++)
        CN_TRY(scan_row(oper, state, batch, exec_live_row(batch, state->pos)));
    state->pos = 0;
    return CN_OK;
}

/* Snapshot totals by graph, label or relationship type. Missing names contribute no rows. */
static cn_status count_row(exec_op *oper, struct scan_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    const bool rels = state->kind == SRC_RELS || state->kind == SRC_RTYPE;
    if (state->kind == SRC_RTYPE && !state->n_types) return CN_OK;
    if (state->kind == SRC_LABEL && state->label == PLAN_ID_ANY) return CN_OK;
    const uint64_t subject[3] = {state->kind == SRC_RTYPE   ? area_of(state)->types[0]
                                 : state->kind == SRC_LABEL ? state->label
                                                            : 0,
                                 0, 0};
    int64_t count = 0;
    CN_TRY(store_stat_read(ctx->txn, state->graph, rels ? STAT_RELS : STAT_NODES, subject, &count));
    if (count <= 0) return CN_OK;
    const val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = count};
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_batch_cell_set(ctx, out, state->out_col, &total);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* Columns: a label or node Scan with no label program and no child fills its output batch one column at a time, from
 * the decoded blocks of its element range and of its property cursors, when the values of each property fit the kind of
 * its column. A value that does not fit turns that column into a cell column for the rest of the scan. */

static bool columns_wanted(exec_op *oper, const struct scan_state *state)
{
    const struct exec_batch *out = exec_out(oper);
    const uint32_t first = state->out_col;
    if ((state->kind != SRC_NODES && state->kind != SRC_LABEL) || state->n_prog != 0 || state->count ||
        state->has_child)
        return false;
    if (out->n_cols > EXEC_COLS_MAX || out->n_cols <= first + state->n_props_read) return false;
    if (state->has_pred && exec_op_ends_stage(oper)) return false;
    struct exec_col_def defs[EXEC_COLS_MAX];
    exec_batch_defs(out, defs);
    if (defs[first].kind != EXEC_COL_NODE || defs[first].flags != 0) return false;
    for (uint32_t i = 0; i < state->n_props_read; i++)
        if (defs[first + 1 + i].kind != EXEC_COL_CELL || defs[first + 1 + i].flags != 0) return false;
    return true;
}

/* Decided once, at the first run of the range. */
static cn_status columns_mode(exec_op *oper, struct scan_state *state)
{
    if (state->columns != 0) return CN_OK;
    state->columns = columns_wanted(oper, state) ? 1 : 2;
    if (state->columns == 1 && state->has_pred) CN_TRY(exec_vprog_open(&state->pred, &area_of(state)->vprog));
    return CN_OK;
}

/* The tag that the first value of a property at or after node gives to its column; a value that has not been read yet
 * stays in the cursor. */
static cn_status prop_peek(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, uint64_t node, uint8_t *tag)
{
    struct scan_prop *prop = prop_of(state, i);
    const struct fmt_value_ref *val = nullptr;
    CN_TRY(prop_seek(ctx, state, i, node, &val));
    if (val == nullptr && prop->open && prop->at < prop->block.n_rows) val = prop_ref_at(prop, prop->at);
    *tag = val == nullptr ? 0 : fixed_tag(val->tag);
    // A column with several types uses cells from the start, because an Arrow reader takes its types from the first
    // batch.
    for (uint32_t row = prop->at + 1; val != nullptr && !prop->numbers.tag && row < prop->block.n_rows; row++) {
        const uint8_t other = prop->block.values[row].tag;
        if (other == val->tag || (*tag != 0 && fixed_tag(other) == *tag)) continue;
        *tag = 0;
        prop->generic = true;
        break;
    }
    return CN_OK;
}

/* Lays out the empty batch for the kinds of the properties. The first layout decides the kinds from the values at
 * node. */
static cn_status columns_layout(exec_op *oper, struct scan_state *state, uint64_t node)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    if (!state->kinds_set) {
        for (uint32_t i = 0; i < state->n_props_read; i++) {
            uint8_t tag = 0;
            CN_TRY(prop_peek(ctx, state, i, node, &tag));
            prop_of(state, i)->fixed = tag;
        }
        state->kinds_set = 1;
    }
    struct exec_col_def defs[EXEC_COLS_MAX];
    exec_batch_defs(out, defs);
    bool changed = false;
    state->row_mode = 0;
    for (uint32_t i = 0; i < state->n_props_read; i++) {
        const uint8_t tag = prop_of(state, i)->fixed;
        struct exec_col_def *def = &defs[state->out_col + 1 + i];
        const uint8_t kind = tag == 0 ? EXEC_COL_CELL : EXEC_COL_FIXED8;
        const uint8_t flags = tag == 0 ? 0 : (uint8_t)(tag << EXEC_COL_TAG_SHIFT);
        if (def->kind != kind || def->flags != flags) {
            def->kind = kind;
            def->flags = flags;
            changed = true;
        }
        if (!tag) {
            struct scan_prop *prop = prop_of(state, i);
            memset(prop->offsets, 0, sizeof prop->offsets);
            if (prop->generic) state->row_mode = 1;
        }
    }
    if (changed) CN_TRY(exec_batch_init(out, defs, out->n_cols, out->morsel, out->batch));
    return CN_OK;
}

/* The resume key: the element at position at in block, or, when at is past the last one, the element after that last
 * one. */
static void columns_resume(struct scan_state *state, const struct fmt_block *block, uint32_t at)
{
    struct scan_area *area = area_of(state);
    const bool by_node = state->tag == FMT_KS_NODE;
    const uint64_t node = block->columns[by_node ? 0 : 1][at < block->n_rows ? at : block->n_rows - 1];
    const uint64_t cols[2] = {state->label, node};
    uint8_t next[FMT_KEY_MAX];
    uint32_t len = exec_key_make(area->resume, state->tag, state->graph, by_node ? cols + 1 : cols, by_node ? 1 : 2);
    if (at >= block->n_rows) {
        len = exec_key_after_prefix(area->resume, len, next);
        memcpy(area->resume, next, len);
    }
    state->resume_len = (uint16_t)len;
}

/* Applies the batch's predicate as a selection of the rows for which it holds, using the batch evaluator when it can
 * run it and the row interpreter otherwise. A batch that keeps no row is cleared. Row-mode batches are filtered as
 * their rows are made. */
static cn_status columns_select(exec_op *oper, struct scan_state *state)
{
    struct scan_area *area = area_of(state);
    struct exec_batch *out = exec_out(oper);
    if (!state->has_pred || state->exact || state->row_mode || out->rows == 0) return CN_OK;
    uint16_t *sel = exec_batch_sel(out);
    uint32_t kept = 0;
    if (area->vprog.n == 0 || !exec_vprog_select(&area->vprog, out, nullptr, out->rows, sel, &kept)) {
        kept = 0;
        for (uint32_t row = 0; row < out->rows; row++) {
            int8_t tri = 0;
            CN_TRY(exec_expr_test(&state->pred, out, row, &tri));
            if (tri == 1) sel[kept++] = (uint16_t)row;
        }
    }
    if (kept == 0) {
        exec_batch_clear(out);
    } else if (kept < out->rows) {
        out->n_sel = (uint16_t)kept;
        out->has_sel = 1;
    }
    return CN_OK;
}

/* Tests a string body against the property's text; false when the body is not that of a string. */
static bool text_hit(const struct scan_prop *prop, cn_slice body, bool *hit)
{
    base_cursor cur = {body.ptr, body.ptr + body.len};
    uint64_t len = 0;
    if (!base_rd_leb128(&cur, &len) || len != base_cursor_remaining(&cur)) return false;
    *hit = (prop->prefix ? len >= prop->len : len == prop->len) && !memcmp(cur.p, prop->text, prop->len);
    return true;
}

/* Test only tags whose comparison is exact on the stored representation. */
static bool matches(struct scan_prop *prop, const struct fmt_value_ref *val, bool *exact)
{
    if (prop->test == FMT_TAG_TRUE || prop->test == FMT_TAG_FALSE) {
        if (val->tag == FMT_TAG_TRUE || val->tag == FMT_TAG_FALSE) return prop->test == val->tag;
    } else if (val->tag == prop->test) {
        if (val->tag == FMT_TAG_STRING) {
            uint32_t code = (uint32_t)val->scalar;
            if (code && prop->matches[code]) return prop->matches[code] == 1;
            bool hit = false;
            if (text_hit(prop, val->body, &hit)) {
                if (code) prop->matches[code] = hit ? 1 : 2;
                return hit;
            }
        } else if (val->body.len == 8 || (!val->body.len && val->tag == FMT_TAG_INTEGER)) {
            int64_t value = (int64_t)val->scalar;
            if (val->body.len) memcpy(&value, val->body.ptr, 8);
            return value >= prop->first && value <= prop->last;
        }
    }
    *exact = false;
    return true;
}

/* Both id streams increase strictly, so matching ends at unit stride prove the entire run. */
static uint32_t dense_run(const struct scan_prop *prop, const uint64_t *ids, uint32_t n)
{
    const uint64_t *owners = prop->block.columns[1] + prop->at;
    uint32_t left = prop->block.n_rows - prop->at;
    if (n > left) n = left;
    if (!n || owners[0] != ids[0] || ids[n - 1] - ids[0] != n - 1 || owners[n - 1] != ids[n - 1]) return 0;
    return n;
}

/* Applies the property's test to rows at + [0, n) of its packed block, with one bit per row in mask. False when the
 * values of the block are not of the test's kind. */
static bool packed_test(const struct scan_prop *prop, uint32_t at, uint32_t n, uint64_t *mask)
{
    const struct fmt_numbers *v = &prop->numbers;
    int64_t low = prop->first, high = prop->last;
    if (v->tag == FMT_TAG_TRUE && (prop->test == FMT_TAG_TRUE || prop->test == FMT_TAG_FALSE)) {
        low = high = prop->test == FMT_TAG_TRUE;
    } else if (!v->tag || v->tag != prop->test) {
        return false;
    } else if (v->tag == FMT_TAG_STRING && !prop->prefix) {
        high = fmt_string_code(v, (cn_slice){prop->text, prop->len});
        low = high ? high : 1;
    } else if (v->tag == FMT_TAG_STRING) {
        uint8_t hits[FMT_BLOCK_ROWS_MAX + 1];
        uint32_t n_hits = 0;
        if (v->n_dict > FMT_BLOCK_ROWS_MAX) return false;
        low = 1, high = 0;
        for (uint32_t code = 1; code <= v->n_dict; code++) {
            bool hit = false;
            if (!text_hit(prop, fmt_entry_at(v, code).body, &hit)) return false;
            hits[code] = hit;
            if (!hit) continue;
            n_hits++;
            low = high = code;
        }
        if (n_hits > 1) {
            uint64_t codes[FMT_BLOCK_ROWS_MAX];
            fmt_numbers_read(v, at, n, codes);
            memset(mask, 0, FMT_MASK_WORDS * sizeof *mask);
            for (uint32_t i = 0; i < n; i++) mask[i / 64] |= (uint64_t)hits[codes[i]] << (i % 64);
            return true;
        }
    }
    fmt_numbers_mask(v, at, n, low, high, mask);
    return true;
}

/* Keeps the rows below n; true when that drops any row. */
static bool mask_cut(uint64_t *mask, uint32_t n)
{
    bool cut = false;
    for (uint32_t i = 0; i < FMT_MASK_WORDS; i++, n -= n < 64 ? n : 64) {
        const uint64_t keep = n >= 64 ? UINT64_MAX : (1ull << n) - 1;
        cut |= (mask[i] & ~keep) != 0;
        mask[i] &= keep;
    }
    return cut;
}

/* The rows of mask in order. */
static uint32_t mask_rows(const uint64_t *mask, uint16_t *sel)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < FMT_MASK_WORDS; i++)
        for (uint64_t left = mask[i]; left; left &= left - 1)
            sel[n++] = (uint16_t)(64 * i + (uint32_t)__builtin_ctzll(left));
    return n;
}

/* Stop at the first predicate block boundary, so that every survivor is still in its cursor for projection. */
static cn_status select_ids(struct exec_ctx *ctx, struct scan_state *state, const uint64_t *ids, uint32_t *span,
                            uint64_t *rows, bool *exact)
{
    static_assert(FMT_MASK_WORDS == 2);
    rows[0] = rows[1] = UINT64_MAX;
    mask_cut(rows, *span);
    for (uint32_t i = 0; i < state->n_props_read && (rows[0] | rows[1]); i++) {
        struct scan_prop *prop = prop_of(state, i);
        if (!prop->test) continue;
        const uint32_t first = (uint32_t)(rows[0] ? __builtin_ctzll(rows[0]) : 64 + __builtin_ctzll(rows[1]));
        const struct fmt_value_ref *val;
        CN_TRY(prop_seek(ctx, state, i, ids[first], &val));
        const struct fmt_block *block = &prop->block;
        uint32_t pos = prop->at;
        if (prop->done) {
            rows[0] = rows[1] = 0;
            break;
        }
        // One dense run of the block holds the rows from the first one on, so its mask is that of the block shifted by
        // first.
        const uint32_t run = prop->numbers.tag ? dense_run(prop, ids + first, *span - first) : 0;
        uint64_t hit[FMT_MASK_WORDS];
        if (run && packed_test(prop, pos, run, hit)) {
            if (mask_cut(rows, first + run)) *span = first + run;
            const uint32_t by = first % 64;
            if (first >= 64) hit[1] = hit[0], hit[0] = 0;
            if (by) hit[1] = hit[1] << by | hit[0] >> (64 - by), hit[0] <<= by;
            rows[0] &= hit[0];
            rows[1] &= hit[1];
            continue;
        }
        uint16_t sel[FMT_BLOCK_ROWS_MAX];
        const uint32_t n = mask_rows(rows, sel);
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t id = ids[sel[k]], bit = 1ull << (sel[k] % 64);
            while (pos < block->n_rows && block->columns[1][pos] < id) pos++;
            if (pos == block->n_rows) {
                *span = sel[k];
                mask_cut(rows, *span);
                break;
            }
            if (block->columns[1][pos] != id || !matches(prop, prop_ref_at(prop, pos), exact))
                rows[sel[k] / 64] &= ~bit;
        }
    }
    return CN_OK;
}

/* Dictionary codes are local to the source block. Each distinct entry occupies one range of the batch heap. */
static bool packed_cell(struct scan_prop *prop, struct exec_batch *out, const struct fmt_value_ref *val,
                        struct exec_cell *cell)
{
    if (val->tag == FMT_TAG_DATE && val->body.len == 8) {
        *cell = (struct exec_cell){.tag = FMT_TAG_DATE};
        memcpy(cell->u.raw, val->body.ptr, 8);
        return true;
    }
    if (val->tag != FMT_TAG_STRING) return false;
    base_cursor cur = {val->body.ptr, val->body.ptr + val->body.len};
    uint64_t len = 0;
    if (!base_rd_leb128(&cur, &len) || len != base_cursor_remaining(&cur)) return false;
    uint32_t off = prop->offsets[val->scalar];
    if (!off) {
        off = out->heap_start + out->heap_used;
        if (len > MEM_SLAB_BYTES - off) return false;
        memcpy((uint8_t *)out + off, cur.p, (size_t)len);
        out->heap_used += (uint32_t)len;
        if (val->scalar) prop->offsets[val->scalar] = off;
    }
    *cell = (struct exec_cell){.tag = FMT_TAG_STRING, .heap_off = off, .u.len = len};
    return true;
}

static cn_status columns_bulk(struct exec_ctx *ctx, struct scan_state *state, struct exec_batch *out,
                              const uint64_t *ids, const uint16_t *sel, uint32_t n, uint32_t *used, bool *end)
{
    const uint32_t base = out->rows;
    const uint32_t skip = !state->has_pred || state->exact ? state->unused : 0;
    struct exec_node *nodes = exec_col_node(out, state->out_col);
    uint64_t *node_valid = exec_col_valid(out, state->out_col);
    // A spill also writes unused columns, and null cells must have zero payloads.
    if (skip) memset(nodes + base, 0, n * sizeof *nodes);
    for (uint32_t i = 1; i < skip && i <= state->n_props_read; i++) {
        const uint32_t col = state->out_col + i;
        if (exec_col_kind_of(out, col) == EXEC_COL_FIXED8)
            memset(exec_col_fixed(out, col) + base, 0, n * sizeof(uint64_t));
        else
            memset(exec_col_cells(out, col) + base, 0, n * sizeof(struct exec_cell));
    }
    for (uint32_t k = 0; !skip && k < n; k++)
        nodes[base + k] = (struct exec_node){.graph = state->graph, .id = ids[sel ? sel[k] : k]};
    if (!skip) bits_set(node_valid, base, n);
    for (uint32_t i = skip ? skip - 1 : 0; i < state->n_props_read && n > 0; i++) {
        struct scan_prop *prop = prop_of(state, i);
        const uint32_t prop_col = state->out_col + 1 + i;
        uint64_t *cells = prop->fixed ? exec_col_fixed(out, prop_col) : nullptr;
        struct exec_cell *values = cells ? nullptr : exec_col_cells(out, prop_col);
        uint64_t *valid = exec_col_valid(out, prop_col);
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t id = ids[sel ? sel[k] : k];
            const struct fmt_value_ref *val = prop_here(prop, id);
            if (val == nullptr) CN_TRY(prop_seek(ctx, state, i, id, &val));
            if (sel && cells && prop->numbers.tag == prop->fixed && val) {
                const uint32_t first = sel[k], run = dense_run(prop, ids + first, sel[n - 1] - first + 1u);
                uint32_t in = 0;
                uint16_t rows[FMT_BLOCK_ROWS_MAX];
                for (; run && k + in < n && sel[k + in] < first + run; in++) rows[in] = (uint16_t)(sel[k + in] - first);
                if (in) {
                    fmt_numbers_pick(&prop->numbers, prop->at, rows, in, cells + base + k);
                    bits_set(valid, base + k, in);
                    prop->at += rows[in - 1] + 1u;
                    k += in - 1;
                    continue;
                }
            }
            if (!sel && cells && prop->numbers.tag == prop->fixed && val) {
                uint32_t run = dense_run(prop, ids + k, n - k);
                if (run) {
                    fmt_numbers_read(&prop->numbers, prop->at, run, cells + base + k);
                    bits_set(valid, base + k, run);
                    prop->at += run;
                    k += run - 1;
                    continue;
                }
            }
            if (val == nullptr) {
                if (values)
                    values[base + k] = (struct exec_cell){0};
                else
                    cells[base + k] = 0;
                continue;
            }
            if (values ? !packed_cell(prop, out, val, &values[base + k])
                       : !fixed_bits(val, prop->fixed, &cells[base + k])) {
                if (val->tag != FMT_TAG_STRING || base + k == 0) prop->generic = true;
                prop->fixed = 0;
                for (uint32_t col = state->out_col + skip; col < prop_col; col++) {
                    uint64_t *words = exec_col_valid(out, col);
                    for (uint32_t j = base + k; j < base + n; j++) words[j / 64] &= ~(1ull << (j % 64));
                }
                n = k;
                *end = true;
                break;
            }
            bit_set(valid, base + k);
            prop->at++;
        }
    }
    // The cursors that moved before the value that did not fit are now past the rows left out, so they are opened again
    // at the next node requested.
    for (uint32_t i = 0; *end && i < state->n_cursors; i++) prop_close(cursor_of(state, i));
    out->rows = (uint16_t)(base + n);
    *used = n;
    return CN_OK;
}

/* The cells of one node in the open row: the node, then the value of each property, with a FIXED8 value written in its
 * vector. */
static cn_status row_cells(struct exec_ctx *ctx, struct scan_state *state, struct exec_batch *out, uint64_t node,
                           bool *end)
{
    const val_ref id = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, node}, 2);
    CN_TRY(exec_batch_cell_set(ctx, out, state->out_col, &id));
    for (uint32_t i = 0; i < state->n_props_read; i++) {
        struct scan_prop *prop = prop_of(state, i);
        const struct fmt_value_ref *val = nullptr;
        const bool own = cursor_own(state, i);
        val_ref value;
        if (own)
            CN_TRY(prop_seek(ctx, state, i, node, &val));
        else
            CN_TRY(prop_point(ctx, state, i, &id, &value));
        if (own ? val == nullptr : value.tag == FMT_TAG_NULL) continue;
        const uint32_t col = state->out_col + 1 + i;
        uint64_t bits = 0;
        if (prop->fixed == 0) {
            if (own) CN_TRY(prop_cell(ctx, state, i, val, &value));
            CN_TRY(exec_batch_cell_set(ctx, out, col, &value));
        } else if (own ? !fixed_bits(val, prop->fixed, &bits) : !value_bits(&value, prop->fixed, &bits)) {
            prop->fixed = 0;
            *end = true;
            return CN_OK;
        } else {
            exec_col_fixed(out, col)[out->rows] = bits;
            bit_set(exec_col_valid(out, col), out->rows);
        }
    }
    return CN_OK;
}

static cn_status columns_rows(struct exec_ctx *ctx, struct scan_state *state, struct exec_batch *out,
                              const uint64_t *ids, const uint16_t *sel, uint32_t n, uint32_t *at, bool *end)
{
    while (*at < n && !*end) {
        CN_TRY(exec_batch_row_begin(out));
        bool keep = true;
        cn_status status = row_cells(ctx, state, out, ids[sel ? sel[*at] : *at], end);
        if (status == CN_OK && !*end && state->has_pred && !state->exact && !exec_batch_row_overflow(out)) {
            int8_t tri = 0;
            status = exec_expr_test(&state->pred, out, out->rows, &tri);
            keep = tri == 1;
        }
        if (status != CN_OK) {
            exec_batch_row_abort(ctx, out);
            return status;
        }
        if (*end) {
            exec_batch_row_abort(ctx, out);
            break;
        }
        if (!keep) {
            exec_batch_row_abort(ctx, out);
            (*at)++;
            continue;
        }
        status = exec_batch_row_end(ctx, out);
        if (status == CN_PENDING) {
            *end = true;
            break;
        }
        CN_TRY(status);
        (*at)++;
    }
    return CN_OK;
}

static cn_status span_consumer(exec_op *oper, struct scan_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (!ctx->read_only || ctx->profile || !exec_single_stage(oper) || state->out_col || state->n_props_read == 0)
        return CN_OK;
    exec_op *next = exec_consumer(oper);
    if (state->early && state->exact && state->unused > state->n_props_read && next && exec_counts_rows(next))
        state->counter = next;
    if (state->has_pred || state->n_props_read > 2) return CN_OK;
    if (next && next->kind == PLAN_OP_PROJECT) {
        CN_TRY(exec_project_columns(next, state->projected, &state->n_projected));
        if (!state->n_projected) return CN_OK;
        state->project_base = exec_out(next)->n_cols - state->n_projected;
        for (uint32_t i = 0; i < state->n_projected; i++)
            if (!state->projected[i] || state->projected[i] > state->n_props_read) return CN_OK;
        next = exec_consumer(next);
    }
    if (next && next->kind == PLAN_OP_TOP_K && state->n_projected) {
        state->consumer = next;
        return CN_OK;
    }
    if (state->project_base) return CN_OK;
    if (!next || (next->kind != PLAN_OP_HASH_DISTINCT && next->kind != PLAN_OP_HASH_AGG)) return CN_OK;
    state->consumer = next;
    for (uint32_t i = 0; i < state->n_props_read; i++)
        memset(prop_of(state, i)->groups, 0, sizeof prop_of(state, i)->groups);
    return CN_OK;
}

static cn_status consume_span(exec_op *oper, struct scan_state *state, const uint64_t *ids, uint32_t *n)
{
    struct exec_span props[3] = {0}, mapped[2];
    bool taken = false;
    for (uint32_t i = 0; i < state->n_props_read; i++) {
        const struct fmt_value_ref *value;
        CN_TRY(prop_seek(exec_op_ctx(oper), state, i, ids[0], &value));
        struct scan_prop *prop = prop_of(state, i);
        *n = dense_run(prop, ids, *n);
        if (!*n) break;
        props[i + 1] = (struct exec_span){&prop->numbers, value, prop->at};
    }
    if (*n) {
        for (uint32_t i = 0; i < state->n_projected; i++) mapped[i] = props[state->projected[i]];
        const struct exec_span *cols = state->n_projected ? mapped : props;
        uint32_t width = state->n_projected ? state->n_projected : 1u + state->n_props_read;
        struct exec_group_slot *cache[] = {prop_of(state, 0)->groups,
                                           state->n_props_read > 1 ? prop_of(state, 1)->groups : nullptr};
        CN_TRY(exec_group_span(state->consumer, cols, width, *n, cache, &taken));
    }
    if (!taken) {
        state->consumer = nullptr;
        *n = 0;
    }
    for (uint32_t i = 0; i < state->n_props_read; i++) prop_of(state, i)->at += *n;
    return CN_OK;
}

bool exec_span_numbers(const struct exec_span *span, uint32_t n, uint64_t *out)
{
    uint8_t tag = span->values->tag;
    if (tag != FMT_TAG_INTEGER && tag != FMT_TAG_FLOAT) return false;
    if (span->numbers->tag) {
        fmt_numbers_read(span->numbers, span->at, n, out);
        return true;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!fixed_bits(&span->values[i], tag, &out[i])) return false;
    }
    return true;
}

/* Only the rank relative to the heap root matters. Ties on the leading integer can still win on another key. */
static cn_status top_select(struct exec_ctx *ctx, struct scan_state *state, const struct exec_threshold *limit,
                            const uint64_t *ids, uint32_t *span, uint16_t *sel, uint32_t *kept)
{
    uint32_t col = state->projected[limit->col] - 1;
    struct scan_prop *prop = prop_of(state, col);
    const struct fmt_value_ref *value;
    CN_TRY(prop_seek(ctx, state, col, ids[0], &value));
    uint32_t n = dense_run(prop, ids, *span);
    if (!n) return CN_OK;
    if (!limit->text.ptr) {
        if (prop->numbers.tag != FMT_TAG_INTEGER) return CN_OK;
        int64_t low = limit->descending ? limit->integer : INT64_MIN;
        int64_t high = limit->descending ? INT64_MAX : limit->integer;
        uint64_t mask[FMT_MASK_WORDS];
        fmt_numbers_mask(&prop->numbers, prop->at, n, low, high, mask);
        *kept = mask_rows(mask, sel);
    } else {
        if (prop->numbers.tag && prop->numbers.tag != FMT_TAG_STRING) return CN_OK;
        const struct exec_span texts = {&prop->numbers, value, prop->at};
        uint8_t rank[FMT_BLOCK_ROWS_MAX + 1] = {0};
        uint32_t count = 0;
        for (uint32_t i = 0; i < n; i++) {
            const struct fmt_value_ref text = exec_span_value(&texts, i);
            if (text.tag != FMT_TAG_STRING || text.scalar > FMT_BLOCK_ROWS_MAX) return CN_OK;
            uint32_t code = (uint32_t)text.scalar;
            if (!code || !rank[code]) {
                cn_slice body = text.body;
                if (!body.len || body.ptr[0] >= 128 || body.ptr[0] + 1u != body.len) return CN_OK;
                uint64_t len = body.len - 1, common = len < limit->text.len ? len : limit->text.len;
                int order = memcmp(body.ptr + 1, limit->text.ptr, (size_t)common);
                rank[code] = order < 0 || (!order && len < limit->text.len) ? 1 : 2;
            }
            if (rank[code] == 1) sel[count++] = (uint16_t)i;
        }
        *kept = count;
    }
    *span = n;
    if (!*kept) prop->at += n;
    return CN_OK;
}

/* Fills batches from the element blocks of one range. Each batch is handed on when it is full or when a value does not
 * fit; the caller closes the element iterator and the cursors. */
static cn_status columns_run(exec_op *oper, struct scan_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct scan_area *area = area_of(state);
    struct exec_batch *out = exec_out(oper);
    const uint32_t col = state->tag == FMT_KS_NODE ? 0 : 1;
    const struct fmt_block *block = &area->block;
    bool resume = state->iter_open;
    if (!state->checked) {
        CN_TRY(span_consumer(oper, state));
        state->checked = true;
    }
    struct exec_threshold limit = {.col = UINT32_MAX};
    bool top = state->consumer && state->consumer->kind == PLAN_OP_TOP_K;
    if (top) {
        CN_TRY(exec_top_threshold(state->consumer, &limit));
        limit.col -= state->project_base;
    }
    if (!resume) {
        cn_slice from =
            state->resume_len ? (cn_slice){area->resume, state->resume_len} : (cn_slice){area->low, state->low_len};
        CN_TRY(store_iter_open(&area->iter, ctx->txn, &ctx->run, state->tag, state->graph, 0, from,
                               (cn_slice){area->high, state->high_len}, nullptr));
        state->iter_open = 1;
    }
    for (;;) {
        if (ctx->run.cancel && atomic_load(ctx->run.cancel)) return CN_ERR_CANCELLED;
        cn_status status = resume ? CN_OK : store_iter_next_block(&area->iter, &area->block);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        if (block->key_cols != col + 1 || block->has_value || !block->n_rows || block->n_rows > FMT_BLOCK_ROWS_MAX)
            return CN_ERR_CORRUPT_PAGE;
        if (!exec_ids_valid(block->columns[col], block->n_rows)) return CN_ERR_CORRUPT_PAGE;
        uint32_t at = resume ? state->pos : 0;
        resume = false;
        while (at < block->n_rows) {
            bool end = false;
            const uint64_t *ids = block->columns[col] + at;
            uint16_t sel[FMT_BLOCK_ROWS_MAX];
            uint32_t span = block->n_rows - at, kept = span, used = 0;
            if (state->consumer && !top) {
                uint32_t consumed = span;
                status = consume_span(oper, state, ids, &consumed);
                if (status != CN_OK) break;
                if (consumed) {
                    at += consumed;
                    continue;
                }
            }
            if (state->early) {
                bool exact = state->exact;
                uint64_t rows[FMT_MASK_WORDS];
                status = select_ids(ctx, state, ids, &span, rows, &state->exact);
                if (status != CN_OK) break;
                if (state->counter && state->exact) {
                    const int n = __builtin_popcountll(rows[0]) + __builtin_popcountll(rows[1]);
                    exec_count_add(state->counter, (uint64_t)n);
                    at += span;
                    continue;
                }
                kept = mask_rows(rows, sel);
                // Earlier rows can lack the inputs of a residual comparison.
                if (state->unused && exact && !state->exact && out->rows) {
                    state->pos = at;
                    return exec_emit(oper);
                }
                if (!kept) {
                    at += span;
                    continue;
                }
            }
            const uint16_t *selection = state->early ? sel : nullptr;
            if (limit.col < state->n_projected) {
                status = top_select(ctx, state, &limit, ids, &span, sel, &kept);
                if (status != CN_OK) break;
                if (!kept) {
                    at += span;
                    continue;
                }
                if (kept != span) selection = sel;
            }
            if (!out->rows && !(state->exact && state->unused > state->n_props_read))
                status = columns_layout(oper, state, ids[selection ? sel[0] : 0]);
            if (status != CN_OK) break;
            uint32_t n = kept < out->capacity - out->rows ? kept : out->capacity - out->rows;
            status = state->row_mode ? columns_rows(ctx, state, out, ids, selection, n, &used, &end)
                                     : columns_bulk(ctx, state, out, ids, selection, n, &used, &end);
            at += used == kept ? span : selection ? sel[used] : used;
            if (status == CN_OK && (end || out->rows == out->capacity)) {
                status = columns_select(oper, state);
                if (status == CN_OK && out->rows > 0) {
                    state->pos = at;
                    if (!ctx->read_only || end || state->row_mode) {
                        columns_resume(state, block, at);
                        iter_end(state);
                    }
                    return exec_emit(oper);
                }
            }
            if (status != CN_OK) break;
        }
        columns_resume(state, block, at);
        CN_TRY(status);
    }
}

static cn_status scan_columns(exec_op *oper, struct scan_state *state)
{
    for (;;) {
        if (!state->range_ready) {
            bool more = false;
            CN_TRY(range_next(oper, state, nullptr, 0, &more));
            if (!more) break;
            state->range_ready = 1;
        }
        cn_status status = columns_run(oper, state);
        if (status == CN_PENDING && exec_out(oper)->rows) return status;
        iter_end(state);
        CN_TRY(status);
        range_done(state);
    }
    state->range = 0;
    state->next_src = 0;
    return columns_select(oper, state);
}

/* Without a child, the ranges run once, from finish. */
static cn_status scan_finish(exec_op *oper)
{
    struct scan_state *state = scan_of(oper);
    if (state->count && !state->emitted_once) {
        CN_TRY(count_row(oper, state));
        state->emitted_once = 1;
    }
    if (!state->has_child && !state->emitted_once) {
        CN_TRY(columns_mode(oper, state));
        CN_TRY(state->columns == 1 ? scan_columns(oper, state) : scan_row(oper, state, nullptr, 0));
        state->emitted_once = 1;
    }
    return CN_EOF;
}

static void scan_close(exec_op *oper)
{
    struct scan_state *state = scan_of(oper);
    if (state->has_pred) exec_expr_close(&state->pred);
    state->has_pred = 0;
    if (state->slab.ptr == nullptr) return;
    each_close(exec_op_ctx(oper), state);
    if (state->kind == SRC_QUAD) pc_array_close(&area_of(state)->graphs);
    iter_end(state);
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
    for (uint32_t i = 0; i < state->n_cursors; i++)
        exec_op_slab_put(oper, ((struct scan_props *)state->prop_slab.ptr)->slab[i]);
    state->n_cursors = state->n_props_read = 0;
    if (state->prop_slab.ptr != nullptr) exec_op_slab_put(oper, state->prop_slab);
    state->prop_slab = (mem_slab){0};
}

const exec_vtab exec_scan_vtab = {scan_open, scan_push, scan_finish, exec_no_park, exec_no_park, scan_close};
const exec_vtab exec_seek_vtab = {seek_open, scan_push, scan_finish, exec_no_park, exec_no_park, scan_close};
