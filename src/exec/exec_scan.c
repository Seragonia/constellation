#include "exec_internal.h"
#include <stdlib.h>

/* Scan and Seek: one key range at a time through a store iterator, resumed from its last key after a full output
 * batch. A Scan or Seek with a child runs its ranges once per input row and keeps the row's cells in front. */

enum : uint32_t { TYPES_MAX = 256, PROG_MAX = 1024, PROBE_BYTES = FMT_INLINE_VALUE_MAX + 16 };
enum : uint8_t { SRC_NODES = 1, SRC_LABEL, SRC_RELS, SRC_RTYPE, SRC_SEEK, SRC_INDEX, SRC_QUAD };
/* Quads: the graph column of the default graph (0), of any named graph, or of the listed graphs; with merge, the
 * default graph is the merge of the listed ones (FROM), so a triple in an earlier listed graph is not repeated. */
enum : uint8_t { G_DEFAULT = 1, G_NAMED, G_LISTED };
enum : uint32_t { GRAPHS_MAX = 256, TERM_BYTES = FMT_INLINE_VALUE_MAX + 1 };

struct scan_area {
    struct store_iter iter;
    struct store_iter side;
    uint64_t types[TYPES_MAX];
    union {
        struct exec_label_insn prog[PROG_MAX]; /* a label program: a Scan with one has no column batches */
        struct fmt_block block;                /* a column Scan's element block: no label program is compiled */
    };
    bool stack[PROG_MAX];
    uint64_t labels[PROG_MAX + 1]; /* of the node tested: its first label and those the program names */
    uint64_t props[CAT_PROPS_MAX];
    val_ref probe[CAT_PROPS_MAX];
    uint8_t probe_bytes[CAT_PROPS_MAX][PROBE_BYTES];
    uint8_t low[FMT_KEY_MAX];
    uint8_t high[FMT_KEY_MAX];
    uint8_t resume[FMT_KEY_MAX];
    uint64_t quad[3]; /* the bound s, p, o term ids */
    uint64_t graphs[GRAPHS_MAX];
    uint8_t terms[4][TERM_BYTES];
    struct exec_vprog vprog; /* the predicate as batch steps, for a column Scan's finished batch */
    uint8_t equal[64];
    uint32_t equal_len, equal_prop;
    int64_t first_day, last_day;
    uint32_t date_prop;
};
static_assert(sizeof(struct scan_area) <= MEM_SLAB_BYTES);

struct scan_state {
    mem_slab slab;
    struct exec_expr pred;
    uint64_t graph;
    uint64_t label;     /* SRC_LABEL: the range's label */
    uint64_t key_index; /* SRC_INDEX: the KS_KEY index component */
    uint64_t src;       /* SRC_RTYPE: the source whose range runs; next_src the first not yet read */
    uint64_t next_src;
    plan_ref keys; /* SRC_SEEK, SRC_INDEX: the compiled key expressions */
    uint32_t n_keys;
    uint32_t out_col;
    uint32_t n_prog;
    uint32_t n_types;
    uint32_t pos;
    uint32_t range;
    uint32_t n_labels;
    uint16_t tag; /* the keyspace a SRC_SEEK reads */
    uint16_t low_len, high_len, resume_len;
    uint32_t n_graphs;
    uint8_t kind, element, n_props, has_pred, has_child, iter_open, range_ready, emitted_once;
    uint8_t bound, graph_mode, merge, none; /* quads: s, p, o bits; none when a constant term is absent */
    uint8_t each;                           /* PLAN_NODE_SEEK_EACH: range is the position in the key's list */
    uint8_t count;                          /* plan_scan.count */
    uint8_t columns;                        /* 0 undecided, 1 the column path, 2 the row path */
    uint8_t kinds_set, row_mode;            /* the properties' kinds are decided; the batches go row by row */
    uint8_t userids;                        /* a Gremlin node Seek: a key is a user-supplied id first */
    uint16_t n_props_read;                  /* plan_scan.props: a slab each, listed in prop_slab */
    mem_slab prop_slab;
};
static_assert(sizeof(struct scan_state) <= sizeof(((exec_op *)nullptr)->priv));

/* A property a node Scan reads beside its elements: one forward cursor over its KS_NPROP range (property, node), read
 * a decoded block at a time and merged with the elements in node order, so the scan reads the range once instead of
 * descending once per node. */
struct scan_prop {
    struct store_iter iter;
    struct fmt_block block;
    uint64_t key;
    uint32_t at;
    uint8_t open, done, has_low, has_high;
    uint8_t fixed;           /* the FIXED8 tag its column has in the batches, 0 for a cell column */
    struct bt_pred pred;     /* from plan_scan.prop_bounds: the first 8 bytes of the bounds' openCypher keys */
    uint8_t low[8], high[8]; /* the pred's bounds, inclusive */
    uint8_t enc[1 + FMT_INLINE_VALUE_MAX]; /* a value's tag and body together, for val_decode */
};
static_assert(sizeof(struct scan_prop) <= MEM_SLAB_BYTES);
struct scan_props {
    mem_slab slab[EXEC_SCAN_PROPS_MAX];
};
static_assert(sizeof(struct scan_props) <= MEM_SLAB_BYTES);
/* A cursor whose rows end this far below the next node opens again at that node, so a sparse label scan seeks. */
enum : uint64_t { PROP_GAP = FMT_BLOCK_ROWS_MAX };

