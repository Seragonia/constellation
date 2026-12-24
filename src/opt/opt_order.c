/* Join and expansion order inside read segments. It is greedy: it begins with the cheapest start and takes one
 * connected step at a time, with every choice made through opt_pick. A segment is rebuilt as a new subtree in its own
 * column order, and a Project on top gives back the logical column order, so nothing above it changes. The state is in
 * arena records named from state->seg, so the ordering can stop after any candidate and resume from references. */
#include "opt_internal.h"

#include <string.h>

enum : uint32_t { LANG_OPENCYPHER = 1 }; // CN_LANG_OPENCYPHER

/* A column of the segment's output, by its position there. */
enum : uint8_t { OPT_VAR_OTHER, OPT_VAR_NODE, OPT_VAR_REL, OPT_VAR_PATH };
enum : uint8_t { OPT_EARLY, OPT_EDGES, OPT_CONDS, OPT_UNIQS, OPT_LINKS };
struct opt_var {
    uint8_t kind;
    bool bound;
    uint8_t pad[6];
    uint64_t new_col;
    uint64_t input;            /* the input binding it, plus one; 0 for none */
    uint64_t edge;             /* the edge that binds it as its relationship, plus one; 0 for none */
    uint64_t label_cond;       /* the HAS_LABELS condition a Scan of it would decide, plus one */
    plan_ref labels;           /* the label expression a Scan of it uses */
    plan_ref id_key;           /* the value of a condition id(var) = value: a start reads that one node */
    plan_ref scan;             /* the Scan that bound it in the logical order, for its effects and graph */
    plan_ref links[OPT_LINKS]; /* indices in force order */
};

enum : uint8_t { OPT_EDGE_EXPAND = 1, OPT_EDGE_PATH };
struct opt_edge {
    uint8_t kind;
    uint8_t direction;
    bool applied;
    bool into;        /* both ends bound in the logical order */
    bool loops_twice; /* PLAN_PARAM_LOOP_TWICE of an Expand: a BOTH walk counts a self-loop from both ends */
    uint8_t pad[3];
    uint64_t from, to, rel, path, off;
    uint64_t graph;
    plan_ref types;
    plan_ref node;
    plan_ref reads; /* the input positions a path's predicates read */
};

struct opt_cond {
    plan_ref expr; /* in segment positions */
    plan_ref node; /* where its reads come from */
    plan_ref cols;
    uint64_t pending; /* columns not bound yet */
    bool applied;
    bool eq;       /* an equality of two sides, usable as a join key */
    bool key;      /* a logical Join's key: key equality is what it means */
    bool recheck;  /* tested again, after a Join's key or a hint: it removes no row the estimate counts */
    bool may_fail; /* on some value of a row: a hint while rows may still be removed, the test itself at the end */
    uint8_t pad[3];
};

struct opt_uniq {
    plan_ref cols;
    plan_ref node;
    uint64_t pending;
    uint32_t scope;
    bool applied;
    uint8_t pad[3];
};

struct opt_input {
    plan_ref node;
    uint64_t off, width;
    struct plan_card card;
    bool used;
    uint8_t pad[7];
};

enum : uint8_t {
    OPT_CAND_SCAN = 1,
    OPT_CAND_INPUT,
    OPT_CAND_EXPAND,
    OPT_CAND_MULTIWAY,
    OPT_CAND_PATH,
    OPT_CAND_JOIN_SCAN,
    OPT_CAND_JOIN_INPUT,
    OPT_CAND_SEEK,
    OPT_CAND_REL
};
struct opt_step_cand {
    struct opt_cand cand;
    struct plan_card card;
    uint64_t subject; /* var, input or edge */
    uint64_t from;    /* the bound var an expansion starts from */
    uint8_t kind;
    uint8_t pad[7];
};

enum : uint8_t {
    OPT_SEG_VARS,
    OPT_SEG_COLLECT,
    OPT_SEG_CAND,
    OPT_SEG_PICK_MIN,
    OPT_SEG_PICK_SAFE,
    OPT_SEG_FORCE,
    OPT_SEG_EMIT
};
struct opt_seg {
    uint64_t index; /* entry of the segment root */
    plan_ref root;
    uint64_t width;
    plan_ref root_columns;
    bool with_columns;
    uint8_t phase;
    uint8_t sub;
    bool started;
    bool cand_cross; /* this step offers cross products: nothing connected is left */
    uint8_t pad[3];
    plan_ref vars, edges, conds, uniqs, inputs, queue, cands, force, free_conds, late;
    plan_ref frontier, next_frontier; /* the edges a bound var touches that may still be a step; the next step's */
    uint64_t n_queue, cursor, sub_cursor, n_cands, n_force, left, n_scans, n_frontier, n_next_frontier;
    struct opt_pick_run pick;
    plan_ref top;
    struct plan_card top_card;
    uint64_t top_width;
    plan_ref top_columns;
};

struct opt_item {
    uint64_t entry;
    uint64_t off;
};

static cn_status opt_get(struct opt_state *state, plan_ref list, uint64_t index, void *out, uint32_t size,
                         plan_ref *ref)
{
    CN_TRY(plan_list_get(state->arena, list, index, ref));
    return plan_arena_read(state->arena, *ref, out, size);
}

static cn_status opt_put(struct opt_state *state, plan_ref *list, const void *src, uint32_t size)
{
    plan_ref ref = 0;
    CN_TRY(plan_arena_new(state->arena, src, size, &ref));
    return plan_list_append(state->arena, list, ref);
}

static cn_status opt_var_get(struct opt_state *state, const struct opt_seg *seg, uint64_t pos, struct opt_var *out,
                             plan_ref *ref)
{
    return opt_get(state, seg->vars, pos, out, sizeof *out, ref);
}

static bool opt_segment_op(const struct plan_node *node, const struct plan_join *join)
{
    switch (node->op) {
    case PLAN_OP_SCAN:
    case PLAN_OP_FILTER:
    case PLAN_OP_UNIQUE_RELS:
    case PLAN_OP_PATH_SEARCH:
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO: return true;
    case PLAN_OP_JOIN:
        return (node->join_kind == PLAN_JOIN_INNER || node->join_kind == PLAN_JOIN_CROSS) && join != nullptr &&
               join->missing_rule <= PLAN_NULL_NEVER_EQUAL;
    default: return false;
    }
}

/* Whether the node joins the segment of its parent: this depends on its kind and on the parameters that keep it a plain
 * read. */
static cn_status opt_member(struct opt_state *state, const struct plan_node *node, bool *member)
{
    *member = false;
    if (opt_writes(node)) return CN_OK;
    switch (node->op) {
    case PLAN_OP_SCAN: {
        struct plan_scan params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        // A Scan with a child pairs every input row with every node: a cross product the ordering may key.
        *member = node->child_count <= 1 && params.element == PLAN_ELEMENT_NODE && params.dataset == 0;
        return CN_OK;
    }
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO: { // the build has made an Expand to a bound node an ExpandInto already
        struct plan_expand params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        *member = node->child_count == 1 && !(params.flags & PLAN_PARAM_OPTIONAL) && params.to_col != PLAN_COL_NONE;
        return CN_OK;
    }
    case PLAN_OP_JOIN: {
        struct plan_join params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        *member = opt_segment_op(node, &params) && node->child_count == 2;
        return CN_OK;
    }
    case PLAN_OP_PATH_SEARCH: {
        struct plan_path_search params;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        *member = node->child_count == 1 && params.graph_expr == 0 && params.dataset == 0;
        return CN_OK;
    }
    case PLAN_OP_FILTER: { // one that draws a value draws it once for each row it was written over
        struct plan_filter params;
        plan_ref cols = 0;
        uint8_t flags = 0;
        CN_TRY(plan_arena_read(state->arena, node->params, &params, sizeof params));
        if (params.predicate != 0) CN_TRY(opt_expr_scan(state, params.predicate, &cols, &flags));
        *member = node->child_count == 1 && !(flags & OPT_EXPR_VOLATILE);
        return CN_OK;
    }
    case PLAN_OP_UNIQUE_RELS: *member = node->child_count == 1; return CN_OK;
    default: return CN_OK;
    }
}

/* Adds index to one of the work lists of the variable. */
static cn_status opt_var_link(struct opt_state *state, const struct opt_seg *seg, uint64_t pos, uint8_t which,
                              uint64_t index)
{
    struct opt_var var;
    plan_ref ref = 0;
    CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
    CN_TRY(plan_list_append(state->arena, &var.links[which], index));
    return plan_arena_write(state->arena, ref, &var, sizeof var);
}

static cn_status opt_var_kind(struct opt_state *state, struct opt_seg *seg, uint64_t pos, uint8_t kind)
{
    if (pos >= seg->width) return CN_OK;
    struct opt_var var;
    plan_ref ref = 0;
    CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
    // Every node that the segment itself binds is one more step left to take.
    if (kind == OPT_VAR_NODE && var.kind != OPT_VAR_NODE && var.input == 0) seg->left++;
    var.kind = kind;
    return plan_arena_write(state->arena, ref, &var, sizeof var);
}

static cn_status opt_shift(void *ctx, uint64_t col, uint64_t *out)
{
    *out = col + *(const uint64_t *)ctx;
    return CN_OK;
}

static cn_status opt_cols_valid(struct opt_state *state, const struct opt_seg *seg, plan_ref cols, bool *valid)
{
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, cols, &n));
    *valid = true;
    for (uint64_t index = 0; index < n && *valid; index++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, cols, index, &col));
        *valid = col < seg->width;
    }
    return CN_OK;
}

/* Whether a condition that can fail does so for some rows only: an operand that reads no column fails for all or none,
 * wherever it runs. */
static cn_status opt_row_fails(struct opt_state *state, const struct plan_expr *top, bool *fails)
{
    *fails = top->kind != PLAN_EXPR_COMPARE && top->kind != PLAN_EXPR_IN;
    for (uint32_t child = 0; child < top->child_count && !*fails; child++) {
        plan_ref side = 0, cols = 0;
        uint8_t flags = 0;
        CN_TRY(plan_list_get(state->arena, top->children, child, &side));
        CN_TRY(opt_expr_scan(state, side, &cols, &flags));
        if (top->kind == PLAN_EXPR_IN && child == 1) CN_TRY(opt_type_flags(state, side, 1u << FMT_TAG_LIST, &flags));
        *fails = (flags & OPT_EXPR_MAY_FAIL) && cols != 0;
    }
    return CN_OK;
}

/* A condition over segment positions, with its columns. HAS_LABELS(column, labels) is noted on the var that it could
 * start. */
static cn_status opt_cond_add(struct opt_state *state, struct opt_seg *seg, plan_ref expr, plan_ref node, bool key)
{
    struct opt_cond cond = {.expr = expr, .node = node, .key = key};
    uint8_t flags = 0;
    CN_TRY(opt_cond_scan(state, expr, &cond.cols, &flags));
    bool valid = false;
    CN_TRY(opt_cols_valid(state, seg, cond.cols, &valid));
    CN_ASSERT(valid);
    CN_TRY(plan_list_count(state->arena, cond.cols, &cond.pending));
    struct plan_expr top;
    CN_TRY(plan_arena_read(state->arena, expr, &top, sizeof top));
    cond.eq = top.kind == PLAN_EXPR_COMPARE && top.op == PLAN_CMP_EQ && top.child_count == 2 && cond.pending >= 2;
    uint64_t id_col = 0, index = 0;
    plan_ref id_value = 0;
    bool by_id = false;
    if (cond.pending == 1 && state->cmp_mode <= VAL_CMP_GREMLIN)
        CN_TRY(opt_id_eq(state, expr, &id_col, &id_value, nullptr, &by_id));
    if (!key && !by_id && (flags & OPT_EXPR_MAY_FAIL)) CN_TRY(opt_row_fails(state, &top, &cond.may_fail));
    CN_TRY(plan_list_count(state->arena, seg->conds, &index));
    if (cond.may_fail) CN_TRY(plan_list_append(state->arena, &seg->late, index));
    CN_TRY(opt_put(state, &seg->conds, &cond, sizeof cond));
    if (cond.pending == 0) return plan_list_append(state->arena, &seg->free_conds, index);
    for (uint64_t at = 0; at < cond.pending; at++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, cond.cols, at, &col));
        uint8_t which = cond.pending == 1 && flags == 0 ? OPT_EARLY : OPT_CONDS;
        CN_TRY(opt_var_link(state, seg, col, which, index));
    }
    if (by_id) {
        struct opt_var keyed;
        plan_ref var_ref = 0;
        CN_TRY(opt_var_get(state, seg, id_col, &keyed, &var_ref));
        keyed.id_key = id_value;
        return plan_arena_write(state->arena, var_ref, &keyed, sizeof keyed);
    }
    if (top.kind != PLAN_EXPR_HAS_LABELS || top.child_count != 2 || cond.pending != 1) return CN_OK;
    plan_ref operand_ref = 0, labels = 0;
    struct plan_expr operand;
    CN_TRY(plan_list_get(state->arena, top.children, 0, &operand_ref));
    CN_TRY(plan_list_get(state->arena, top.children, 1, &labels));
    CN_TRY(plan_arena_read(state->arena, operand_ref, &operand, sizeof operand));
    if (operand.kind != PLAN_EXPR_COLUMN) return CN_OK;
    struct opt_var var;
    plan_ref ref = 0;
    CN_TRY(opt_var_get(state, seg, operand.arg, &var, &ref));
    if (var.labels != 0) return CN_OK;
    var.labels = labels;
    var.label_cond = index + 1;
    return plan_arena_write(state->arena, ref, &var, sizeof var);
}