static struct scan_state *scan_of(exec_op *oper)
{
    return (struct scan_state *)(void *)oper->priv;
}

static struct scan_area *area_of(const struct scan_state *state)
{
    return (struct scan_area *)state->slab.ptr;
}

static struct scan_prop *prop_of(const struct scan_state *state, uint32_t i)
{
    return (struct scan_prop *)((const struct scan_props *)state->prop_slab.ptr)->slab[i].ptr;
}

static int u64_cmp(const void *lhs, const void *rhs)
{
    uint64_t left = *(const uint64_t *)lhs;
    uint64_t right = *(const uint64_t *)rhs;
    return (left > right) - (left < right);
}

/* Opening. */

/* A LABEL that is a direct child of the program's root, its id as compiled from its name. The program is in postfix
 * order, so each child's subtree ends at its root, right before the next one's or the root. */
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

/* Node labels: one known LABEL reads its KS_LABEL range; an AND with a known LABEL child reads that range and tests
 * the rest; anything else scans KS_NODE and tests. */
static cn_status node_labels_open(struct exec_ctx *ctx, struct scan_state *state, plan_ref labels)
{
    struct scan_area *area = area_of(state);
    state->kind = SRC_NODES;
    if (labels == 0) return CN_OK;
    struct plan_expr top;
    CN_TRY(exec_object_get(ctx, labels, &top, sizeof top));
    CN_TRY(exec_labels_compile(ctx, labels, area->prog, PROG_MAX, &state->n_prog));
    if (top.kind == PLAN_EXPR_LABEL) {
        state->kind = SRC_LABEL;
        state->label = area->prog[0].id; /* resolved from its name; top.arg may be PLAN_ID_ANY */
        state->n_prog = 0;
        return CN_OK;
    }
    if (top.kind == PLAN_EXPR_AND && top_label(area->prog, state->n_prog, &state->label)) state->kind = SRC_LABEL;
    return CN_OK;
}

/* Relationship types: a plain list (one LABEL, or an OR of LABELs) reads KS_RTYPE per type; anything else scans
 * KS_OUT and tests each type. */
static cn_status rel_types_open(struct exec_ctx *ctx, struct scan_state *state, plan_ref types)
{
    struct scan_area *area = area_of(state);
    state->kind = SRC_RELS;
    if (types == 0) return CN_OK;
    uint32_t n = 0;
    CN_TRY(exec_labels_compile(ctx, types, area->prog, PROG_MAX, &n));
    bool plain = n == 1 ? area->prog[0].kind == PLAN_EXPR_LABEL
                        : area->prog[n - 1].kind == PLAN_EXPR_OR && area->prog[n - 1].n_children == n - 1;
    for (uint32_t i = 0; i + 1 < n && plain; i++) plain = area->prog[i].kind == PLAN_EXPR_LABEL;
    if (!plain || n > TYPES_MAX) {
        state->n_prog = n;
        return CN_OK;
    }
    state->kind = SRC_RTYPE;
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

/* The term id of a constant term expression; found false when the database holds no such term. */
static cn_status term_of(struct exec_ctx *ctx, uint64_t graph, plan_ref expr, bool *found, uint64_t *id)
{
    struct exec_expr prog;
    val_ref value;
    CN_TRY(exec_expr_open(&prog, ctx, expr));
    cn_status status = exec_expr_eval(&prog, nullptr, 0, &value);
    if (status == CN_OK) status = store_term_find(ctx->txn, graph, &value, found, id);
    exec_expr_close(&prog);
    return status;
}

static cn_status graphs_add(struct exec_ctx *ctx, struct scan_state *state, plan_ref list)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(ctx->arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref expr = 0;
        bool found = false;
        uint64_t id = 0;
        CN_TRY(plan_list_get(ctx->arena, list, i, &expr));
        CN_TRY(term_of(ctx, state->graph, expr, &found, &id));
        if (!found) continue;
        if (state->n_graphs == GRAPHS_MAX) return CN_ERR_MEMORY_LIMIT;
        area_of(state)->graphs[state->n_graphs++] = id;
    }
    return CN_OK;
}

/* Key column order of the three quad keyspaces, as positions of (s, p, o); the graph is the fourth column. */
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
    const plan_ref terms[3] = {quad.s, quad.p, quad.o};
    for (uint32_t i = 0; i < 3; i++) {
        bool found = false;
        if (terms[i] == 0) continue;
        CN_TRY(term_of(ctx, state->graph, terms[i], &found, &area->quad[i]));
        if (!found) state->none = 1;
        state->bound |= (uint8_t)(1u << i);
    }
    state->tag = (state->bound & 1) != 0   ? FMT_KS_SPOG
                 : (state->bound & 2) != 0 ? FMT_KS_POSG
                 : (state->bound & 4) != 0 ? FMT_KS_OSPG
                                           : FMT_KS_SPOG;
    if (quad.g == 0) {
        state->graph_mode = params->dataset == 0 ? G_DEFAULT : G_LISTED;
        state->merge = params->dataset != 0;
        return params->dataset == 0 ? CN_OK : graphs_add(ctx, state, params->dataset);
    }
    struct plan_expr graph_expr;
    CN_TRY(exec_object_get(ctx, quad.g, &graph_expr, sizeof graph_expr));
    if (graph_expr.kind == PLAN_EXPR_WILDCARD) {
        state->graph_mode = params->dataset == 0 ? G_NAMED : G_LISTED;
        return params->dataset == 0 ? CN_OK : graphs_add(ctx, state, params->dataset);
    }
    // One named graph, which must be among FROM NAMED when the query lists them.
    bool found = false;
    uint64_t id = 0;
    state->graph_mode = G_LISTED;
    CN_TRY(term_of(ctx, state->graph, quad.g, &found, &id));
    if (params->dataset != 0) {
        CN_TRY(graphs_add(ctx, state, params->dataset));
        bool listed = false;
        for (uint32_t i = 0; i < state->n_graphs; i++) listed = listed || area->graphs[i] == id;
        found = found && listed;
    }
    state->n_graphs = 0;
    if (found) area->graphs[state->n_graphs++] = id;
    return CN_OK;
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

/* Narrows the cursor's zone-map bounds to a Filter's comparison of its property with a value: the first 8 bytes of
 * the value's openCypher key, zero padded like the leaves' summaries, so a leaf outside them holds no value that
 * compares true. Only numbers and strings, whose keys order as openCypher compares them; NaN never bounds. */
static cn_status bound_add(struct exec_ctx *ctx, struct scan_state *state, plan_ref ref, bool early)
{
    struct plan_scan_bound bound;
    val_ref value;
    CN_TRY(exec_object_get(ctx, ref, &bound, sizeof bound));
    if (bound.prop >= state->n_props_read) return CN_ERR_INTERNAL;
    struct exec_expr program;
    CN_TRY(exec_expr_open(&program, ctx, bound.value));
    cn_status status = exec_expr_eval(&program, nullptr, 0, &value);
    struct head_sink sink = {{head_write}, {0}, 0};
    const bool keyed = status == CN_OK && (value.tag == FMT_TAG_STRING || value.tag == FMT_TAG_INTEGER ||
                                           value.tag == FMT_TAG_DATE ||
                                           (value.tag == FMT_TAG_FLOAT && value.u.f == value.u.f));
    if (status == CN_OK && keyed) status = val_key(&value, VAL_CMP_CYPHER, ctx->run.pool, &sink.base);
    struct scan_area *area = area_of(state);
    if (status == CN_OK && early && bound.op == PLAN_CMP_EQ && value.tag == FMT_TAG_STRING &&
        value.u.s.len <= sizeof area->equal) {
        area->equal_prop = bound.prop;
        area->equal_len = (uint32_t)value.u.s.len;
        if (area->equal_len != 0) memcpy(area->equal, value.u.s.ptr, area->equal_len);
    }
    if (status == CN_OK && early && value.tag == FMT_TAG_DATE &&
        (area->date_prop == UINT32_MAX || area->date_prop == bound.prop)) {
        int64_t day;
        memcpy(&day, value.u.raw, sizeof day);
        area->date_prop = bound.prop;
        if (bound.op == PLAN_CMP_GE || bound.op == PLAN_CMP_GT || bound.op == PLAN_CMP_EQ) {
            day += bound.op == PLAN_CMP_GT;
            if (day > area->first_day) area->first_day = day;
        }
        if (bound.op == PLAN_CMP_LE || bound.op == PLAN_CMP_LT || bound.op == PLAN_CMP_EQ) {
            day -= bound.op == PLAN_CMP_LT;
            if (day < area->last_day) area->last_day = day;
        }
    }
    exec_expr_close(&program);
    CN_TRY(status);
    if (!keyed) return CN_OK;
    struct scan_prop *prop = prop_of(state, bound.prop);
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
    for (uint32_t i = 0; i < n; i++) {
        CN_TRY(exec_op_slab(oper, &props->slab[i]));
        state->n_props_read = (uint16_t)(i + 1);
        struct scan_prop *prop = prop_of(state, i);
        memset(prop, 0, offsetof(struct scan_prop, enc));
        CN_TRY(plan_list_get(ctx->arena, list, i, &prop->key));
    }
    struct plan_sem sem;
    uint64_t n_bounds = 0;
    CN_TRY(plan_sem_get(ctx->arena, &sem));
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
    area_of(state)->equal_prop = UINT32_MAX;
    area_of(state)->date_prop = UINT32_MAX;
    area_of(state)->first_day = INT64_MIN;
    area_of(state)->last_day = INT64_MAX;
    if (params.predicate != 0) {
        CN_TRY(exec_expr_open(&state->pred, ctx, params.predicate));
        state->has_pred = 1;
    }
    if (params.props != 0 && params.element != PLAN_ELEMENT_NODE) return CN_ERR_INTERNAL;
    if (params.props != 0) CN_TRY(props_open(oper, ctx, state, params.props, params.prop_bounds, params.early_bounds));
    if (params.element == PLAN_ELEMENT_QUAD) return quad_open(ctx, state, &params);
    if (params.count != 0) {
        if (params.element != PLAN_ELEMENT_NODE || state->has_child || state->has_pred || params.props != 0)
            return CN_ERR_INTERNAL;
        CN_TRY(node_labels_open(ctx, state, params.labels));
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
    /* Catalog ids come from one sequence, so an id names either an index or a constraint's KS_KEY entries. */
    cn_status status = store_catalog_get(ctx->txn, CAT_INDEX, params.index, &entry);
    if (status == CN_OK) {
        CN_TRY(store_cat_index_decode(&entry, &index));
    } else {
        struct cat_constraint con;
        if (status != CN_ERR_ENTITY_NOT_FOUND) return status;
        CN_TRY(store_catalog_get(ctx->txn, CAT_CONSTRAINT, params.index, &entry));
        CN_TRY(store_cat_constraint_decode(&entry, &con));
        index = (struct cat_index){.key_index = con.key_index, .element = con.element, .n_props = con.n_props};
        memcpy(index.props, con.props, sizeof index.props);
    }
    if (index.key_index == 0 || state->n_keys != index.n_props) return CN_ERR_INTERNAL;
    state->key_index = index.key_index;
    state->element = index.element;
    state->n_props = index.n_props;
    memcpy(area_of(state)->props, index.props, sizeof index.props);
    return CN_OK;
}

/* Ranges. */

static void prop_close(struct scan_prop *prop)
{
    if (prop->open) store_iter_close(&prop->iter);
    prop->open = 0;
}

/* Every cursor closes when a range stops, so no pin outlives the call. */
static void iter_end(struct scan_state *state)
{
    if (state->iter_open) store_iter_close(&area_of(state)->iter);
    state->iter_open = 0;
    for (uint32_t i = 0; i < state->n_props_read; i++) prop_close(prop_of(state, i));
}

static void range_prefix(struct scan_state *state, uint16_t tag, const uint64_t *cols, uint32_t n)
{
    struct scan_area *area = area_of(state);
    state->tag = tag;
    state->low_len = (uint16_t)exec_key_make(area->low, tag, state->graph, cols, n);
    state->high_len = (uint16_t)exec_key_after_prefix(area->low, state->low_len, area->high);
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

/* An id from a key value: a non-negative integer, a float that equals one, a node or relationship's id, or the node
 * part of a node's element id n<graph>:<node>. The residual Filter checks the graph part. */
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

/* A Seek's node id from a key value; a Gremlin key names the node whose user-supplied id it is first (06-model.md). */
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
    *usable = key_id(value, id);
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

/* The row's index probe: each key value copied into the area, since an evaluation borrows the worker's scratch. */
static cn_status probe_values(struct exec_ctx *ctx, struct scan_state *state, const struct exec_batch *batch,
                              uint32_t row, bool *usable)
{
    struct scan_area *area = area_of(state);
    *usable = true;
    for (uint32_t i = 0; i < state->n_keys; i++) {
        val_ref value;
        CN_TRY(exec_exprs_eval(ctx, state->keys, i, batch, row, &value));
        if (value.tag == FMT_TAG_NULL || value.tag == FMT_TAG_UNBOUND) {
            *usable = false;
            return CN_OK;
        }
        struct probe_sink sink = {{probe_sink_write}, area->probe_bytes[i], 0};
        CN_TRY(val_encode(&value, &sink.base));
        base_cursor cursor = {area->probe_bytes[i], area->probe_bytes[i] + sink.len};
        if (!val_decode(&cursor, &area->probe[i])) return CN_ERR_INTERNAL;
    }
    return CN_OK;
}

/* SEEK_EACH: from position state->range on, the first non-null item of the row's list that no later position repeats,
 * copied into the probe, so each distinct item is sought once; have false past the end. */
static cn_status each_item(struct exec_ctx *ctx, struct scan_state *state, const struct exec_batch *batch, uint32_t row,
                           bool *have)
{
    struct scan_area *area = area_of(state);
    val_ref list, key, item;
    struct fn_iter iter;
    *have = false;
    CN_TRY(exec_exprs_eval(ctx, state->keys, 0, batch, row, &list));
    if (list.tag == FMT_TAG_NULL || list.tag == FMT_TAG_UNBOUND) return CN_OK;
    if (list.tag != FMT_TAG_LIST && list.tag != FMT_TAG_LOB_REF)
        return exec_error(ctx, CN_ERR_TYPE, EXEC_DETAIL_OPERAND_TYPE, nullptr, 0);
    CN_TRY(fn_iter_open(&iter, ctx, &list));
    // shortcut: one walk of the list per position, quadratic in its length; IN lists are short.
    cn_status status = CN_OK;
    for (uint32_t pos = 0; status == CN_OK; pos++) {
        status = fn_iter_next(&iter, &key, &item);
        if (status != CN_OK || pos < state->range) continue;
        if (!*have && item.tag == FMT_TAG_NULL) {
            state->range++;
            continue;
        }
        if (!*have) {
            struct probe_sink sink = {{probe_sink_write}, area->probe_bytes[0], 0};
            status = val_encode(&item, &sink.base);
            base_cursor cursor = {area->probe_bytes[0], area->probe_bytes[0] + sink.len};
            if (status == CN_OK && !val_decode(&cursor, &area->probe[0])) status = CN_ERR_INTERNAL;
            *have = true;
            continue;
        }
        int8_t tri = 0;
        status = val_equal(&area->probe[0], &item, VAL_CMP_CYPHER, ctx->vals, &tri);
        if (status == CN_OK && tri == 1) {
            // A later position holds the same item: this one is skipped, and the walk starts again past it.
            *have = false;
            state->range++;
            fn_iter_close(&iter);
            CN_TRY(fn_iter_open(&iter, ctx, &list));
            pos = UINT32_MAX;
        }
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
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
        // The next source with a relationship of the type, from KS_RTYPE (type, src, rel_id), then its KS_OUT range.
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
            if (status == CN_OK) src = exec_key_col(rows->row[0].key.ptr, 1);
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
        uint32_t n_ranges = state->graph_mode == G_LISTED ? state->n_graphs : 1;
        if (state->none || state->range >= n_ranges) return CN_OK;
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
        for (bool have = true; state->each; state->range++) {
            CN_TRY(each_item(ctx, state, batch, row, &have));
            if (!have) return CN_OK;
            CN_TRY(seek_id(ctx, state, &area->probe[0], &cols[0], &usable));
            if (!usable) continue;
            range_prefix(state, state->tag, cols, 1);
            *more = true;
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
        if (state->range != 0 && !state->each) return CN_OK;
        bool usable = false;
        if (state->each)
            CN_TRY(each_item(ctx, state, batch, row, &usable));
        else
            CN_TRY(probe_values(ctx, state, batch, row, &usable));
        if (!usable) return CN_OK;
        uint32_t low_len = 0;
        uint32_t high_len = 0;
        CN_TRY(store_index_range(ctx->txn, state->graph, state->key_index, area->probe, state->n_keys, area->low,
                                 &low_len, area->high, &high_len));
        state->tag = FMT_KS_KEY;
        state->low_len = (uint16_t)low_len;
        state->high_len = (uint16_t)high_len;
        *more = true;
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

/* A node has any number of labels: the test needs those its program names, and one of any name for a wildcard. */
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

/* Whether node passes the label test; a node not visible to the statement does not. */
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

/* The relationship rel_id of (src, type, *) in KS_OUT, for a KS_RTYPE seek that lacks the target. */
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
        for (uint32_t i = 0; status == CN_OK && i < rows->n && !*found; i++)
            if (exec_key_col(rows->row[i].key.ptr, 3) == rel_id) {
                *dst = exec_key_col(rows->row[i].key.ptr, 2);
                *found = true;
            }
    }
    store_iter_close(&area->side);
    return status == CN_EOF ? CN_OK : status;
}

/* Whether a KS_KEY owner's indexed properties equal the probe: a cut value component also holds other tuples. */
struct recheck {
    struct exec_ctx *ctx;
    struct scan_state *state;
    uint32_t equal;
};

static cn_status recheck_prop(void *ctx, uint64_t prop, cn_slice value_enc, bool)
{
    struct recheck *check = ctx;
    const struct scan_area *area = area_of(check->state);
    for (uint32_t i = 0; i < check->state->n_props; i++) {
        if (area->props[i] != prop) continue;
        base_cursor cursor = {value_enc.ptr, value_enc.ptr + value_enc.len};
        val_ref stored;
        int8_t tri = 0;
        if (!val_decode(&cursor, &stored)) return CN_ERR_CORRUPT_PAGE;
        CN_TRY(val_equal(&area->probe[i], &stored, VAL_CMP_CYPHER, check->ctx->vals, &tri));
        if (tri == 1) check->equal |= 1u << i;
    }
    return CN_OK;
}

/* The element a key names; false to skip the key. */
/* Whether the quad (s, p, o) is in a listed graph before the range's, for the merged default graph. */
static cn_status quad_seen(struct exec_ctx *ctx, struct scan_state *state, const uint64_t *spog, bool *seen)
{
    struct scan_area *area = area_of(state);
    *seen = false;
    for (uint32_t i = 0; i < state->range && !*seen; i++) {
        uint8_t low[FMT_KEY_MAX];
        uint8_t high[FMT_KEY_MAX];
        uint32_t low_len = exec_key_make(low, FMT_KS_SPOG, state->graph,
                                         (const uint64_t[]){spog[0], spog[1], spog[2], area->graphs[i]}, 4);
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

/* A quad key as its four term values; false to skip it. */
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
                                       : spog[3] != area->graphs[state->range])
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
        CN_TRY(node_passes(ctx, state, node, keep));
        *out = exec_element(FMT_TAG_NODE, (const uint64_t[]){graph, node}, 2);
        return CN_OK;
    }
    case FMT_KS_OUT:
    case FMT_KS_IN: {
        if (key.len != EXEC_KEY_HEAD + 32) return CN_ERR_CORRUPT_PAGE;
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
        uint64_t dst = 0;
        CN_TRY(rel_target(ctx, state, src, type, rel_id, keep, &dst));
        *out = exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){graph, src, type, dst, rel_id}, 5);
        return CN_OK;
    }
    default: {
        // KS_KEY ends with its owner: a node id, or (src, type, dst, rel_id).
        bool node = state->element == CAT_ELEM_NODE;
        uint32_t owner_bytes = node ? 8 : 32;
        if (key.len < (size_t)state->low_len || key.len < owner_bytes) return CN_ERR_CORRUPT_PAGE;
        uint64_t ids[4];
        for (uint32_t i = 0; i < owner_bytes / 8; i++) {
            ids[i] = 0;
            for (uint32_t byte = 0; byte < 8; byte++)
                ids[i] = ids[i] << 8 | bytes[key.len - owner_bytes + (size_t)8 * i + byte];
        }
        *out = node ? exec_element(FMT_TAG_NODE, (const uint64_t[]){graph, ids[0]}, 2)
                    : exec_element(FMT_TAG_RELATIONSHIP, (const uint64_t[]){graph, ids[0], ids[1], ids[2], ids[3]}, 5);
        // An uncut probe's range holds only its own tuple; a cut one is checked against the stored values.
        if (state->low_len < EXEC_KEY_HEAD + 8 + 400) {
            *keep = true;
            return CN_OK;
        }
        struct recheck check = {ctx, state, 0};
        struct store_owner owner = {.kind = node ? FMT_TAG_NODE : FMT_TAG_RELATIONSHIP, .graph = graph, .node = ids[0]};
        if (!node) {
            owner.type = ids[1];
            owner.dst = ids[2];
            owner.rel_id = ids[3];
        }
        cn_status status = store_element_props(ctx->txn, &owner, recheck_prop, &check);
        if (status == CN_ERR_ENTITY_NOT_FOUND) return CN_OK;
        CN_TRY(status);
        *keep = check.equal == (1u << state->n_props) - 1;
        return CN_OK;
    }
    }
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
        if (prop->at == block->n_rows) {
            if (prop->done) return CN_OK;
            if (block->n_rows != 0 && node - block->columns[1][block->n_rows - 1] > PROP_GAP) {
                prop_close(prop);
                continue;
            }
            cn_status status = store_iter_next_block(&prop->iter, block);
            prop->at = 0;
            if (status == CN_EOF) {
                block->n_rows = 0;
                prop->done = 1;
                return CN_OK;
            }
            CN_TRY(status);
            if (block->arity != 2 || !block->has_value) return CN_ERR_CORRUPT_PAGE;
        }
        uint64_t owner = block->columns[1][prop->at];
        if (owner > node) return CN_OK;
        if (owner < node) {
            prop->at++;
            continue;
        }
        *out = &block->values[prop->at];
        return CN_OK;
    }
}