/* Whether two lists of columns, each named once, are the same set. */
static cn_status opt_same_cols(struct opt_state *state, plan_ref left, plan_ref right, bool *same)
{
    uint64_t n = 0, n_right = 0;
    CN_TRY(plan_list_count(state->arena, left, &n));
    CN_TRY(plan_list_count(state->arena, right, &n_right));
    *same = n == n_right;
    for (uint64_t at = 0; at < n && *same; at++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, left, at, &col));
        *same = false;
        for (uint64_t to = 0; to < n && !*same; to++) {
            plan_ref other = 0;
            CN_TRY(plan_list_get(state->arena, right, to, &other));
            *same = other == col;
        }
    }
    return CN_OK;
}

/* Conjuncts of pred are separate conditions and shifted by off into the segment positions; those nested below the
 * first AND stay one condition while they read the same columns, so a long predicate is not a long chain of Filters; a
 * label test stands alone, since a start can take it, and so does a condition that can fail, which is tested last. */
static cn_status opt_conds_add(struct opt_state *state, struct opt_seg *seg, plan_ref pred, uint64_t off, plan_ref node)
{
    if (pred == 0) return CN_OK;
    struct opt_col_map map = {opt_shift, &off, nullptr};
    struct plan_expr top;
    CN_TRY(plan_arena_read(state->arena, pred, &top, sizeof top));
    uint32_t n = top.kind == PLAN_EXPR_AND ? top.child_count : 1;
    for (uint32_t index = 0; index < n; index++) {
        plan_ref item = pred, leaves = 0, run = 0, run_cols = 0;
        uint64_t n_leaves = 0;
        bool run_alone = false;
        if (top.kind == PLAN_EXPR_AND) CN_TRY(plan_list_get(state->arena, top.children, index, &item));
        CN_TRY(opt_conjuncts(state, item, &leaves));
        CN_TRY(plan_list_count(state->arena, leaves, &n_leaves));
        for (uint64_t at = 0; at <= n_leaves; at++) {
            plan_ref leaf = 0, cols = 0, copy = 0;
            uint8_t flags = 0;
            bool same = false, alone = false;
            if (at < n_leaves) {
                struct plan_expr expr;
                CN_TRY(plan_list_get(state->arena, leaves, at, &leaf));
                CN_TRY(plan_arena_read(state->arena, leaf, &expr, sizeof expr));
                CN_TRY(opt_cond_scan(state, leaf, &cols, &flags));
                alone = expr.kind == PLAN_EXPR_HAS_LABELS || (flags & OPT_EXPR_MAY_FAIL);
                if (run != 0 && !alone && !run_alone) CN_TRY(opt_same_cols(state, cols, run_cols, &same));
            }
            if (same) {
                const plan_ref both[2] = {run, leaf};
                CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_AND, 0, 0, both, 2, &run));
                continue;
            }
            if (run != 0) {
                CN_TRY(opt_expr_copy(state->arena, run, &map, &copy));
                CN_TRY(opt_cond_add(state, seg, copy, node, false));
            }
            run = leaf;
            run_cols = cols;
            run_alone = alone;
        }
    }
    return CN_OK;
}

static uint64_t opt_pos(uint32_t col, uint64_t off)
{
    return col == PLAN_COL_NONE ? UINT64_MAX : col + off;
}

static cn_status opt_edge_add(struct opt_state *state, struct opt_seg *seg, const struct opt_edge *edge)
{
    uint64_t index = 0;
    CN_TRY(plan_list_count(state->arena, seg->edges, &index));
    CN_TRY(opt_put(state, &seg->edges, edge, sizeof *edge));
    seg->left++;
    CN_TRY(opt_var_link(state, seg, edge->from, OPT_EDGES, index));
    if (edge->to != UINT64_MAX) CN_TRY(opt_var_link(state, seg, edge->to, OPT_EDGES, index));
    if (edge->rel < seg->width) {
        struct opt_var var;
        plan_ref ref = 0;
        CN_TRY(opt_var_kind(state, seg, edge->rel, OPT_VAR_REL));
        CN_TRY(opt_var_get(state, seg, edge->rel, &var, &ref));
        var.edge = index + 1;
        CN_TRY(plan_arena_write(state->arena, ref, &var, sizeof var));
    }
    if (edge->path != UINT64_MAX) CN_TRY(opt_var_kind(state, seg, edge->path, OPT_VAR_PATH));
    return edge->into ? CN_OK : opt_var_kind(state, seg, edge->to, OPT_VAR_NODE);
}

static cn_status opt_queue_add(struct opt_state *state, struct opt_seg *seg, uint64_t entry, uint64_t off)
{
    const struct opt_item item = {entry, off};
    CN_TRY(opt_put(state, &seg->queue, &item, sizeof item));
    seg->n_queue++;
    return CN_OK;
}

static cn_status opt_input_add(struct opt_state *state, struct opt_seg *seg, const struct opt_rec *rec, uint64_t off)
{
    const struct opt_input input = {.node = rec->node, .off = off, .width = rec->width, .card = rec->card};
    uint64_t index = 0;
    CN_TRY(plan_list_count(state->arena, seg->inputs, &index));
    CN_TRY(opt_put(state, &seg->inputs, &input, sizeof input));
    seg->left++;
    for (uint64_t pos = off; pos < off + rec->width && pos < seg->width; pos++) {
        struct opt_var var;
        plan_ref ref = 0;
        CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
        var.input = index + 1;
        CN_TRY(plan_arena_write(state->arena, ref, &var, sizeof var));
    }
    return CN_OK;
}

/* The input positions that the row predicates and the path predicate of a path read. They must be bound before the path
 * runs. */
static cn_status opt_path_reads(struct opt_state *state, const struct plan_path_search *params, uint64_t width,
                                uint64_t off, plan_ref *out)
{
    plan_ref cols = 0;
    uint8_t flags = 0;
    uint64_t n = 0;
    if (params->predicate != 0) CN_TRY(opt_expr_scan(state, params->predicate, &cols, &flags));
    CN_TRY(plan_list_count(state->arena, params->transitions, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref ref = 0;
        struct plan_path_transition move;
        CN_TRY(plan_list_get(state->arena, params->transitions, at, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &move, sizeof move));
        if (move.row_predicate != 0) CN_TRY(opt_expr_scan(state, move.row_predicate, &cols, &flags));
    }
    CN_TRY(plan_list_count(state->arena, cols, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref col = 0;
        CN_TRY(plan_list_get(state->arena, cols, at, &col));
        if (col < width) CN_TRY(plan_list_append(state->arena, out, col + off));
    }
    return CN_OK;
}

/* Whether every input position that the path reads is bound. */
static cn_status opt_path_ready(struct opt_state *state, const struct opt_seg *seg, const struct opt_edge *edge,
                                bool *ready)
{
    uint64_t n = 0;
    *ready = true;
    CN_TRY(plan_list_count(state->arena, edge->reads, &n));
    for (uint64_t at = 0; at < n && *ready; at++) {
        plan_ref pos = 0, ref = 0;
        struct opt_var var;
        CN_TRY(plan_list_get(state->arena, edge->reads, at, &pos));
        CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
        *ready = var.bound;
    }
    return CN_OK;
}

/* One operator of the segment, at offset off of the segment's columns. */
static cn_status opt_collect(struct opt_state *state, struct opt_seg *seg, const struct opt_item *item)
{
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    CN_TRY(opt_rec_get(state, item->entry, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    bool member = false;
    CN_TRY(opt_member(state, &node, &member));
    if (!member && item->entry != seg->index) return opt_input_add(state, seg, &rec, item->off);
    uint64_t off = item->off;
    switch (node.op) {
    case PLAN_OP_SCAN: {
        struct plan_scan params;
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        struct opt_var var;
        plan_ref ref = 0;
        uint64_t pos = opt_pos(params.out_col, off);
        CN_TRY(opt_var_kind(state, seg, pos, OPT_VAR_NODE));
        CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
        // A HAS_LABELS condition that has already been seen in this Scan and that set the labels: Scan's own if any,
        // which wins and makes it a Filter. The Scan's labels are a condition too, so a var reached by an expansion
        // instead of its Scan still tests them.
        if (params.labels != 0) {
            var.labels = 0;
            var.label_cond = 0;
        }
        var.scan = rec.node;
        CN_TRY(plan_arena_write(state->arena, ref, &var, sizeof var));
        seg->n_scans++;
        if (params.labels != 0) {
            plan_ref sides[2] = {0, params.labels}, test = 0;
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, pos, nullptr, 0, &sides[0]));
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_HAS_LABELS, 0, 0, sides, 2, &test));
            CN_TRY(opt_cond_add(state, seg, test, rec.node, false));
        }
        CN_TRY(opt_conds_add(state, seg, params.predicate, off, rec.node));
        return rec.child_count == 0 ? CN_OK : opt_queue_add(state, seg, rec.first_child, off);
    }
    case PLAN_OP_EXPAND:
    case PLAN_OP_EXPAND_INTO: {
        struct plan_expand params;
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        const struct opt_edge edge = {.kind = OPT_EDGE_EXPAND,
                                      .direction = params.direction,
                                      .into = (params.flags & PLAN_PARAM_TO_BOUND) != 0,
                                      .loops_twice = (params.flags & PLAN_PARAM_LOOP_TWICE) != 0,
                                      .from = opt_pos(params.from_col, off),
                                      .to = opt_pos(params.to_col, off),
                                      .rel = opt_pos(params.rel_col, off),
                                      .path = UINT64_MAX,
                                      .off = off,
                                      .graph = params.graph,
                                      .types = params.types,
                                      .node = rec.node};
        CN_TRY(opt_edge_add(state, seg, &edge));
        return opt_queue_add(state, seg, rec.first_child, off);
    }
    case PLAN_OP_PATH_SEARCH: {
        struct plan_path_search params;
        plan_ref child_ref = 0;
        struct opt_rec child;
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        CN_TRY(opt_rec_get(state, rec.first_child, &child_ref, &child));
        struct opt_edge edge = {.kind = OPT_EDGE_PATH,
                                .into = params.to_col != PLAN_COL_NONE && params.to_col < child.width,
                                .from = opt_pos(params.from_col, off),
                                .to = opt_pos(params.to_col, off),
                                .rel = UINT64_MAX,
                                .path = opt_pos(params.path_col, off),
                                .off = off,
                                .graph = params.graph,
                                .node = rec.node};
        CN_TRY(opt_path_reads(state, &params, child.width, off, &edge.reads));
        CN_TRY(opt_edge_add(state, seg, &edge));
        uint64_t n = 0;
        CN_TRY(plan_list_count(state->arena, params.bindings, &n));
        for (uint64_t at = 0; at < n; at++) {
            plan_ref entry = 0;
            CN_TRY(plan_list_get(state->arena, params.bindings, at, &entry));
            CN_TRY(opt_var_kind(state, seg, (uint32_t)entry + off, OPT_VAR_PATH));
        }
        return opt_queue_add(state, seg, rec.first_child, off);
    }
    case PLAN_OP_FILTER: {
        struct plan_filter params;
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        CN_TRY(opt_conds_add(state, seg, params.predicate, off, rec.node));
        return opt_queue_add(state, seg, rec.first_child, off);
    }
    case PLAN_OP_UNIQUE_RELS: {
        struct plan_unique_rels params;
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        struct opt_uniq uniq = {.node = rec.node, .scope = params.scope};
        uint64_t n = 0, index = 0;
        CN_TRY(plan_list_count(state->arena, params.columns, &n));
        CN_TRY(plan_list_count(state->arena, seg->uniqs, &index));
        for (uint64_t at = 0; at < n; at++) {
            plan_ref col = 0;
            CN_TRY(plan_list_get(state->arena, params.columns, at, &col));
            CN_TRY(plan_list_append(state->arena, &uniq.cols, col + off));
            CN_TRY(opt_var_link(state, seg, col + off, OPT_UNIQS, index));
        }
        uniq.pending = n;
        CN_TRY(opt_put(state, &seg->uniqs, &uniq, sizeof uniq));
        return opt_queue_add(state, seg, rec.first_child, off);
    }
    default: { // an inner or cross Join: its keys, both over the pair row, become equality conditions
        struct plan_join params;
        plan_ref left_ref = 0;
        struct opt_rec left;
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        CN_TRY(opt_rec_get(state, rec.first_child, &left_ref, &left));
        uint64_t right_off = off + left.width, n = 0;
        CN_TRY(plan_list_count(state->arena, params.left_keys, &n));
        struct opt_col_map pair_map = {opt_shift, &off, nullptr};
        for (uint64_t at = 0; at < n; at++) {
            plan_ref keys[2] = {0}, equal = 0;
            CN_TRY(plan_list_get(state->arena, params.left_keys, at, &keys[0]));
            CN_TRY(plan_list_get(state->arena, params.right_keys, at, &keys[1]));
            CN_TRY(opt_expr_copy(state->arena, keys[0], &pair_map, &keys[0]));
            CN_TRY(opt_expr_copy(state->arena, keys[1], &pair_map, &keys[1]));
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, 0, keys, 2, &equal));
            CN_TRY(opt_cond_add(state, seg, equal, rec.node, true));
        }
        CN_TRY(opt_conds_add(state, seg, params.predicate, off, rec.node));
        CN_TRY(opt_queue_add(state, seg, rec.first_child, off));
        return opt_queue_add(state, seg, rec.first_child + 1, right_off);
    }
    }
}