/* The value a stored value decodes to. */
static cn_status prop_cell(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, const struct fmt_value_ref *val,
                           val_ref *out)
{
    struct scan_prop *prop = prop_of(state, i);
    if (val->tag == FMT_TAG_LOB_REF) {
        lob_loc loc;
        CN_TRY(store_row_lob(ctx->txn, val->body, &loc));
        *out = (val_ref){.tag = FMT_TAG_LOB_REF};
        memcpy(out->u.raw, &loc, sizeof loc);
        return CN_OK;
    }
    if (val->body.len > FMT_INLINE_VALUE_MAX) return CN_ERR_CORRUPT_PAGE;
    prop->enc[0] = val->tag;
    if (val->body.len != 0) memcpy(prop->enc + 1, val->body.ptr, val->body.len);
    base_cursor cursor = {prop->enc, prop->enc + 1 + val->body.len};
    if (!val_decode(&cursor, out) || cursor.p != cursor.end) return CN_ERR_CORRUPT_PAGE;
    return CN_OK;
}

/* The value of property i of node, as a value; null when it has none there. */
static cn_status prop_value(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, uint64_t node, val_ref *out)
{
    const struct fmt_value_ref *val = nullptr;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    CN_TRY(prop_seek(ctx, state, i, node, &val));
    return val == nullptr ? CN_OK : prop_cell(ctx, state, i, val, out);
}

/* The stored value of node at the cursor's place, without a call: nullptr when the cursor has to move first. */
static inline const struct fmt_value_ref *prop_here(const struct scan_prop *prop, uint64_t node)
{
    const struct fmt_block *block = &prop->block;
    if (!prop->open || prop->at >= block->n_rows || block->columns[1][prop->at] != node) return nullptr;
    return &block->values[prop->at];
}

/* The FIXED8 tag a column of values of this stored tag has, 0 for a value that is not a number or boolean. */
static uint8_t fixed_tag(uint8_t tag)
{
    if (tag == FMT_TAG_INTEGER || tag == FMT_TAG_FLOAT) return tag;
    return tag == FMT_TAG_TRUE || tag == FMT_TAG_FALSE ? FMT_TAG_TRUE : 0;
}

/* The 8 bytes of a stored value of the FIXED8 tag, as val_decode reads them; false when val_decode would give another
 * value (a body of another length, another tag), and the column then becomes a cell column. */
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

static void bit_set(uint64_t *words, uint32_t idx)
{
    words[idx / 64] |= 1ull << (idx % 64);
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
        status = prop_value(ctx, state, i, exec_u64_at(elements[0].u.raw, 1), &value);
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
            cn_slice key = rows->row[i].key;
            val_ref element[4];
            bool keep = false;
            if (key.len > FMT_KEY_MAX) return CN_ERR_CORRUPT_PAGE;
            CN_TRY(key_element(ctx, state, key, element, &keep));
            if (!keep) continue;
            status = emit(oper, state, batch, row, element);
            if (status == CN_PENDING) {
                memcpy(area->resume, key.ptr, key.len);
                state->resume_len = (uint16_t)key.len;
            }
            CN_TRY(status);
        }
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