/* The physical record and output columns of a node that the ordering made. */
static cn_status opt_seg_node(struct opt_state *state, const struct opt_seg *seg, uint16_t kind, plan_ref params,
                              plan_ref child, const struct opt_est *est, plan_ref *out)
{
    CN_TRY(plan_node_new(state->arena, kind, out));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, *out, &pinned));
    pinned->params = params;
    plan_node_unpin(state->arena, *out);
    if (child != 0) CN_TRY(plan_node_child_add(state->arena, *out, child));
    return opt_physical_set(state, *out, est, seg->top_width);
}

static cn_status opt_effects_from(struct opt_state *state, plan_ref src, plan_ref node)
{
    if (src == 0) return CN_OK;
    struct plan_node from;
    CN_TRY(opt_node_read(state->arena, src, &from));
    return opt_effects_copy(state->arena, &from, node);
}

/* The output columns of the new node: those of the previous top, then the plan_column of each var it binds. */
static cn_status opt_columns_extend(struct opt_state *state, const struct opt_seg *seg, plan_ref base,
                                    const uint64_t *pos, uint32_t n, plan_ref *out)
{
    *out = 0;
    if (!seg->with_columns) return CN_OK;
    uint64_t count = 0;
    CN_TRY(plan_list_count(state->arena, base, &count));
    CN_TRY(plan_list_copy(state->arena, base, count, out));
    for (uint32_t index = 0; index < n; index++) {
        plan_ref col = 0;
        if (pos[index] == UINT64_MAX) continue;
        CN_TRY(plan_list_get(state->arena, seg->root_columns, pos[index], &col));
        CN_TRY(plan_list_append(state->arena, out, col));
    }
    return CN_OK;
}

static cn_status opt_columns_set(struct opt_state *state, plan_ref node, plan_ref columns)
{
    if (columns == 0) return CN_OK;
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, node, &pinned));
    pinned->columns = columns;
    plan_node_unpin(state->arena, node);
    return CN_OK;
}

/* Binds the vars at pos to the next new columns, in order, and queues them for the forced steps. */
static cn_status opt_bind(struct opt_state *state, struct opt_seg *seg, const uint64_t *pos, uint32_t n)
{
    for (uint32_t index = 0; index < n; index++) {
        if (pos[index] == UINT64_MAX) continue;
        struct opt_var var;
        plan_ref ref = 0;
        CN_TRY(opt_var_get(state, seg, pos[index], &var, &ref));
        CN_ASSERT(!var.bound);
        var.bound = true;
        var.new_col = seg->top_width++;
        if (var.kind == OPT_VAR_NODE && var.input == 0) seg->left--;
        CN_TRY(plan_arena_write(state->arena, ref, &var, sizeof var));
        CN_TRY(plan_list_append(state->arena, &seg->force, pos[index]));
        seg->n_force++;
        uint64_t n_edges = 0;
        CN_TRY(plan_list_count(state->arena, var.links[OPT_EDGES], &n_edges));
        for (uint64_t at = 0; at < n_edges; at++) {
            plan_ref edge = 0;
            CN_TRY(plan_list_get(state->arena, var.links[OPT_EDGES], at, &edge));
            CN_TRY(plan_list_append(state->arena, &seg->frontier, edge));
            seg->n_frontier++;
        }
    }
    return CN_OK;
}

/* Makes node the new top, with its card and its columns. */
static cn_status opt_top_set(struct opt_state *state, struct opt_seg *seg, plan_ref node, struct plan_card card,
                             const uint64_t *pos, uint32_t n)
{
    plan_ref columns = 0;
    CN_TRY(opt_columns_extend(state, seg, seg->top_columns, pos, n, &columns));
    CN_TRY(opt_columns_set(state, node, columns));
    seg->top = node;
    seg->top_card = card;
    seg->top_columns = columns;
    return opt_bind(state, seg, pos, n);
}

static cn_status opt_new_col(void *ctx, uint64_t col, uint64_t *out)
{
    void **args = (void **)ctx;
    struct opt_state *state = args[0];
    const struct opt_seg *seg = args[1];
    struct opt_var var;
    plan_ref ref = 0;
    CN_TRY(opt_var_get(state, seg, col, &var, &ref));
    CN_ASSERT(var.bound);
    *out = var.new_col;
    return CN_OK;
}

static cn_status opt_remap(struct opt_state *state, const struct opt_seg *seg, plan_ref expr, plan_ref *out)
{
    void *args[2] = {state, (void *)seg};
    struct opt_col_map map = {opt_new_col, (void *)args, nullptr};
    return opt_expr_copy(state->arena, expr, &map, out);
}

static uint64_t opt_ordinal(uint64_t element, uint8_t kind, uint64_t edge)
{
    return element << 32 | (uint64_t)kind << 24 | (edge & 0xffffff);
}

/* Whether a start on var is a Seek of the node that its id condition names. Labels that a Scan would have tested itself
 * keep the Scan, because no condition is left to test them. */
static bool opt_var_seeks(const struct opt_var *var)
{
    return var->id_key != 0 && (var->labels == 0 || var->label_cond != 0);
}

/* The index access of the conditions on var whose other columns are all bound, with inputs once per row of the top,
 * else of those that read no other column. */
static cn_status opt_conds_access(struct opt_state *state, const struct opt_seg *seg, uint64_t pos,
                                  const struct opt_var *var, const struct plan_scan *scan,
                                  const struct plan_card *inputs, struct opt_access *out, struct opt_cand *cost,
                                  bool *found)
{
    plan_ref items = 0;
    for (uint8_t which = OPT_EARLY; which <= OPT_CONDS; which++) {
        uint64_t n = 0;
        if (which == OPT_EDGES || (which == OPT_CONDS && inputs == nullptr)) continue;
        CN_TRY(plan_list_count(state->arena, var->links[which], &n));
        for (uint64_t at = 0; at < n; at++) {
            plan_ref index = 0, ref = 0;
            struct opt_cond cond;
            CN_TRY(plan_list_get(state->arena, var->links[which], at, &index));
            CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
            if (cond.pending == 1 && !cond.applied) CN_TRY(opt_conjuncts(state, cond.expr, &items));
        }
    }
    return opt_access_pick(state, scan, items, (uint32_t)pos, inputs, out, cost, found);
}

/* The index holds only nodes with its label, so it answers the label condition. */
static cn_status opt_var_access(struct opt_state *state, const struct opt_seg *seg, uint64_t pos,
                                const struct opt_var *var, const struct plan_card *inputs, struct opt_access *out,
                                struct opt_cand *cost, bool *found)
{
    const struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .labels = var->labels};
    *found = false;
    if (var->label_cond == 0 || state->indexes == 0) return CN_OK;
    return opt_conds_access(state, seg, pos, var, &scan, inputs, out, cost, found);
}

/* The index access of the relationship at pos, and the edge it binds with both ends: a directed one between two nodes
 * nothing has bound yet, so that each relationship found is one row. */
static cn_status opt_rel_access(struct opt_state *state, const struct opt_seg *seg, uint64_t pos,
                                const struct opt_var *var, struct opt_edge *edge, plan_ref *edge_ref,
                                struct opt_access *out, struct opt_cand *cost, bool *found)
{
    *found = false;
    if (state->indexes == 0 || state->funcs == nullptr || var->bound || var->input != 0 || var->edge == 0 ||
        (var->links[OPT_EARLY] == 0 && var->links[OPT_CONDS] == 0))
        return CN_OK;
    CN_TRY(opt_get(state, seg->edges, var->edge - 1, edge, sizeof *edge, edge_ref));
    if (edge->kind != OPT_EDGE_EXPAND || edge->applied || edge->direction == PLAN_DIR_BOTH || edge->from == edge->to)
        return CN_OK;
    for (uint32_t end = 0; end < 2; end++) {
        struct opt_var node;
        plan_ref ref = 0;
        CN_TRY(opt_var_get(state, seg, end == 0 ? edge->from : edge->to, &node, &ref));
        if (node.kind != OPT_VAR_NODE || node.bound || node.input != 0) return CN_OK;
    }
    const struct plan_scan scan = {.element = PLAN_ELEMENT_RELATIONSHIP, .labels = edge->types};
    return opt_conds_access(state, seg, pos, var, &scan, seg->started ? &seg->top_card : nullptr, out, cost, found);
}

/* What a start on var reads: the one node of an id, the nodes an index gives, or those a Scan of its labels does. */
struct opt_start {
    struct opt_est est;
    struct opt_access access;
    struct opt_cand cost; /* of the access */
    bool indexed;
};

static cn_status opt_var_start(struct opt_state *state, const struct opt_seg *seg, uint64_t pos,
                               const struct opt_var *var, struct opt_start *out)
{
    const struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .labels = var->labels};
    out->indexed = false;
    if (opt_var_seeks(var)) {
        out->est = (struct opt_est){.card = {1, 0, 1}, .stats = PLAN_STATS_EXACT}; // one point read: the cheapest start
        return CN_OK;
    }
    CN_TRY(opt_scan_est(state, &params, &out->est));
    CN_TRY(opt_var_access(state, seg, pos, var, nullptr, &out->access, &out->cost, &out->indexed));
    if (out->indexed)
        out->est = (struct opt_est){.card = opt_card3(out->access.matches, 0, out->access.most),
                                    .pages = opt_add(out->access.matches, 1),
                                    .stats = PLAN_STATS_EXACT | PLAN_STATS_DEFAULT};
    return CN_OK;
}

static cn_status opt_scan_cand(struct opt_state *state, const struct opt_seg *seg, uint64_t pos,
                               const struct opt_var *var, struct opt_step_cand *out)
{
    struct opt_start start;
    CN_TRY(opt_var_start(state, seg, pos, var, &start));
    const struct opt_est est = start.est;
    struct opt_work work = {.bytes_seq = opt_mul(est.pages, FMT_PAGE_SIZE),
                            .rows = est.card.est,
                            .t_row_us = state->costs->t_row_stream_us};
    struct opt_work upper = work;
    upper.rows = est.card.upper;
    upper.bytes_seq = opt_mul(opt_mul(est.pages, FMT_PAGE_SIZE), est.card.upper / opt_max(est.card.est, 1));
    *out = (struct opt_step_cand){
        .cand = {opt_cost(state->costs, &work), opt_cost(state->costs, &upper), opt_ordinal(pos, OPT_CAND_SCAN, 0)},
        .card = est.card,
        .subject = pos,
        .kind = OPT_CAND_SCAN};
    // One node by its id costs less than any scan, even a scan that the counts say is empty.
    if (opt_var_seeks(var)) out->cand = (struct opt_cand){0, 0, opt_ordinal(0, 0, pos)};
    if (start.indexed) {
        out->cand.cost = start.cost.cost;
        out->cand.upper = start.cost.upper;
    }
    return CN_OK;
}

static uint8_t opt_flip(uint8_t direction)
{
    return direction == PLAN_DIR_OUT ? PLAN_DIR_IN : direction == PLAN_DIR_IN ? PLAN_DIR_OUT : direction;
}

/* The expansion of edge from the bound end at: its parameters, with the new column numbers left at 0. */
static struct plan_expand opt_edge_params(const struct opt_edge *edge, uint64_t pos)
{
    return (struct plan_expand){.direction = pos == edge->from ? edge->direction : opt_flip(edge->direction),
                                .flags = edge->loops_twice ? PLAN_PARAM_LOOP_TWICE : 0,
                                .graph = edge->graph,
                                .types = edge->types};
}

static struct opt_work opt_lookup_work(const struct opt_state *state, double lookups, double rows)
{
    return (struct opt_work){
        .pages_random = lookups, .qd_eff = OPT_QD_BATCH, .rows = rows, .t_row_us = state->costs->t_row_stream_us};
}

/* Whether edge, taken from its bound end, may be one range of a MultiwayExpand: one type, one direction, fixed
 * length. */
static cn_status opt_edge_ranged(struct opt_state *state, const struct opt_edge *edge, bool *ranged)
{
    *ranged = false;
    if (edge->kind != OPT_EDGE_EXPAND || edge->direction == PLAN_DIR_BOTH || edge->types == 0) return CN_OK;
    struct plan_expr types;
    uint64_t id = PLAN_ID_ANY;
    CN_TRY(plan_arena_read(state->arena, edge->types, &types, sizeof types));
    if (types.kind == PLAN_EXPR_LABEL) CN_TRY(opt_id_of(state, &types, &id));
    *ranged = types.kind == PLAN_EXPR_LABEL && id != PLAN_ID_ANY;
    return CN_OK;
}

/* A range of a MultiwayExpand: the edge, its bound end and its mean degree. */
struct opt_range {
    uint64_t edge;
    uint64_t from;
    double degree;
};

enum : uint32_t { OPT_RANGES_SEEN = 64 };

/* The edges that bind var v from bound vars, smallest degree first (ties by edge ordinal). n counts them all, and
 * ranged says whether every one may be a range. Only the first OPT_RANGES_SEEN are kept, which is more than
 * MultiwayExpand takes. */