/* Count mode: the number of the Scan's nodes at the statement's view, from the statistic the store keeps per label
 * and per graph, as one row. A label the dictionary lacks has no node. */
static cn_status count_row(exec_op *oper, struct scan_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *out = exec_out(oper);
    const uint64_t subject[3] = {state->kind == SRC_LABEL ? state->label : 0, 0, 0};
    int64_t nodes = 0;
    if (state->kind == SRC_LABEL && state->label == PLAN_ID_ANY) return CN_OK;
    CN_TRY(store_stat_read(ctx->txn, state->graph, STAT_NODES, subject, &nodes));
    if (nodes <= 0) return CN_OK;
    const val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = nodes};
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_batch_cell_set(ctx, out, state->out_col, &total);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    return exec_row_end_or_emit(oper, out);
}

/* Columns: a label or node Scan with no label program and no child fills its output batch a column at a time from the
 * decoded blocks of its element range and of its property cursors, when each property's values fit the kind its
 * column has. A value that does not fit turns that column into a cell column for the rest of the scan. */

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

/* The tag a property's first value at or after node gives its column: a value not yet read stays in the cursor. */
static cn_status prop_peek(struct exec_ctx *ctx, struct scan_state *state, uint32_t i, uint64_t node, uint8_t *tag)
{
    const struct scan_prop *prop = prop_of(state, i);
    const struct fmt_value_ref *val = nullptr;
    CN_TRY(prop_seek(ctx, state, i, node, &val));
    if (val == nullptr && prop->open && prop->at < prop->block.n_rows) val = &prop->block.values[prop->at];
    *tag = val == nullptr ? 0 : fixed_tag(val->tag);
    return CN_OK;
}

/* Lays the empty batch out for the properties' kinds. The first layout decides the kinds from the values at node. */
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
        if (tag == 0) state->row_mode = 1;
    }
    if (changed) CN_TRY(exec_batch_init(out, defs, out->n_cols, out->morsel, out->batch));
    return CN_OK;
}

/* The resume key: the element at block's position at, or past its last one the element after that. */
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

/* The batch's predicate as a selection: the rows it holds, the batch evaluator's when it can, else the row
 * interpreter's. A batch that keeps no row is cleared. Row-mode batches are filtered as their rows are made. */
static cn_status columns_select(exec_op *oper, struct scan_state *state)
{
    struct scan_area *area = area_of(state);
    struct exec_batch *out = exec_out(oper);
    if (!state->has_pred || state->row_mode || out->rows == 0) return CN_OK;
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

/* The bulk fill, for a batch whose property columns are all FIXED8: the nodes of block from *at on, as many as the
 * batch has room for, each property's values written from its cursor. end: the batch goes on after the rows placed,
 * because a value did not fit its column, which then becomes a cell column. */
static cn_status columns_bulk(struct exec_ctx *ctx, struct scan_state *state, struct exec_batch *out,
                              const struct fmt_block *block, uint32_t *at, bool *end)
{
    const uint32_t col = state->tag == FMT_KS_NODE ? 0 : 1;
    const uint64_t *ids = block->columns[col] + *at;
    const uint32_t base = out->rows;
    uint32_t n = block->n_rows - *at;
    if (n > out->capacity - base) n = out->capacity - base;
    struct exec_node *nodes = exec_col_node(out, state->out_col);
    uint64_t *node_valid = exec_col_valid(out, state->out_col);
    for (uint32_t k = 0; k < n; k++) {
        nodes[base + k] = (struct exec_node){.graph = state->graph, .id = ids[k]};
        bit_set(node_valid, base + k);
    }
    for (uint32_t i = 0; i < state->n_props_read && n > 0; i++) {
        struct scan_prop *prop = prop_of(state, i);
        const uint32_t prop_col = state->out_col + 1 + i;
        uint64_t *cells = exec_col_fixed(out, prop_col);
        uint64_t *valid = exec_col_valid(out, prop_col);
        for (uint32_t k = 0; k < n; k++) {
            const struct fmt_value_ref *val = prop_here(prop, ids[k]);
            if (val == nullptr) CN_TRY(prop_seek(ctx, state, i, ids[k], &val));
            if (val == nullptr) continue;
            uint64_t bits = 0;
            if (!fixed_bits(val, prop->fixed, &bits)) {
                prop->fixed = 0;
                n = k;
                *end = true;
                break;
            }
            cells[base + k] = bits;
            bit_set(valid, base + k);
            prop->at++;
        }
    }
    // The cursors walked before the value that did not fit stand past the rows left out: they open again at the next
    // node asked for.
    for (uint32_t i = 0; *end && i < state->n_props_read; i++) prop_close(prop_of(state, i));
    out->rows = (uint16_t)(base + n);
    *at += n;
    return CN_OK;
}

/* One node's cells in the open row: the node, then each property's value, a FIXED8 one written in its vector. */
static cn_status row_cells(struct exec_ctx *ctx, struct scan_state *state, struct exec_batch *out, uint64_t node,
                           bool *end)
{
    const val_ref id = exec_element(FMT_TAG_NODE, (const uint64_t[]){state->graph, node}, 2);
    CN_TRY(exec_batch_cell_set(ctx, out, state->out_col, &id));
    for (uint32_t i = 0; i < state->n_props_read; i++) {
        struct scan_prop *prop = prop_of(state, i);
        const struct fmt_value_ref *val = nullptr;
        CN_TRY(prop_seek(ctx, state, i, node, &val));
        if (val == nullptr) continue;
        const uint32_t col = state->out_col + 1 + i;
        uint64_t bits = 0;
        if (prop->fixed == 0) {
            val_ref value;
            CN_TRY(prop_cell(ctx, state, i, val, &value));
            CN_TRY(exec_batch_cell_set(ctx, out, col, &value));
        } else if (!fixed_bits(val, prop->fixed, &bits)) {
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

/* The row fill, for a batch with a cell column: row by row through the row API, the predicate tested on each open row
 * as the row interpreter tests it. end: as for columns_bulk, with the row not placed. */
static cn_status columns_rows(struct exec_ctx *ctx, struct scan_state *state, struct exec_batch *out,
                              const struct fmt_block *block, uint32_t *at, bool *end)
{
    const uint32_t col = state->tag == FMT_KS_NODE ? 0 : 1;
    while (*at < block->n_rows && !*end && out->rows < out->capacity) {
        // Reject string mismatches before constructing the row. Other types still use the expression evaluator.
        const struct scan_area *area = area_of(state);
        if (area->date_prop != UINT32_MAX) {
            const uint64_t node = block->columns[col][*at];
            struct scan_prop *prop = prop_of(state, area->date_prop);
            const struct fmt_value_ref *val = prop_here(prop, node);
            if (val == nullptr) CN_TRY(prop_seek(ctx, state, area->date_prop, node, &val));
            if (val == nullptr) {
                (*at)++;
                continue;
            }
            if (val->tag == FMT_TAG_DATE && val->body.len == 8) {
                int64_t day;
                memcpy(&day, val->body.ptr, sizeof day);
                if (day < area->first_day || day > area->last_day) {
                    prop->at++;
                    (*at)++;
                    continue;
                }
            }
        }
        if (area->equal_prop != UINT32_MAX) {
            const uint64_t node = block->columns[col][*at];
            struct scan_prop *prop = prop_of(state, area->equal_prop);
            const struct fmt_value_ref *val = prop_here(prop, node);
            if (val == nullptr) CN_TRY(prop_seek(ctx, state, area->equal_prop, node, &val));
            if (val == nullptr) {
                (*at)++;
                continue;
            }
            if (val->tag == FMT_TAG_STRING) {
                // A short string's canonical length takes one byte.
                static_assert(sizeof area->equal < 128);
                if (val->body.len != area->equal_len + 1 || val->body.ptr[0] != area->equal_len ||
                    memcmp(val->body.ptr + 1, area->equal, area->equal_len) != 0) {
                    prop->at++;
                    (*at)++;
                    continue;
                }
            }
        }
        CN_TRY(exec_batch_row_begin(out));
        bool keep = true;
        cn_status status = row_cells(ctx, state, out, block->columns[col][*at], end);
        if (status == CN_OK && !*end && state->has_pred && !exec_batch_row_overflow(out)) {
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

/* One range's element blocks, filled into batches. Each batch is handed on when full or when a value does not fit;
 * the element iterator and the cursors are closed by the caller. */
static cn_status columns_run(exec_op *oper, struct scan_state *state)
{
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct scan_area *area = area_of(state);
    struct exec_batch *out = exec_out(oper);
    const uint32_t col = state->tag == FMT_KS_NODE ? 0 : 1;
    cn_slice from =
        state->resume_len != 0 ? (cn_slice){area->resume, state->resume_len} : (cn_slice){area->low, state->low_len};
    CN_TRY(store_iter_open(&area->iter, ctx->txn, &ctx->run, state->tag, state->graph, 0, from,
                           (cn_slice){area->high, state->high_len}, nullptr));
    state->iter_open = 1;
    const struct fmt_block *block = &area->block;
    bool have_block = false;
    for (;;) {
        if (have_block) columns_resume(state, block, block->n_rows);
        cn_status status = store_iter_next_block(&area->iter, &area->block);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        have_block = true;
        if (block->key_cols != col + 1 || block->has_value) return CN_ERR_CORRUPT_PAGE;
        for (uint32_t at = 0; at < block->n_rows;) {
            bool end = false;
            status = out->rows == 0 ? columns_layout(oper, state, block->columns[col][at]) : CN_OK;
            if (status == CN_OK && state->row_mode)
                status = columns_rows(ctx, state, out, block, &at, &end);
            else if (status == CN_OK)
                status = columns_bulk(ctx, state, out, block, &at, &end);
            if (status == CN_OK && (end || out->rows == out->capacity)) {
                status = columns_select(oper, state);
                if (status == CN_OK && out->rows > 0) {
                    columns_resume(state, block, at);
                    return exec_emit(oper);
                }
            }
            if (status != CN_OK) {
                columns_resume(state, block, at);
                return status;
            }
        }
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
        iter_end(state);
        CN_TRY(status);
        range_done(state);
    }
    state->range = 0;
    state->next_src = 0;
    return columns_select(oper, state);
}

/* Without a child the ranges run once, from finish. */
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
    iter_end(state);
    exec_op_slab_put(oper, state->slab);
    state->slab = (mem_slab){0};
    for (uint32_t i = 0; i < state->n_props_read; i++)
        exec_op_slab_put(oper, ((struct scan_props *)state->prop_slab.ptr)->slab[i]);
    state->n_props_read = 0;
    if (state->prop_slab.ptr != nullptr) exec_op_slab_put(oper, state->prop_slab);
    state->prop_slab = (mem_slab){0};
}

const exec_vtab exec_scan_vtab = {scan_open,    scan_push,      scan_finish, exec_no_park,
                                  exec_no_park, exec_no_shrink, scan_close};
const exec_vtab exec_seek_vtab = {seek_open,    scan_push,      scan_finish, exec_no_park,
                                  exec_no_park, exec_no_shrink, scan_close};