static cn_status opt_ranges(struct opt_state *state, const struct opt_seg *seg, uint64_t vix, struct opt_range *out,
                            uint32_t *n, bool *ranged)
{
    struct opt_var var;
    plan_ref ref = 0;
    uint64_t count = 0;
    *n = 0;
    *ranged = true;
    CN_TRY(opt_var_get(state, seg, vix, &var, &ref));
    CN_TRY(plan_list_count(state->arena, var.links[OPT_EDGES], &count));
    for (uint64_t at = 0; at < count; at++) {
        plan_ref index = 0;
        struct opt_edge edge;
        CN_TRY(plan_list_get(state->arena, var.links[OPT_EDGES], at, &index));
        CN_TRY(opt_get(state, seg->edges, index, &edge, sizeof edge, &ref));
        if (edge.applied || (edge.kind == OPT_EDGE_PATH && edge.from == vix)) continue;
        uint64_t other = edge.from == vix ? edge.to : edge.from;
        struct opt_var end;
        CN_TRY(opt_var_get(state, seg, other, &end, &ref));
        if (!end.bound) continue;
        bool one = false;
        CN_TRY(opt_edge_ranged(state, &edge, &one));
        *ranged = *ranged && one;
        struct plan_card typed = {(double)state->rels_all, 0, (double)state->rels_all};
        if (edge.types != 0) CN_TRY(opt_label_card(state, edge.types, STAT_RELS, (double)state->rels_all, &typed));
        struct opt_range range = {index, other, opt_mean_degree(state, &typed, edge.direction)};
        // Insertion in the order of (degree, edge); a list this short needs nothing better.
        uint32_t at_pos = *n < OPT_RANGES_SEEN ? *n : OPT_RANGES_SEEN;
        while (at_pos > 0 && (out[at_pos - 1].degree > range.degree ||
                              (out[at_pos - 1].degree == range.degree && out[at_pos - 1].edge > range.edge))) {
            if (at_pos < OPT_RANGES_SEEN) out[at_pos] = out[at_pos - 1];
            at_pos--;
        }
        if (at_pos < OPT_RANGES_SEEN) out[at_pos] = range;
        (*n)++;
    }
    return CN_OK;
}

static cn_status opt_cand_add(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    CN_TRY(opt_put(state, &seg->cands, cand, sizeof *cand));
    seg->n_cands++;
    return CN_OK;
}

/* The candidates through one edge from the current top: an expansion, a path, or the MultiwayExpand of its target. */
/* The candidates of the edge at index; *live is whether it may give one at a later step, in which case it stays in the
 * frontier. */
static cn_status opt_edge_cands(struct opt_state *state, struct opt_seg *seg, uint64_t index, bool *live)
{
    struct opt_edge edge;
    struct opt_var from, dest;
    plan_ref ref = 0;
    *live = false;
    CN_TRY(opt_get(state, seg->edges, index, &edge, sizeof edge, &ref));
    if (edge.applied) return CN_OK;
    CN_TRY(opt_var_get(state, seg, edge.from, &from, &ref));
    dest = (struct opt_var){0};
    if (edge.to != UINT64_MAX) CN_TRY(opt_var_get(state, seg, edge.to, &dest, &ref));
    *live = !(from.bound && dest.bound);
    struct plan_card top = seg->top_card;
    if (edge.kind == OPT_EDGE_PATH) {
        bool ready = false;
        // A path to a target that the logical order binds first waits for that target: the search then goes to one
        // node, not to all of them.
        if (!from.bound || dest.bound || edge.into) return CN_OK;
        CN_TRY(opt_path_ready(state, seg, &edge, &ready));
        if (!ready) return CN_OK;
        struct plan_node node;
        struct plan_path_search params;
        struct plan_card card;
        CN_TRY(opt_node_read(state->arena, edge.node, &node));
        CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
        CN_TRY(opt_path_card(state, &params, top, &card));
        struct opt_work work = opt_lookup_work(state, top.est, card.est), upper = work;
        upper.rows = card.upper;
        const struct opt_step_cand cand = {.cand = {opt_cost(state->costs, &work), opt_cost(state->costs, &upper),
                                                    opt_ordinal(edge.to, OPT_CAND_PATH, index)},
                                           .card = card,
                                           .subject = index,
                                           .from = edge.from,
                                           .kind = OPT_CAND_PATH};
        return opt_cand_add(state, seg, &cand);
    }
    if (from.bound == dest.bound) return CN_OK;
    uint64_t vix = from.bound ? edge.to : edge.from, pos = from.bound ? edge.from : edge.to;
    if (!(state->flags & OPT_REWRITES_OFF)) {
        struct opt_range ranges[OPT_RANGES_SEEN];
        uint32_t n = 0;
        bool ranged = false;
        CN_TRY(opt_ranges(state, seg, vix, ranges, &n, &ranged));
        if (n >= 2 && ranged) {
            // One candidate for the node, offered at its first range in ordinal order.
            uint64_t first = UINT64_MAX;
            for (uint32_t i = 0; i < n && i < OPT_RANGES_SEEN; i++)
                first = ranges[i].edge < first ? ranges[i].edge : first;
            if (first != index) return CN_OK;
            uint32_t slot = n < OPT_MULTIWAY_RANGES ? n : OPT_MULTIWAY_RANGES;
            struct opt_est target;
            struct opt_var var;
            CN_TRY(opt_var_get(state, seg, vix, &var, &ref));
            const struct plan_scan labelled = {.element = PLAN_ELEMENT_NODE, .labels = var.labels};
            CN_TRY(opt_scan_est(state, &labelled, &target));
            double est = opt_mul(top.est, ranges[0].degree), n_label = opt_max(target.card.est, 1);
            for (uint32_t i = 1; i < slot; i++) est = opt_mul(est, ranges[i].degree / n_label);
            struct plan_card typed = {(double)state->rels_all, 0, (double)state->rels_all};
            struct opt_edge first_edge;
            CN_TRY(opt_get(state, seg->edges, ranges[0].edge, &first_edge, sizeof first_edge, &ref));
            CN_TRY(opt_label_card(state, first_edge.types, STAT_RELS, (double)state->rels_all, &typed));
            struct plan_card card = opt_card3(est, 0, opt_mul(top.upper, typed.upper));
            struct opt_work work = opt_lookup_work(state, opt_mul(top.est, slot), card.est), upper = work;
            upper.rows = card.upper;
            upper.pages_random = opt_mul(top.upper, slot);
            const struct opt_step_cand cand = {.cand = {opt_cost(state->costs, &work), opt_cost(state->costs, &upper),
                                                        opt_ordinal(vix, OPT_CAND_MULTIWAY, index)},
                                               .card = card,
                                               .subject = vix,
                                               .kind = OPT_CAND_MULTIWAY};
            return opt_cand_add(state, seg, &cand);
        }
    }
    struct plan_expand params = opt_edge_params(&edge, pos);
    struct opt_est est;
    CN_TRY(opt_expand_est(state, &params, top, &est));
    struct opt_work work = opt_lookup_work(state, top.est, est.card.est), upper = work;
    upper.rows = est.card.upper;
    upper.pages_random = top.upper;
    const struct opt_step_cand cand = {.cand = {opt_cost(state->costs, &work), opt_cost(state->costs, &upper),
                                                opt_ordinal(vix, OPT_CAND_EXPAND, index)},
                                       .card = est.card,
                                       .subject = index,
                                       .from = pos,
                                       .kind = OPT_CAND_EXPAND};
    return opt_cand_add(state, seg, &cand);
}

static cn_status opt_rel_cand(struct opt_state *state, struct opt_seg *seg, uint64_t pos, const struct opt_var *var)
{
    struct opt_edge edge;
    struct opt_access access;
    struct opt_cand cost;
    plan_ref ref = 0;
    bool found = false;
    CN_TRY(opt_rel_access(state, seg, pos, var, &edge, &ref, &access, &cost, &found));
    if (!found || (seg->started && !access.row_bound && seg->top_card.upper > 1)) return CN_OK;
    const struct plan_card top = seg->started ? seg->top_card : (struct plan_card){1, 1, 1};
    const struct opt_step_cand cand = {
        .cand = {cost.cost, cost.upper, opt_ordinal(pos, OPT_CAND_REL, 0)},
        .card = opt_card3(opt_mul(top.est, access.matches), 0, opt_mul(top.upper, access.most)),
        .subject = pos,
        .kind = OPT_CAND_REL};
    return opt_cand_add(state, seg, &cand);
}

/* start or cross product of current top: unused input, Scan of unbound node, or Seek of an unbound relationship. */
static cn_status opt_start_cand(struct opt_state *state, struct opt_seg *seg, uint64_t index, bool input)
{
    struct opt_step_cand cand;
    plan_ref ref = 0;
    if (input) {
        struct opt_input source;
        CN_TRY(opt_get(state, seg->inputs, index, &source, sizeof source, &ref));
        if (source.used) return CN_OK;
        cand = (struct opt_step_cand){.cand = {0, 0, opt_ordinal(source.off, OPT_CAND_INPUT, 0)},
                                      .card = source.card,
                                      .subject = index,
                                      .kind = OPT_CAND_INPUT};
    } else {
        struct opt_var var;
        CN_TRY(opt_var_get(state, seg, index, &var, &ref));
        if (var.kind == OPT_VAR_REL) return opt_rel_cand(state, seg, index, &var);
        if (var.kind != OPT_VAR_NODE || var.bound || var.input != 0) return CN_OK;
        // A node that an expansion binds in the logical order has no Scan of its own unless nothing reaches it.
        if (var.scan == 0 && !seg->cand_cross && seg->started) return CN_OK;
        // A key that reads a bound column, or one input row, takes the index for each row of the top; its cost already
        // stands against the Scan joined with the top. Any other index access is made once and joined.
        if (seg->started && !opt_var_seeks(&var)) {
            struct opt_access access;
            bool found = false;
            CN_TRY(opt_var_access(state, seg, index, &var, &seg->top_card, &access, &cand.cand, &found));
            if (found && (access.row_bound || seg->top_card.upper <= 1)) {
                cand = (struct opt_step_cand){
                    .cand = {cand.cand.cost, cand.cand.upper, opt_ordinal(index, OPT_CAND_SEEK, 0)},
                    .card = opt_card3(opt_mul(seg->top_card.est, access.matches), 0,
                                      opt_mul(seg->top_card.upper, access.most)),
                    .subject = index,
                    .kind = OPT_CAND_SEEK};
                return opt_cand_add(state, seg, &cand);
            }
        }
        CN_TRY(opt_scan_cand(state, seg, index, &var, &cand));
    }
    if (seg->started) {
        struct plan_card card = opt_join_card(PLAN_JOIN_CROSS, false, seg->top_card, cand.card);
        double temp = 0, passes = 0;
        opt_spill(PLAN_OP_JOIN, opt_add(seg->top_card.est, cand.card.est), seg->top_width + 1, &temp, &passes);
        struct opt_work work = {.rows = opt_add(card.est, opt_add(seg->top_card.est, cand.card.est)),
                                .t_row_us = state->costs->t_row_sort_us,
                                .temp_bytes = temp,
                                .passes = passes};
        struct opt_work upper = work;
        upper.rows = card.upper;
        cand.cand.cost = opt_add(cand.cand.cost, opt_cost(state->costs, &work));
        cand.cand.upper = opt_add(cand.cand.upper, opt_cost(state->costs, &upper));
        cand.card = card;
        cand.kind = input ? OPT_CAND_JOIN_INPUT : OPT_CAND_JOIN_SCAN;
    }
    return opt_cand_add(state, seg, &cand);
}

/* Lists the candidates of this step. The cursor runs over the edges of the frontier, then the inputs, then the vars.
 * The edges that are still live go to the next frontier, so a step reads only edges at the bound part and a chain is
 * ordered in linear time. */
static cn_status opt_cands_step(struct opt_state *state, struct opt_seg *seg, uint32_t *budget, bool *done)
{
    uint64_t n_inputs = 0;
    *done = false;
    CN_TRY(plan_list_count(state->arena, seg->inputs, &n_inputs));
    // Before the start: the inputs when there are any (an Argument or a bound subtree), else node Scans. After it:
    // edges from the bound part and, only when none is left, cross products.
    while (*budget > 0) {
        uint64_t pos = seg->cursor;
        if (seg->started && !seg->cand_cross) {
            if (pos < seg->n_frontier) {
                plan_ref index = 0;
                bool live = false;
                CN_TRY(plan_list_get(state->arena, seg->frontier, pos, &index));
                CN_TRY(opt_edge_cands(state, seg, index, &live));
                if (live) CN_TRY(plan_list_append(state->arena, &seg->next_frontier, index));
                seg->n_next_frontier += live;
            } else {
                if (pos == seg->n_frontier) {
                    seg->frontier = seg->next_frontier;
                    seg->n_frontier = seg->n_next_frontier;
                    seg->next_frontier = 0;
                    seg->n_next_frontier = 0;
                }
                if (seg->n_cands > 0) {
                    *done = true;
                    return CN_OK;
                }
                seg->cand_cross = true;
                seg->cursor = 0;
                continue;
            }
        } else if (pos < n_inputs) {
            CN_TRY(opt_start_cand(state, seg, pos, true));
        } else if (pos - n_inputs < seg->width && (seg->started || n_inputs == 0)) {
            CN_TRY(opt_start_cand(state, seg, pos - n_inputs, false));
        } else {
            *done = true;
            return CN_OK;
        }
        seg->cursor++;
        (*budget)--;
    }
    return CN_OK;
}

/* The equality conditions between the bound part and the new right side that has positions right_pos: the sides of
 * both as keys, the bound side renumbered with columns of the top, the right side with the row of the pair, after
 * the top's. A side that can fail is taken only when no other equality is a key: as a key it is computed for rows that
 * have no pair. */
static cn_status opt_join_keys(struct opt_state *state, const struct opt_seg *seg, uint64_t right_first,
                               uint64_t right_n, bool may_fail, struct plan_join *join)
{
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, seg->conds, &n));
    for (uint64_t index = 0; index < n; index++) {
        struct opt_cond cond;
        struct plan_expr top;
        plan_ref ref = 0, sides[2] = {0};
        CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
        if (cond.applied || !cond.eq || cond.may_fail != may_fail) continue;
        CN_TRY(plan_arena_read(state->arena, cond.expr, &top, sizeof top));
        // Which side reads only bound columns and which only the new side's.
        int8_t side_of[2] = {-1, -1};
        uint32_t side_tags[2] = {0};
        for (uint32_t si = 0; si < 2; si++) {
            plan_ref cols = 0;
            uint8_t flags = 0;
            struct plan_expr operand;
            CN_TRY(plan_list_get(state->arena, top.children, si, &sides[si]));
            CN_TRY(plan_arena_read(state->arena, sides[si], &operand, sizeof operand));
            side_tags[si] = operand.type.tags;
            CN_TRY(opt_expr_scan(state, sides[si], &cols, &flags));
            uint64_t count = 0, bound = 0, right = 0;
            CN_TRY(plan_list_count(state->arena, cols, &count));
            for (uint64_t ci = 0; ci < count; ci++) {
                plan_ref col = 0, var_ref = 0;
                struct opt_var var;
                CN_TRY(plan_list_get(state->arena, cols, ci, &col));
                CN_TRY(opt_var_get(state, seg, col, &var, &var_ref));
                bound += var.bound;
                right += col >= right_first && col < right_first + right_n;
            }
            side_of[si] = (int8_t)(count == 0 ? -1 : bound == count ? 0 : right == count ? 1 : -1);
        }
        if (side_of[0] < 0 || side_of[1] < 0 || side_of[0] == side_of[1]) continue;
        uint32_t left_side = side_of[0] == 0 ? 0 : 1;
        plan_ref left_key = 0, right_key = 0;
        CN_TRY(opt_remap(state, seg, sides[left_side], &left_key));
        uint64_t shift = seg->top_width - right_first;
        struct opt_col_map map = {opt_shift, &shift, nullptr};
        CN_TRY(opt_expr_copy(state->arena, sides[1 - left_side], &map, &right_key));
        CN_TRY(plan_list_append(state->arena, &join->left_keys, left_key));
        CN_TRY(plan_list_append(state->arena, &join->right_keys, right_key));
        // Key equality is the mode's equality only for some operand types (languages.md N1). For the others the
        // condition stays, and is applied as a residual Filter once both sides are bound. The Join itself rechecks
        // lists and maps, whose keys match whenever the values are equal, except in Gremlin.
        uint8_t mode = state->cmp_mode != 0 ? state->cmp_mode : VAL_CMP_CYPHER;
        uint32_t held = mode == VAL_CMP_GREMLIN ? ~0u : ~(1u << FMT_TAG_LIST | 1u << FMT_TAG_MAP);
        if (cond.key || val_mode_eq_is_key(mode, side_tags[left_side] & held, side_tags[1 - left_side] & held))
            cond.applied = true;
        else
            cond.recheck = true;
        CN_TRY(plan_arena_write(state->arena, ref, &cond, sizeof cond));
    }
    return CN_OK;
}

/* The conditions that read only var, over its own access: of a start the comparisons, where an expansion follows; of
 * the right side of a Join all of them, or every pair of the Join would be tested. One that can fail is only a hint
 * there, since the left side may have no row. The projection allows opt_scan_props to privately add packed columns
 * without changing the row that the graph operators see. */
static cn_status opt_endpoint_filters(struct opt_state *state, const struct opt_seg *seg, const struct opt_var *var,
                                      uint64_t pos, bool joined, plan_ref *out, struct opt_est *est)
{
    if (!joined && (!seg->with_columns || var->links[OPT_EDGES] == 0)) return CN_OK;
    uint64_t n_early = 0, n = 0, shift = 0 - pos;
    struct opt_col_map map = {opt_shift, &shift, nullptr};
    const struct opt_seg branch = {.top_width = 1};
    plan_ref columns = 0;
    bool made = false;
    CN_TRY(plan_list_count(state->arena, var->links[OPT_EARLY], &n_early));
    if (joined) CN_TRY(plan_list_count(state->arena, var->links[OPT_CONDS], &n));
    n += n_early;
    CN_TRY(opt_columns_extend(state, seg, 0, &pos, 1, &columns));
    for (uint64_t at = 0; at < n; at++) {
        struct opt_cond cond;
        struct plan_expr expr;
        plan_ref index = 0, ref = 0, params = 0;
        uint64_t n_cols = 0;
        const bool early = at < n_early;
        CN_TRY(
            plan_list_get(state->arena, var->links[early ? OPT_EARLY : OPT_CONDS], early ? at : at - n_early, &index));
        CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
        CN_TRY(plan_list_count(state->arena, cond.cols, &n_cols));
        if (cond.applied || n_cols != 1) continue;
        CN_TRY(plan_arena_read(state->arena, cond.expr, &expr, sizeof expr));
        if (!joined && expr.kind != PLAN_EXPR_COMPARE) continue;
        CN_TRY(opt_columns_set(state, *out, columns));
        struct plan_filter filter = {.hint = !early};
        CN_TRY(opt_expr_copy(state->arena, cond.expr, &map, &filter.predicate));
        CN_TRY(plan_arena_new(state->arena, &filter, sizeof filter, &params));
        double sel = 1;
        CN_TRY(opt_selectivity(state, filter.predicate, est->card.est, PLAN_ELEMENT_NODE, &est->stats, &sel));
        est->card = opt_card3(opt_mul(est->card.est, sel), 0, est->card.upper);
        est->pages = 0;
        CN_TRY(opt_seg_node(state, &branch, PLAN_OP_FILTER, params, *out, est, out));
        CN_TRY(opt_effects_from(state, cond.node, *out));
        cond.applied = early;
        cond.recheck = !early;
        CN_TRY(plan_arena_write(state->arena, ref, &cond, sizeof cond));
        made = true;
    }
    if (!made || columns == 0) return CN_OK;
    CN_TRY(opt_columns_set(state, *out, columns));
    struct plan_project project = {0};
    plan_ref item = 0, params = 0;
    CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, 0, nullptr, 0, &item));
    CN_TRY(plan_list_append(state->arena, &project.items, item));
    CN_TRY(plan_arena_new(state->arena, &project, sizeof project, &params));
    return opt_seg_node(state, &branch, PLAN_OP_PROJECT, params, *out, est, out);
}

/* The graph of the Scan that bound var in the logical order; an expansion's node is of the statement's. */
static cn_status opt_var_graph(struct opt_state *state, const struct opt_var *var, uint64_t *out)
{
    struct plan_node scan;
    struct plan_scan params;
    *out = state->graph;
    if (var->scan == 0) return CN_OK;
    CN_TRY(opt_node_read(state->arena, var->scan, &scan));
    CN_TRY(plan_arena_read(state->arena, scan.params, &params, sizeof params));
    *out = params.graph;
    return CN_OK;
}

static cn_status opt_label_applied(struct opt_state *state, const struct opt_seg *seg, const struct opt_var *var,
                                   plan_ref node)
{
    struct opt_cond cond;
    plan_ref ref = 0;
    CN_TRY(opt_get(state, seg->conds, var->label_cond - 1, &cond, sizeof cond, &ref));
    cond.applied = true;
    CN_TRY(plan_arena_write(state->arena, ref, &cond, sizeof cond));
    return opt_effects_from(state, cond.node, node);
}

/* The Seek of an index for a node var, or for the relationship of edge, over child or alone. Its conditions stay to be
 * tested on what it finds; they no longer count in the estimate. */
static cn_status opt_index_node(struct opt_state *state, const struct opt_seg *seg, const struct opt_var *var,
                                const struct opt_edge *edge, const struct opt_access *access, plan_ref child,
                                uint32_t out_col, plan_ref *out)
{
    struct plan_seek seek = access->seek;
    plan_ref params = 0, keys = 0;
    uint64_t n = 0, n_conds = 0;
    struct plan_node *pinned = nullptr;
    if (edge != nullptr)
        seek.graph = edge->graph;
    else
        CN_TRY(opt_var_graph(state, var, &seek.graph));
    seek.out_col = out_col;
    CN_TRY(plan_list_count(state->arena, access->seek.keys, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref key = 0;
        CN_TRY(plan_list_get(state->arena, access->seek.keys, at, &key));
        CN_TRY(opt_remap(state, seg, key, &key));
        CN_TRY(plan_list_append(state->arena, &keys, key));
    }
    seek.keys = keys;
    CN_TRY(plan_arena_new(state->arena, &seek, sizeof seek, &params));
    CN_TRY(plan_node_new(state->arena, PLAN_OP_SEEK, out));
    CN_TRY(plan_node_pin(state->arena, *out, &pinned));
    pinned->params = params;
    pinned->flags = access->flags;
    plan_node_unpin(state->arena, *out);
    if (child != 0) CN_TRY(plan_node_child_add(state->arena, *out, child));
    if (edge != nullptr)
        CN_TRY(opt_effects_from(state, edge->node, *out));
    else if (var->scan != 0)
        CN_TRY(opt_effects_from(state, var->scan, *out));
    else
        CN_TRY(plan_effect_add(state->arena, *out, false, PLAN_EFFECT_NODE_EXISTENCE, PLAN_ID_ANY));
    CN_TRY(plan_effect_add(state->arena, *out, false, PLAN_EFFECT_INDEX, access->index.id));
    if (edge == nullptr) CN_TRY(opt_label_applied(state, seg, var, *out));
    // The keys come from the variable's own conditions: those that read only it, then those that read others too.
    uint64_t n_early = 0;
    CN_TRY(plan_list_count(state->arena, access->used, &n));
    CN_TRY(plan_list_count(state->arena, var->links[OPT_EARLY], &n_early));
    CN_TRY(plan_list_count(state->arena, var->links[OPT_CONDS], &n_conds));
    for (uint64_t at = 0; at < n_early + n_conds; at++) {
        struct opt_cond cond;
        plan_ref index = 0, ref = 0, leaves = 0;
        uint64_t n_leaves = 0;
        bool used = false;
        CN_TRY(plan_list_get(state->arena, var->links[at < n_early ? OPT_EARLY : OPT_CONDS],
                             at < n_early ? at : at - n_early, &index));
        CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
        if (cond.pending != 1 || cond.applied) continue;
        CN_TRY(opt_conjuncts(state, cond.expr, &leaves));
        CN_TRY(plan_list_count(state->arena, leaves, &n_leaves));
        for (uint64_t slot = 0; slot < n * n_leaves && !used; slot++) {
            plan_ref item = 0, leaf = 0;
            CN_TRY(plan_list_get(state->arena, access->used, slot / n_leaves, &item));
            CN_TRY(plan_list_get(state->arena, leaves, slot % n_leaves, &leaf));
            used = item == leaf;
        }
        if (!used) continue;
        cond.recheck = true;
        CN_TRY(plan_arena_write(state->arena, ref, &cond, sizeof cond));
        CN_TRY(opt_effects_from(state, cond.node, *out)); // what the keys read
    }
    return CN_OK;
}

/* A Scan of var as its own subtree. Its labels decide the HAS_LABELS condition that they came from. */
static cn_status opt_scan_node(struct opt_state *state, const struct opt_seg *seg, uint64_t pos, bool joined,
                               plan_ref *out, struct opt_est *est)
{
    struct opt_var var;
    struct opt_start start;
    plan_ref ref = 0;
    CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
    CN_TRY(opt_var_start(state, seg, pos, &var, &start));
    *est = start.est;
    struct plan_scan params = {.element = PLAN_ELEMENT_NODE, .labels = var.labels};
    CN_TRY(opt_var_graph(state, &var, &params.graph));
    if (start.indexed) {
        CN_TRY(opt_index_node(state, seg, &var, nullptr, &start.access, 0, 0, out));
        CN_TRY(opt_physical_set(state, *out, est, 1));
        return joined ? opt_endpoint_filters(state, seg, &var, pos, joined, out, est) : CN_OK;
    }
    plan_ref params_ref = 0;
    bool seeks = opt_var_seeks(&var);
    if (seeks) {
        struct plan_seek seek = {.keyspace = FMT_KS_NODE, .graph = params.graph};
        CN_TRY(plan_list_append(state->arena, &seek.keys, var.id_key));
        CN_TRY(plan_arena_new(state->arena, &seek, sizeof seek, &params_ref));
    } else {
        CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    }
    CN_TRY(plan_node_new(state->arena, seeks ? PLAN_OP_SEEK : PLAN_OP_SCAN, out));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, *out, &pinned));
    pinned->params = params_ref;
    plan_node_unpin(state->arena, *out);
    CN_TRY(opt_physical_set(state, *out, est, 1));
    if (var.scan != 0) {
        CN_TRY(opt_effects_from(state, var.scan, *out));
    } else {
        CN_TRY(plan_effect_add(state->arena, *out, false, PLAN_EFFECT_NODE_EXISTENCE, PLAN_ID_ANY));
    }
    if (seeks && !joined) return CN_OK;
    // A Seek tests no label: the condition stays a Filter.
    if (!seeks && var.label_cond != 0) CN_TRY(opt_label_applied(state, seg, &var, *out));
    return opt_endpoint_filters(state, seg, &var, pos, joined, out, est);
}

/* The positions an input binds, in order. */
static cn_status opt_input_bind(struct opt_state *state, struct opt_seg *seg, uint64_t index, plan_ref node,
                                struct plan_card card)
{
    struct opt_input source;
    plan_ref ref = 0;
    CN_TRY(opt_get(state, seg->inputs, index, &source, sizeof source, &ref));
    source.used = true;
    CN_TRY(plan_arena_write(state->arena, ref, &source, sizeof source));
    seg->left--;
    plan_ref columns = 0;
    for (uint64_t pos = source.off; pos < source.off + source.width; pos++) {
        CN_TRY(opt_columns_extend(state, seg, columns, &pos, 1, &columns));
        CN_TRY(opt_bind(state, seg, &pos, 1));
    }
    if (seg->with_columns) seg->top_columns = columns;
    seg->top = node;
    seg->top_card = card;
    return CN_OK;
}

/* A Join of the top with a new right side: an input, or a Scan of pos. */
static cn_status opt_apply_join(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    plan_ref right = 0;
    uint64_t first = 0, width = 1;
    struct plan_card right_card;
    if (cand->kind == OPT_CAND_JOIN_INPUT) {
        struct opt_input source;
        plan_ref ref = 0;
        CN_TRY(opt_get(state, seg->inputs, cand->subject, &source, sizeof source, &ref));
        right = source.node;
        first = source.off;
        width = source.width;
        right_card = source.card;
    } else {
        struct opt_est est;
        CN_TRY(opt_scan_node(state, seg, cand->subject, true, &right, &est));
        first = cand->subject;
        right_card = est.card;
        if (seg->with_columns) { // the right side's one column: its node
            plan_ref column = 0, columns = 0;
            CN_TRY(plan_list_get(state->arena, seg->root_columns, cand->subject, &column));
            CN_TRY(plan_list_append(state->arena, &columns, column));
            CN_TRY(opt_columns_set(state, right, columns));
        }
    }
    struct plan_join params = {.missing_rule = PLAN_NULL_NEVER_EQUAL};
    CN_TRY(opt_join_keys(state, seg, first, width, false, &params));
    if (params.left_keys == 0) CN_TRY(opt_join_keys(state, seg, first, width, true, &params));
    bool keyed = params.left_keys != 0;
    plan_ref params_ref = 0, join = 0, left = seg->top, left_columns = seg->top_columns;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    struct opt_est est = {
        .card = opt_join_card(keyed ? PLAN_JOIN_INNER : PLAN_JOIN_CROSS, keyed, seg->top_card, right_card)};
    CN_TRY(plan_node_new(state->arena, PLAN_OP_JOIN, &join));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, join, &pinned));
    pinned->params = params_ref;
    pinned->join_kind = keyed ? PLAN_JOIN_INNER : PLAN_JOIN_CROSS;
    plan_node_unpin(state->arena, join);
    CN_TRY(plan_node_child_add(state->arena, join, left));
    CN_TRY(plan_node_child_add(state->arena, join, right));
    if (cand->kind == OPT_CAND_JOIN_INPUT) {
        // The input's own columns follow those of the left side.
        CN_TRY(opt_input_bind(state, seg, cand->subject, join, est.card));
        plan_ref columns = 0;
        if (seg->with_columns) {
            CN_TRY(opt_columns_extend(state, seg, left_columns, nullptr, 0, &columns));
            uint64_t n = 0;
            CN_TRY(plan_list_count(state->arena, seg->top_columns, &n));
            for (uint64_t i = 0; i < n; i++) {
                plan_ref col = 0;
                CN_TRY(plan_list_get(state->arena, seg->top_columns, i, &col));
                CN_TRY(plan_list_append(state->arena, &columns, col));
            }
            seg->top_columns = columns;
            CN_TRY(opt_columns_set(state, join, columns));
        }
    } else {
        CN_TRY(opt_top_set(state, seg, join, est.card, &cand->subject, 1));
    }
    return opt_physical_set(state, join, &est, seg->top_width);
}

/* The Seek of an index once per row of the top. */
static cn_status opt_apply_seek(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    struct opt_var var;
    struct opt_access access;
    struct opt_cand cost;
    plan_ref ref = 0, node = 0;
    bool found = false;
    CN_TRY(opt_var_get(state, seg, cand->subject, &var, &ref));
    CN_TRY(opt_var_access(state, seg, cand->subject, &var, &seg->top_card, &access, &cost, &found));
    CN_ASSERT(found);
    CN_TRY(opt_index_node(state, seg, &var, nullptr, &access, seg->top, (uint32_t)seg->top_width, &node));
    const struct opt_est est = {.card = cand->card,
                                .pages = opt_add(seg->top_card.est, cand->card.est),
                                .stats = PLAN_STATS_EXACT | PLAN_STATS_DEFAULT};
    CN_TRY(opt_top_set(state, seg, node, cand->card, &cand->subject, 1));
    return opt_physical_set(state, node, &est, seg->top_width);
}

/* The Seek of a relationship's index, and a Project that adds the two ends of what it finds. */
static cn_status opt_apply_rel(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    struct opt_var var, node;
    struct opt_edge edge;
    struct opt_access access;
    struct opt_cand cost;
    struct plan_project project = {.keep_input = 1};
    plan_ref ref = 0, edge_ref = 0, seek = 0, column = 0, columns = 0, params = 0, top = 0;
    bool found = false;
    const double inputs = seg->started ? seg->top_card.est : 1;
    CN_TRY(opt_var_get(state, seg, cand->subject, &var, &ref));
    CN_TRY(opt_rel_access(state, seg, cand->subject, &var, &edge, &edge_ref, &access, &cost, &found));
    CN_ASSERT(found);
    CN_TRY(opt_index_node(state, seg, &var, &edge, &access, seg->top, (uint32_t)seg->top_width, &seek));
    CN_TRY(opt_columns_extend(state, seg, seg->top_columns, &edge.rel, 1, &columns));
    CN_TRY(opt_columns_set(state, seek, columns));
    const struct opt_est est = {
        .card = cand->card, .pages = opt_add(inputs, cand->card.est), .stats = PLAN_STATS_EXACT | PLAN_STATS_DEFAULT};
    CN_TRY(opt_physical_set(state, seek, &est, seg->top_width + 1));
    CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, seg->top_width, nullptr, 0, &column));
    for (uint32_t end = 0; end < 2; end++) {
        const struct func_entry *entry = nullptr;
        const char *name = (end == 0) == (edge.direction == PLAN_DIR_OUT) ? "startNode" : "endNode";
        plan_ref call = 0;
        CN_TRY(
            exec_func_find(state->funcs, LANG_OPENCYPHER, (cn_slice){(const uint8_t *)name, strlen(name)}, 1, &entry));
        CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_CALL, 0, exec_func_id(state->funcs, entry), &column, 1, &call));
        CN_TRY(plan_list_append(state->arena, &project.items, call));
    }
    CN_TRY(plan_arena_new(state->arena, &project, sizeof project, &params));
    CN_TRY(opt_seg_node(state, seg, PLAN_OP_PROJECT, params, seek, &(struct opt_est){.card = cand->card}, &top));
    CN_TRY(opt_var_get(state, seg, edge.from, &node, &ref));
    CN_TRY(opt_effects_from(state, node.scan, top));
    CN_TRY(opt_var_get(state, seg, edge.to, &node, &ref));
    CN_TRY(opt_effects_from(state, node.scan, top));
    edge.applied = true;
    seg->left--;
    CN_TRY(plan_arena_write(state->arena, edge_ref, &edge, sizeof edge));
    CN_TRY(opt_top_set(state, seg, top, cand->card, (const uint64_t[]){edge.rel, edge.from, edge.to}, 3));
    return opt_physical_set(state, top, &(struct opt_est){.card = cand->card}, seg->top_width);
}

static cn_status opt_apply_expand(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    struct opt_edge edge;
    struct opt_var from;
    plan_ref ref = 0, edge_ref = 0;
    CN_TRY(opt_get(state, seg->edges, cand->subject, &edge, sizeof edge, &edge_ref));
    CN_TRY(opt_var_get(state, seg, cand->from, &from, &ref));
    uint64_t var = cand->from == edge.from ? edge.to : edge.from;
    struct plan_expand params = opt_edge_params(&edge, cand->from);
    // New columns in the order of their logical positions, so an unchanged order keeps the logical layout.
    uint64_t pos[2] = {edge.rel, var};
    if (edge.rel != UINT64_MAX && edge.rel > var) {
        pos[0] = var;
        pos[1] = edge.rel;
    }
    params.from_col = (uint32_t)from.new_col;
    params.rel_col = PLAN_COL_NONE;
    for (uint32_t i = 0; i < 2; i++) {
        if (pos[i] == UINT64_MAX) continue;
        uint32_t col = (uint32_t)(seg->top_width + (i == 1 && pos[0] != UINT64_MAX));
        if (pos[i] == var)
            params.to_col = col;
        else
            params.rel_col = col;
    }
    plan_ref params_ref = 0, node = 0;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    struct opt_est est = {.card = cand->card, .pages = seg->top_card.est, .stats = PLAN_STATS_EXACT};
    CN_TRY(opt_seg_node(state, seg, PLAN_OP_EXPAND, params_ref, seg->top, &est, &node));
    CN_TRY(opt_effects_from(state, edge.node, node));
    edge.applied = true;
    seg->left--;
    CN_TRY(plan_arena_write(state->arena, edge_ref, &edge, sizeof edge));
    return opt_top_set(state, seg, node, cand->card, pos, 2);
}

/* The type expression of a range, with its name resolved, because the MultiwayExpand executor reads the type id and not
 * the name. */
static cn_status opt_range_types(struct opt_state *state, plan_ref types, plan_ref *out)
{
    struct plan_expr expr;
    uint64_t id = PLAN_ID_ANY;
    CN_TRY(plan_arena_read(state->arena, types, &expr, sizeof expr));
    CN_TRY(opt_id_of(state, &expr, &id));
    if (id == expr.arg) {
        *out = types;
        return CN_OK;
    }
    expr.arg = id;
    expr.aux = 0;
    return plan_arena_new(state->arena, &expr, sizeof expr, out);
}

static cn_status opt_apply_multiway(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    struct opt_range ranges[OPT_RANGES_SEEN];
    uint32_t n = 0;
    bool ranged = false;
    CN_TRY(opt_ranges(state, seg, cand->subject, ranges, &n, &ranged));
    uint32_t slot = n < OPT_MULTIWAY_RANGES ? n : OPT_MULTIWAY_RANGES;
    struct plan_multiway_expand params = {.to_col = (uint32_t)seg->top_width, .graph = state->graph};
    plan_ref node = 0, params_ref = 0;
    CN_TRY(plan_node_new(state->arena, PLAN_OP_MULTIWAY_EXPAND, &node));
    for (uint32_t i = 0; i < slot; i++) {
        struct opt_edge edge;
        struct opt_var from;
        plan_ref ref = 0;
        CN_TRY(opt_get(state, seg->edges, ranges[i].edge, &edge, sizeof edge, &ref));
        CN_TRY(opt_var_get(state, seg, ranges[i].from, &from, &ref));
        struct plan_expand range = opt_edge_params(&edge, ranges[i].from);
        CN_TRY(opt_range_types(state, range.types, &range.types));
        range.from_col = (uint32_t)from.new_col;
        range.to_col = params.to_col;
        range.rel_col = PLAN_COL_NONE;
        params.graph = edge.graph;
        plan_ref range_ref = 0;
        CN_TRY(plan_arena_new(state->arena, &range, sizeof range, &range_ref));
        CN_TRY(plan_list_append(state->arena, &params.ranges, range_ref));
        CN_TRY(opt_effects_from(state, edge.node, node));
    }
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, node, &pinned));
    pinned->params = params_ref;
    plan_node_unpin(state->arena, node);
    CN_TRY(plan_node_child_add(state->arena, node, seg->top));
    struct opt_est est = {.card = cand->card, .pages = opt_mul(seg->top_card.est, slot), .stats = PLAN_STATS_EXACT};
    CN_TRY(opt_physical_set(state, node, &est, seg->top_width + 1));
    // The relationship of each range, and every edge past the fourth, is bound by an ExpandInto in the forced steps.
    return opt_top_set(state, seg, node, cand->card, &cand->subject, 1);
}

/* The relationships of scope bound so far, as new columns. */
static cn_status opt_bound_rels(struct opt_state *state, const struct opt_seg *seg, uint32_t scope, plan_ref *out)
{
    uint64_t n = 0;
    *out = 0;
    CN_TRY(plan_list_count(state->arena, seg->uniqs, &n));
    for (uint64_t index = 0; index < n; index++) {
        struct opt_uniq uniq;
        plan_ref ref = 0;
        uint64_t count = 0;
        CN_TRY(opt_get(state, seg->uniqs, index, &uniq, sizeof uniq, &ref));
        if (uniq.scope != scope) continue;
        CN_TRY(plan_list_count(state->arena, uniq.cols, &count));
        for (uint64_t at = 0; at < count; at++) {
            plan_ref col = 0;
            struct opt_var var;
            CN_TRY(plan_list_get(state->arena, uniq.cols, at, &col));
            CN_TRY(opt_var_get(state, seg, col, &var, &ref));
            if (var.bound) CN_TRY(plan_list_append(state->arena, out, var.new_col));
        }
    }
    return CN_OK;
}

static cn_status opt_path_col(void *ctx, uint64_t col, uint64_t *out)
{
    void **args = (void **)ctx;
    *out = col;
    if (col >= PLAN_PATH_COL_REL) return CN_OK; // a move's own element, not a column
    struct opt_var var;
    plan_ref ref = 0;
    CN_TRY(opt_var_get(args[0], args[1], col + *(const uint64_t *)args[2], &var, &ref));
    CN_ASSERT(var.bound);
    *out = var.new_col;
    return CN_OK;
}

/* The transitions, with their row predicates in new columns. */
static cn_status opt_path_moves(struct opt_state *state, const struct opt_col_map *map, plan_ref moves, plan_ref *out)
{
    uint64_t n = 0;
    *out = 0;
    CN_TRY(plan_list_count(state->arena, moves, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref ref = 0;
        struct plan_path_transition move;
        CN_TRY(plan_list_get(state->arena, moves, at, &ref));
        CN_TRY(plan_arena_read(state->arena, ref, &move, sizeof move));
        if (move.row_predicate != 0) {
            CN_TRY(opt_expr_copy(state->arena, move.row_predicate, map, &move.row_predicate));
            CN_TRY(plan_arena_new(state->arena, &move, sizeof move, &ref));
        }
        CN_TRY(plan_list_append(state->arena, out, ref));
    }
    return CN_OK;
}

enum : uint32_t { OPT_PATH_BIND_STEP = 16 };

/* A PathSearch from a bound start. Its target (unless bound), path and bindings are output columns that it fills, so
 * they take the next new columns in that order. Its predicates are remapped once these are all bound. */
static cn_status opt_apply_path(struct opt_state *state, struct opt_seg *seg, uint64_t index)
{
    struct opt_edge edge;
    struct plan_node node;
    struct plan_path_search params;
    plan_ref edge_ref = 0, ref = 0;
    CN_TRY(opt_get(state, seg->edges, index, &edge, sizeof edge, &edge_ref));
    CN_TRY(opt_node_read(state->arena, edge.node, &node));
    CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
    struct opt_var from, dest = {0};
    CN_TRY(opt_var_get(state, seg, edge.from, &from, &ref));
    if (edge.to != UINT64_MAX) CN_TRY(opt_var_get(state, seg, edge.to, &dest, &ref));
    params.from_col = (uint32_t)from.new_col;
    CN_TRY(opt_bound_rels(state, seg, params.uniq_scope, &params.bound_rels));
    const uint64_t pos[2] = {dest.bound ? UINT64_MAX : edge.to, edge.path};
    uint64_t next = seg->top_width;
    if (dest.bound) {
        params.to_col = (uint32_t)dest.new_col;
        params.flags |= PLAN_PARAM_TO_BOUND;
    } else if (edge.to != UINT64_MAX) {
        params.to_col = (uint32_t)next++;
    }
    params.path_col = edge.path == UINT64_MAX ? PLAN_COL_NONE : (uint32_t)next++;
    uint64_t n = 0;
    plan_ref logical = params.bindings;
    CN_TRY(plan_list_count(state->arena, logical, &n));
    params.bindings = 0;
    for (uint64_t at = 0; at < n; at++) {
        plan_ref entry = 0;
        CN_TRY(plan_list_get(state->arena, logical, at, &entry));
        CN_TRY(plan_list_append(state->arena, &params.bindings, (next + at) | (entry & ~(uint64_t)UINT32_MAX)));
    }
    struct plan_card card;
    CN_TRY(opt_path_card(state, &params, seg->top_card, &card));
    struct opt_est est = {.card = card, .stats = PLAN_STATS_DEFAULT};
    plan_ref params_ref = 0, out = 0;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    CN_TRY(opt_seg_node(state, seg, PLAN_OP_PATH_SEARCH, params_ref, seg->top, &est, &out));
    CN_TRY(opt_effects_from(state, edge.node, out));
    edge.applied = true;
    seg->left--;
    CN_TRY(plan_arena_write(state->arena, edge_ref, &edge, sizeof edge));
    CN_TRY(opt_top_set(state, seg, out, card, pos, 2));
    for (uint64_t at = 0; at < n; at += OPT_PATH_BIND_STEP) {
        uint64_t step[OPT_PATH_BIND_STEP] = {0};
        uint32_t count = 0;
        for (; count < OPT_PATH_BIND_STEP && at + count < n; count++) {
            plan_ref entry = 0;
            CN_TRY(plan_list_get(state->arena, logical, at + count, &entry));
            step[count] = (uint32_t)entry + edge.off;
        }
        CN_TRY(opt_top_set(state, seg, out, card, step, count));
    }
    void *args[3] = {state, seg, &edge.off};
    const struct opt_col_map map = {opt_path_col, (void *)args, nullptr};
    CN_TRY(opt_path_moves(state, &map, params.transitions, &params.transitions));
    if (params.predicate != 0) CN_TRY(opt_expr_copy(state->arena, params.predicate, &map, &params.predicate));
    return plan_arena_write(state->arena, params_ref, &params, sizeof params);
}

static cn_status opt_apply(struct opt_state *state, struct opt_seg *seg, const struct opt_step_cand *cand)
{
    if (cand->kind == OPT_CAND_REL) CN_TRY(opt_apply_rel(state, seg, cand)); // reads whether there is a top
    seg->started = true;
    switch (cand->kind) {
    case OPT_CAND_REL: return CN_OK;
    case OPT_CAND_SCAN: {
        plan_ref node = 0;
        struct opt_est est;
        CN_TRY(opt_scan_node(state, seg, cand->subject, false, &node, &est));
        return opt_top_set(state, seg, node, est.card, &cand->subject, 1);
    }
    case OPT_CAND_INPUT: {
        struct opt_input source;
        plan_ref ref = 0;
        CN_TRY(opt_get(state, seg->inputs, cand->subject, &source, sizeof source, &ref));
        return opt_input_bind(state, seg, cand->subject, source.node, source.card);
    }
    case OPT_CAND_EXPAND: return opt_apply_expand(state, seg, cand);
    case OPT_CAND_MULTIWAY: return opt_apply_multiway(state, seg, cand);
    case OPT_CAND_PATH: return opt_apply_path(state, seg, cand->subject);
    case OPT_CAND_SEEK: return opt_apply_seek(state, seg, cand);
    default: return opt_apply_join(state, seg, cand);
    }
}

static cn_status opt_apply_filter(struct opt_state *state, struct opt_seg *seg, plan_ref cond_ref,
                                  struct opt_cond *cond)
{
    struct plan_filter params = {.hint = cond->may_fail && seg->left > 0};
    CN_TRY(opt_remap(state, seg, cond->expr, &params.predicate));
    struct opt_est est = {.card = seg->top_card};
    double sel = 1;
    if (!cond->recheck)
        CN_TRY(opt_selectivity(state, params.predicate, seg->top_card.est, PLAN_ELEMENT_NODE, &est.stats, &sel));
    est.card = opt_card3(opt_mul(seg->top_card.est, sel), 0, seg->top_card.upper);
    plan_ref params_ref = 0, node = 0;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    CN_TRY(opt_seg_node(state, seg, PLAN_OP_FILTER, params_ref, seg->top, &est, &node));
    CN_TRY(opt_effects_from(state, cond->node, node));
    cond->applied = !params.hint;
    cond->recheck = params.hint;
    CN_TRY(plan_arena_write(state->arena, cond_ref, cond, sizeof *cond));
    return opt_top_set(state, seg, node, est.card, nullptr, 0);
}

/* A condition whose columns are bound. One that can fail, with nothing left to bind, waits for opt_late_conds. */
static cn_status opt_cond_ready(struct opt_state *state, struct opt_seg *seg, plan_ref cond_ref, struct opt_cond *cond)
{
    if (cond->applied || (cond->may_fail && seg->left == 0)) return CN_OK;
    return opt_apply_filter(state, seg, cond_ref, cond);
}

/* The conditions that can fail, over the rows that everything else kept, in the logical order: the Filters were
 * collected from the top down, and one may guard the next. */
static cn_status opt_late_conds(struct opt_state *state, struct opt_seg *seg)
{
    uint64_t end = 0;
    CN_TRY(plan_list_count(state->arena, seg->late, &end));
    while (end > 0) {
        struct opt_cond cond;
        plan_ref index = 0, ref = 0, node = 0;
        uint64_t first = end;
        for (; first > 0; first--) {
            CN_TRY(plan_list_get(state->arena, seg->late, first - 1, &index));
            CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
            if (node != 0 && cond.node != node) break;
            node = cond.node;
        }
        for (uint64_t at = first; at < end; at++) {
            CN_TRY(plan_list_get(state->arena, seg->late, at, &index));
            CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
            if (!cond.applied) CN_TRY(opt_apply_filter(state, seg, ref, &cond));
        }
        end = first;
    }
    return CN_OK;
}

/* An edge whose two ends are bound: an ExpandInto that binds its relationship, or a path to a bound target. */
static cn_status opt_apply_into(struct opt_state *state, struct opt_seg *seg, uint64_t index)
{
    struct opt_edge edge;
    struct opt_var from, dest;
    plan_ref ref = 0, edge_ref = 0;
    CN_TRY(opt_get(state, seg->edges, index, &edge, sizeof edge, &edge_ref));
    if (edge.applied || edge.to == UINT64_MAX) return CN_OK;
    CN_TRY(opt_var_get(state, seg, edge.from, &from, &ref));
    CN_TRY(opt_var_get(state, seg, edge.to, &dest, &ref));
    if (!from.bound || !dest.bound) return CN_OK;
    if (edge.kind == OPT_EDGE_PATH) {
        bool ready = false;
        CN_TRY(opt_path_ready(state, seg, &edge, &ready));
        return ready ? opt_apply_path(state, seg, index) : CN_OK;
    }
    struct plan_expand params = opt_edge_params(&edge, edge.from);
    params.from_col = (uint32_t)from.new_col;
    params.to_col = (uint32_t)dest.new_col;
    params.rel_col = edge.rel == UINT64_MAX ? PLAN_COL_NONE : (uint32_t)seg->top_width;
    params.flags |= PLAN_PARAM_TO_BOUND;
    struct opt_est est;
    CN_TRY(opt_expand_est(state, &params, seg->top_card, &est));
    plan_ref params_ref = 0, node = 0;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    CN_TRY(opt_seg_node(state, seg, PLAN_OP_EXPAND_INTO, params_ref, seg->top, &est, &node));
    CN_TRY(opt_effects_from(state, edge.node, node));
    edge.applied = true;
    seg->left--;
    CN_TRY(plan_arena_write(state->arena, edge_ref, &edge, sizeof edge));
    return opt_top_set(state, seg, node, est.card, &edge.rel, 1);
}

static cn_status opt_apply_uniq(struct opt_state *state, struct opt_seg *seg, plan_ref uniq_ref, struct opt_uniq *uniq)
{
    struct plan_unique_rels params = {.scope = uniq->scope};
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, uniq->cols, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref col = 0, ref = 0;
        struct opt_var var;
        CN_TRY(plan_list_get(state->arena, uniq->cols, at, &col));
        CN_TRY(opt_var_get(state, seg, col, &var, &ref));
        CN_TRY(plan_list_append(state->arena, &params.columns, var.new_col));
    }
    plan_ref params_ref = 0, node = 0;
    CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &params_ref));
    struct opt_est est = {.card = opt_card3(seg->top_card.est, 0, seg->top_card.upper)};
    CN_TRY(opt_seg_node(state, seg, PLAN_OP_UNIQUE_RELS, params_ref, seg->top, &est, &node));
    CN_TRY(opt_effects_from(state, uniq->node, node));
    uniq->applied = true;
    CN_TRY(plan_arena_write(state->arena, uniq_ref, uniq, sizeof *uniq));
    return opt_top_set(state, seg, node, est.card, nullptr, 0);
}

/* Test safe single-column filters before a newly bound endpoint can trigger a path search. */
static cn_status opt_force_one(struct opt_state *state, struct opt_seg *seg, bool *done)
{
    *done = false;
    if (seg->cursor >= seg->n_force) {
        *done = true;
        return CN_OK;
    }
    plan_ref pos = 0, ref = 0;
    struct opt_var var;
    CN_TRY(plan_list_get(state->arena, seg->force, seg->cursor, &pos));
    CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
    plan_ref list = var.links[seg->sub];
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, list, &n));
    if (seg->sub_cursor >= n) {
        seg->sub_cursor = 0;
        if (++seg->sub == OPT_LINKS) {
            seg->sub = 0;
            seg->cursor++;
        }
        return CN_OK;
    }
    plan_ref index = 0;
    CN_TRY(plan_list_get(state->arena, list, seg->sub_cursor++, &index));
    if (seg->sub == OPT_EDGES) return opt_apply_into(state, seg, index);
    if (seg->sub == OPT_EARLY || seg->sub == OPT_CONDS) {
        struct opt_cond cond;
        CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
        cond.pending--;
        CN_TRY(plan_arena_write(state->arena, ref, &cond, sizeof cond));
        return cond.pending == 0 ? opt_cond_ready(state, seg, ref, &cond) : CN_OK;
    }
    struct opt_uniq uniq;
    CN_TRY(opt_get(state, seg->uniqs, index, &uniq, sizeof uniq, &ref));
    uniq.pending--;
    CN_TRY(plan_arena_write(state->arena, ref, &uniq, sizeof uniq));
    return uniq.pending == 0 && !uniq.applied ? opt_apply_uniq(state, seg, ref, &uniq) : CN_OK;
}

static cn_status opt_identity(struct opt_state *state, const struct opt_seg *seg, bool *same, bool *complete)
{
    *same = seg->top_width == seg->width;
    *complete = true;
    for (uint64_t pos = 0; pos < seg->width && *complete; pos++) {
        struct opt_var var;
        plan_ref ref = 0;
        CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
        *complete = var.bound;
        *same = *same && var.bound && var.new_col == pos;
    }
    return CN_OK;
}

/* The ordered subtree takes the place of the segment root, under a Project that gives back the logical column order. */
static cn_status opt_emit(struct opt_state *state, struct opt_seg *seg)
{
    bool same = false, complete = false;
    CN_TRY(opt_identity(state, seg, &same, &complete));
    // No step bound a column, so the logical order stays.
    if (!complete) return CN_OK;
    struct plan_node top;
    CN_TRY(opt_node_read(state->arena, seg->top, &top));
    if (!same) {
        struct plan_project params = {0};
        for (uint64_t pos = 0; pos < seg->width; pos++) {
            struct opt_var var;
            plan_ref ref = 0, item = 0;
            CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
            CN_TRY(opt_expr_make(state->arena, PLAN_EXPR_COLUMN, 0, var.new_col, nullptr, 0, &item));
            CN_TRY(plan_list_append(state->arena, &params.items, item));
        }
        // Built as a node of its own, then copied over the root in one write, which is the last write of the emit.
        plan_ref project = 0;
        CN_TRY(plan_node_new(state->arena, PLAN_OP_PROJECT, &project));
        top = (struct plan_node){.op = PLAN_OP_PROJECT, .child_count = 1, .columns = seg->root_columns};
        CN_TRY(plan_arena_new(state->arena, &params, sizeof params, &top.params));
        CN_TRY(plan_list_append(state->arena, &top.children, seg->top));
        CN_TRY(plan_arena_write(state->arena, project, &top, sizeof top));
        const struct opt_est est = {.card = seg->top_card};
        CN_TRY(opt_physical_set(state, project, &est, seg->width));
        CN_TRY(opt_node_read(state->arena, project, &top));
    } else {
        top.columns = seg->root_columns != 0 ? seg->root_columns : top.columns;
    }
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    CN_TRY(opt_rec_get(state, seg->index, &rec_ref, &rec));
    rec.card = seg->top_card;
    CN_TRY(plan_arena_write(state->arena, rec_ref, &rec, sizeof rec));
    return plan_arena_write(state->arena, seg->root, &top, sizeof top);
}

cn_status opt_order_start(struct opt_state *state, uint64_t index, bool *started)
{
    *started = false;
    if (state->flags & OPT_REWRITES_OFF) return CN_OK;
    plan_ref rec_ref = 0;
    struct opt_rec rec;
    struct plan_node node;
    bool member = false;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    CN_TRY(opt_member(state, &node, &member));
    // A segment is ordered from its root, which is its highest member, and only if it has something to order.
    if (!member || (node.op == PLAN_OP_SCAN && node.child_count == 0)) return CN_OK;
    if (rec.parent != UINT64_MAX) {
        plan_ref parent_ref = 0;
        struct opt_rec parent;
        struct plan_node above;
        bool parent_member = false;
        CN_TRY(opt_rec_get(state, rec.parent, &parent_ref, &parent));
        CN_TRY(opt_node_read(state->arena, parent.node, &above));
        CN_TRY(opt_member(state, &above, &parent_member));
        if (parent_member) return CN_OK;
    }
    struct opt_seg seg = {.index = index, .root = rec.node, .width = rec.width, .root_columns = node.columns};
    uint64_t n_columns = 0;
    CN_TRY(plan_list_count(state->arena, node.columns, &n_columns));
    seg.with_columns = n_columns > 0 && n_columns == rec.width;
    if (!seg.with_columns) seg.root_columns = 0;
    CN_TRY(plan_arena_new(state->arena, &seg, sizeof seg, &state->seg));
    *started = true;
    return CN_OK;
}

/* Whether the collected segment has an order to choose: it needs an expansion or more than one start, and every
 * column must be something that the ordering can bind (a node, relationship or path of the pattern, or a column of
 * an input). */
static cn_status opt_worth(struct opt_state *state, const struct opt_seg *seg, bool *worth)
{
    uint64_t edges = 0, inputs = 0;
    CN_TRY(plan_list_count(state->arena, seg->edges, &edges));
    CN_TRY(plan_list_count(state->arena, seg->inputs, &inputs));
    *worth = edges > 0 || inputs + seg->n_scans > 1;
    for (uint64_t pos = 0; pos < seg->width && *worth; pos++) {
        struct opt_var var;
        plan_ref ref = 0;
        CN_TRY(opt_var_get(state, seg, pos, &var, &ref));
        *worth = var.kind != OPT_VAR_OTHER || var.input != 0;
    }
    return CN_OK;
}

static cn_status opt_free_conds(struct opt_state *state, struct opt_seg *seg)
{
    uint64_t n = 0;
    CN_TRY(plan_list_count(state->arena, seg->free_conds, &n));
    for (uint64_t at = 0; at < n; at++) {
        plan_ref index = 0, ref = 0;
        struct opt_cond cond;
        CN_TRY(plan_list_get(state->arena, seg->free_conds, at, &index));
        CN_TRY(opt_get(state, seg->conds, index, &cond, sizeof cond, &ref));
        CN_TRY(opt_cond_ready(state, seg, ref, &cond));
    }
    seg->free_conds = 0;
    return CN_OK;
}

static cn_status opt_seg_turn(struct opt_state *state, struct opt_seg *seg, uint32_t *budget, bool *done)
{
    *done = false;
    while (*budget > 0) {
        switch (seg->phase) {
        case OPT_SEG_VARS: {
            const struct opt_var blank = {0};
            uint64_t n = 0;
            CN_TRY(plan_list_count(state->arena, seg->vars, &n));
            if (n == seg->width) {
                if (seg->n_queue == 0) CN_TRY(opt_queue_add(state, seg, seg->index, 0));
                seg->phase = OPT_SEG_COLLECT;
                seg->cursor = 0;
                break;
            }
            CN_TRY(opt_put(state, &seg->vars, &blank, sizeof blank));
            (*budget)--;
            break;
        }
        case OPT_SEG_COLLECT: {
            if (seg->cursor == seg->n_queue) {
                bool worth = false;
                CN_TRY(opt_worth(state, seg, &worth));
                if (!worth) {
                    *done = true;
                    return CN_OK;
                }
                seg->phase = OPT_SEG_CAND;
                seg->cursor = 0;
                break;
            }
            plan_ref ref = 0;
            struct opt_item item;
            CN_TRY(opt_get(state, seg->queue, seg->cursor++, &item, sizeof item, &ref));
            CN_TRY(opt_collect(state, seg, &item));
            (*budget)--;
            break;
        }
        case OPT_SEG_CAND: {
            if (seg->left == 0) {
                CN_TRY(opt_late_conds(state, seg));
                seg->phase = OPT_SEG_EMIT;
                break;
            }
            bool listed = false;
            CN_TRY(opt_cands_step(state, seg, budget, &listed));
            if (!listed) break;
            if (seg->n_cands == 0) {
                // There is something that no step can bind, because it depends on a column that the segment never
                // binds: keep the logical order.
                *done = true;
                return CN_OK;
            }
            seg->phase = OPT_SEG_PICK_MIN;
            seg->cursor = 0;
            seg->pick = (struct opt_pick_run){0};
            break;
        }
        case OPT_SEG_PICK_MIN:
        case OPT_SEG_PICK_SAFE: {
            if (seg->cursor == seg->n_cands) {
                seg->cursor = 0;
                if (seg->phase == OPT_SEG_PICK_MIN) {
                    seg->phase = OPT_SEG_PICK_SAFE;
                    break;
                }
                struct opt_step_cand chosen;
                plan_ref ref = 0;
                CN_TRY(opt_get(state, seg->cands, opt_pick_result(&seg->pick), &chosen, sizeof chosen, &ref));
                bool first = !seg->started;
                CN_TRY(opt_apply(state, seg, &chosen));
                if (first) CN_TRY(opt_free_conds(state, seg));
                seg->cands = 0;
                seg->n_cands = 0;
                seg->cand_cross = false;
                seg->phase = OPT_SEG_FORCE;
                seg->cursor = seg->sub_cursor = 0;
                seg->sub = 0;
                (*budget)--;
                break;
            }
            struct opt_step_cand cand;
            plan_ref ref = 0;
            CN_TRY(opt_get(state, seg->cands, seg->cursor, &cand, sizeof cand, &ref));
            if (seg->phase == OPT_SEG_PICK_MIN)
                opt_pick_min(&seg->pick, &cand.cand, seg->cursor);
            else
                opt_pick_safe(&seg->pick, &cand.cand, seg->cursor);
            seg->cursor++;
            (*budget)--;
            break;
        }
        case OPT_SEG_FORCE: {
            bool forced = false;
            CN_TRY(opt_force_one(state, seg, &forced));
            if (forced) {
                seg->force = 0;
                seg->n_force = 0;
                seg->cursor = 0;
                seg->phase = OPT_SEG_CAND;
            }
            (*budget)--;
            break;
        }
        default:
            CN_TRY(opt_emit(state, seg));
            *done = true;
            return CN_OK;
        }
    }
    return CN_OK;
}

cn_status opt_order_step(struct opt_state *state, uint32_t *budget, bool *done)
{
    struct opt_seg seg;
    *done = false;
    CN_TRY(plan_arena_read(state->arena, state->seg, &seg, sizeof seg));
    // An item that ran out of frames may have changed some of its records: the ordering starts over. Nothing it built
    // is in the plan before the emit, whose last write is the segment root's.
    if (state->seg_reset) {
        seg = (struct opt_seg){.index = seg.index,
                               .root = seg.root,
                               .width = seg.width,
                               .root_columns = seg.root_columns,
                               .with_columns = seg.with_columns};
        CN_TRY(plan_arena_write(state->arena, state->seg, &seg, sizeof seg));
        state->seg_reset = false;
    }
    cn_status status = opt_seg_turn(state, &seg, budget, done);
    plan_arena_unpin_all(state->arena);
    if (status == CN_OK && *done) {
        state->seg = 0;
        return CN_OK;
    }
    if (status == CN_OK) status = plan_arena_write(state->arena, state->seg, &seg, sizeof seg);
    if (status == CN_ERR_NO_FRAME) state->seg_reset = true;
    return status;
}

/* A keyed Join merges its inputs in key order: each input gets a Sort on its keys, the right keys renumbered from the
 * pair row to the right input's own. The children are replaced in one write, so a step that runs out of frames and
 * starts over adds no second Sort. */
cn_status opt_join_sorts(struct opt_state *state, uint64_t index)
{
    plan_ref rec_ref = 0, children = 0;
    struct opt_rec rec;
    struct plan_node node;
    struct plan_join params;
    CN_TRY(opt_rec_get(state, index, &rec_ref, &rec));
    CN_TRY(opt_node_read(state->arena, rec.node, &node));
    if (node.op != PLAN_OP_JOIN || node.child_count != 2) return CN_OK;
    CN_TRY(plan_arena_read(state->arena, node.params, &params, sizeof params));
    if (params.left_keys == 0) return CN_OK;
    uint64_t shift = 0;
    for (uint32_t side = 0; side < 2; side++) {
        plan_ref child = 0, sort = 0, keys = side == 0 ? params.left_keys : params.right_keys;
        struct plan_node input;
        struct plan_physical below = {0};
        struct plan_sort sort_params = {0};
        uint64_t n_keys = 0, width = 0;
        CN_TRY(plan_list_get(state->arena, node.children, side, &child));
        CN_TRY(opt_node_read(state->arena, child, &input));
        CN_TRY(plan_list_count(state->arena, input.columns, &width));
        if (width == 0) return CN_OK; // a plan without columns has no row to sort
        if (input.physical != 0) CN_TRY(plan_arena_read(state->arena, input.physical, &below, sizeof below));
        CN_TRY(plan_list_count(state->arena, keys, &n_keys));
        struct opt_col_map map = {opt_shift, &shift, nullptr};
        for (uint64_t at = 0; at < n_keys; at++) {
            plan_ref expr = 0, key_ref = 0;
            struct plan_sort_key key = {0};
            CN_TRY(plan_list_get(state->arena, keys, at, &expr));
            CN_TRY(opt_expr_copy(state->arena, expr, &map, &key.expr));
            CN_TRY(plan_arena_new(state->arena, &key, sizeof key, &key_ref));
            CN_TRY(plan_list_append(state->arena, &sort_params.keys, key_ref));
        }
        struct plan_node *pinned = nullptr;
        plan_ref sort_ref = 0;
        CN_TRY(plan_arena_new(state->arena, &sort_params, sizeof sort_params, &sort_ref));
        CN_TRY(plan_node_new(state->arena, PLAN_OP_SORT, &sort));
        CN_TRY(plan_node_pin(state->arena, sort, &pinned));
        pinned->params = sort_ref;
        pinned->columns = input.columns;
        if (params.missing_rule == PLAN_UNBOUND_COMPATIBLE) pinned->flags = PLAN_NODE_SORT_TERMS;
        plan_node_unpin(state->arena, sort);
        CN_TRY(plan_node_child_add(state->arena, sort, child));
        const struct opt_est est = {.card = below.card, .stats = below.stats_used};
        CN_TRY(opt_physical_set(state, sort, &est, width));
        CN_TRY(plan_list_append(state->arena, &children, sort));
        shift = 0 - width;
    }
    struct plan_node *pinned = nullptr;
    CN_TRY(plan_node_pin(state->arena, rec.node, &pinned));
    pinned->children = children;
    plan_node_unpin(state->arena, rec.node);
    return CN_OK;
}
