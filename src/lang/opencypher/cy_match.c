/* MATCH and patterns, and the sub-plans of EXISTS, COUNT, COLLECT, pattern predicates and pattern comprehensions.
 * A pattern is walked once to place its operators and columns; its inline properties and WHERE parts then bind as
 * expressions, one frame each, into the pattern's predicate. */
#include "cy_bind.h"

#include <string.h>

/* What a pattern still has to bind after its walk. */
enum : uint8_t {
    PEND_PROPS = 1,
    PEND_WHERE,
    PEND_VARLEN_PROPS,
    PEND_SEARCH_PROPS,
    PEND_SEARCH,            /* the search's tests are bound: build it */
    PEND_SEARCH_WHERE,      /* a WHERE of an element or group of a search */
    PEND_SEARCH_PATH_WHERE, /* shortestPath's own WHERE */
    PEND_SEARCH_ELEM,
    PEND_START,       /* a conjunct of a search's start, or of its bound end, bound into the Filter below the search */
    PEND_START_PROPS, /* one property of such a node's inline map, bound into that Filter */
};
struct cy_pending {
    plan_ref ast;
    plan_ref target; /* PEND_VARLEN_PROPS: the transition its predicate goes to; PEND_SEARCH_*: the template element */
    plan_ref search;
    uint32_t col;
    uint8_t kind;
};

static bool is_where(uint8_t kind)
{
    return kind == PEND_WHERE || kind == PEND_SEARCH_WHERE || kind == PEND_SEARCH_PATH_WHERE || kind == PEND_START;
}

/* Pattern frame states. */
enum : uint8_t { PT_ENTER = 0, PT_VALUE };

/* The walk of one pattern. */
struct walk {
    struct cy_bind *bind;
    struct cy_bind_frame *frame;
    uint16_t mode;     /* CY_PF_* */
    plan_ref labels;   /* the first node's labels, for its Scan */
    plan_ref tests;    /* the MATCH WHERE conjuncts the search being walked takes */
    plan_ref starts;   /* the conjuncts of its start, or of its bound end, which go below it */
    plan_ref searches; /* the statement's searches of the MATCH, for the names they declare */
    plan_ref later;    /* the names the searches not walked yet declare, when they read each other */
    uint32_t uniq;
    bool shared; /* other paths share the uniqueness scope: a search binds its anonymous relationships too */
};

static cn_status pend(struct cy_bind *bind, struct cy_bind_frame *frame, uint8_t kind, plan_ref ast, uint32_t col,
                      plan_ref target)
{
    struct cy_pending record = {.ast = ast, .target = target, .col = col, .kind = kind};
    plan_ref ref = 0;
    if (ast == 0) return CN_OK;
    CN_TRY(cy_new(bind, &record, sizeof record, &ref));
    return cy_append(bind, &frame->keep[0], ref);
}

static cn_status and_predicate(struct cy_bind *bind, struct cy_bind_frame *frame, plan_ref predicate)
{
    return cy_and(bind, frame->out, predicate, &frame->out);
}

/* Inline properties: a map literal; a parameter is refused in MATCH and MERGE. */
static cn_status props_check(struct cy_bind *bind, plan_ref props)
{
    struct lang_ast node;
    CN_TRY(cy_ast(bind, props, &node));
    if (props != 0 && node.kind == LANG_AST_PARAMETER)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_PARAMETER_USE, node.offset,
                       "a parameter cannot stand for the properties of a pattern to match");
    return CN_OK;
}

static cn_status in_list(struct cy_bind *bind, plan_ref list, uint64_t item, bool *found)
{
    uint64_t count = 0;
    *found = false;
    CN_TRY(plan_list_count(bind->arena, list, &count));
    for (uint64_t i = 0; i < count && !*found; i++) {
        uint64_t have = 0;
        CN_TRY(cy_get(bind, list, i, &have));
        *found = have == item;
    }
    return CN_OK;
}

static bool kind_fits(const struct cy_var *var, uint8_t kind)
{
    if (var->kind == kind || kind == BIND_KIND_ANY) return true;
    if (var->kind != BIND_KIND_VALUE) return false;
    uint32_t tags = var->type.tags & ~CY_NULL;
    return var->type.tags == CY_ANY || tags == 0 || tags == cy_kind_type(kind).tags;
}

/* An element's variable: found bound (*col its column), or absent (*found false). A variable of another kind
 * conflicts; in a pattern predicate a new named variable is undefined. */
static cn_status element_var(struct walk *walk, plan_ref var_ref, uint8_t kind, struct cy_var *var, bool *found)
{
    struct cy_bind *bind = walk->bind;
    struct lang_ast node;
    *found = false;
    if (var_ref == 0) return CN_OK;
    CN_TRY(cy_ast(bind, var_ref, &node));
    CN_TRY(cy_lookup(bind, &node, var, found));
    if (*found && (var->flags & CY_VAR_LOCAL)) return CN_ERR_INTERNAL; // patterns bind in subqueries, which import
    if (*found && !kind_fits(var, kind))
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_VARIABLE_TYPE_CONFLICT, node.offset,
                       "the variable is bound to a value of another kind");
    if (!*found && (walk->mode & CY_PF_PREDICATE))
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, node.offset,
                       "a pattern used as a predicate cannot introduce a variable");
    return CN_OK;
}

static cn_status declare_var(struct cy_bind *bind, plan_ref var_ref, uint8_t kind, struct cy_type type, uint32_t col)
{
    struct lang_ast node;
    if (var_ref == 0) return CN_OK;
    CN_TRY(cy_ast(bind, var_ref, &node));
    return cy_declare(bind, &node, kind, type, col, nullptr);
}

struct swalk;
static cn_status end_tests(struct swalk *walker, plan_ref labels, plan_ref props, plan_ref where, uint32_t col,
                           bool props_below, bool where_below);

/* A node: its column, scanned when it starts the path unbound; its labels a predicate otherwise. The last node of a
 * search has its tests in the search, its properties too unless props_below moves them below it. */
static cn_status node_element(struct walk *walk, plan_ref ref, bool first, uint32_t *col, bool *bound,
                              struct swalk *search, bool props_below, bool where_below)
{
    struct cy_bind *bind = walk->bind;
    struct lang_ast node;
    plan_ref var_ref = 0, labels = 0, props = 0, where = 0, test = 0;
    struct cy_var var;
    CN_TRY(cy_ast(bind, ref, &node));
    CN_TRY(cy_child(bind, &node, 0, &var_ref));
    CN_TRY(cy_child(bind, &node, 1, &labels));
    CN_TRY(cy_child(bind, &node, 2, &props));
    CN_TRY(cy_child(bind, &node, 3, &where));
    CN_TRY(element_var(walk, var_ref, BIND_KIND_NODE, &var, bound));
    if (walk->mode & (CY_PF_MATCH | CY_PF_PREDICATE)) CN_TRY(props_check(bind, props));
    *col = *bound ? var.col : bind->ctx.n_cols++;
    if (!*bound) CN_TRY(declare_var(bind, var_ref, BIND_KIND_NODE, cy_kind_type(BIND_KIND_NODE), *col));
    if (first && !*bound) {
        plan_ref input = bind->ctx.plan, label_expr = 0;
        CN_TRY(cy_labels(bind, labels, FMT_NAME_LABEL, &label_expr));
        struct plan_scan scan = {
            .element = PLAN_ELEMENT_NODE, .out_col = *col, .graph = bind->graph, .labels = label_expr};
        CN_TRY(cy_node(bind, PLAN_OP_SCAN, input, &scan, sizeof scan, &bind->ctx.plan));
        CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_NODE_EXISTENCE));
        CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_LABEL));
    } else if (labels != 0) {
        plan_ref column = 0, label_expr = 0;
        CN_TRY(cy_column(bind, *col, &column));
        CN_TRY(cy_labels(bind, labels, FMT_NAME_LABEL, &label_expr));
        CN_TRY(cy_expr2(bind, PLAN_EXPR_HAS_LABELS, 0, column, label_expr, &test));
        bind->ctx.reads = 1;
    }
    if (search != nullptr) return end_tests(search, test, props, where, *col, props_below, where_below);
    CN_TRY(and_predicate(bind, walk->frame, test));
    CN_TRY(pend(bind, walk->frame, PEND_PROPS, props, *col, 0));
    return pend(bind, walk->frame, PEND_WHERE, where, 0, 0);
}

static uint8_t direction_of(uint16_t oper)
{
    return oper == CY_DIR_RIGHT  ? PLAN_DIR_OUT
           : oper == CY_DIR_LEFT ? PLAN_DIR_IN
           : oper == CY_DIR_NONE ? 0
                                 : PLAN_DIR_BOTH;
}

static cn_status literal_int(struct cy_bind *bind, plan_ref ref, int64_t *out)
{
    struct lang_ast node;
    CN_TRY(cy_ast(bind, ref, &node));
    struct lang_token token = {
        .kind = LANG_TOK_INTEGER, .flags = (uint16_t)node.token, .offset = node.offset, .len = node.len};
    return bind_integer(bind->parser->scanner, &token, false, out);
}

/* Appends the items of list to *out. */
static cn_status list_concat(struct cy_bind *bind, plan_ref *out, plan_ref list)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(bind->arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t item = 0;
        CN_TRY(cy_get(bind, list, i, &item));
        CN_TRY(cy_append(bind, out, item));
    }
    return CN_OK;
}

/* The bounds of a variable length: plain * is one or more. */
static cn_status length_bounds(struct cy_bind *bind, plan_ref range_ref, int64_t *lower, int64_t *upper)
{
    struct lang_ast range;
    plan_ref low_ref = 0, high_ref = 0;
    CN_TRY(cy_ast(bind, range_ref, &range));
    CN_TRY(cy_child(bind, &range, 0, &low_ref));
    CN_TRY(cy_child(bind, &range, 1, &high_ref));
    *lower = 1;
    *upper = -1;
    if (low_ref != 0) CN_TRY(literal_int(bind, low_ref, lower));
    if (high_ref != 0) {
        CN_TRY(literal_int(bind, high_ref, upper));
    } else if (!(range.flags & CY_RANGE_DOTS) && low_ref != 0) {
        *upper = *lower;
    }
    return CN_OK;
}

/* The PathSearch mode: the GQL path mode the selector carries, else TRAIL; under REPEATABLE ELEMENTS no mode is WALK,
 * and otherwise WALK is TRAIL, since the match's relationships differ anyway. */
static cn_status path_mode(struct walk *walk, plan_ref selector, uint8_t *mode)
{
    struct lang_ast sel = {0};
    if (selector != 0 && walk->bind->gql) CN_TRY(cy_ast(walk->bind, selector, &sel));
    const bool repeatable = walk->mode & CY_PF_REPEATABLE;
    *mode = (uint8_t)((sel.flags >> CY_SEL_MODE_SHIFT) & 7);
    if (*mode == PLAN_PATH_NONE) *mode = repeatable ? PLAN_PATH_WALK : PLAN_PATH_TRAIL;
    if (*mode == PLAN_PATH_WALK && !repeatable) *mode = PLAN_PATH_TRAIL;
    return CN_OK;
}

static cn_status endless_walk(struct cy_bind *bind, uint64_t pos)
{
    return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, pos,
                   "an unbounded quantifier under REPEATABLE ELEMENTS needs a selector or a path mode other than WALK");
}

/* A variable-length relationship: a chain automaton whose states count the hops, accepting from lower to upper; an
 * unbounded length loops on its last state. */
static cn_status var_length(struct walk *walk, const struct lang_ast *rel, uint32_t from, uint32_t dest, bool to_bound,
                            uint32_t rel_col, plan_ref *transition)
{
    struct cy_bind *bind = walk->bind;
    plan_ref types = 0, types_expr = 0, range = 0, input = 0;
    int64_t lower = 0, upper = 0;
    CN_TRY(cy_child(bind, rel, 1, &types));
    CN_TRY(cy_child(bind, rel, 4, &range));
    CN_TRY(length_bounds(bind, range, &lower, &upper));
    CN_TRY(cy_labels(bind, types, FMT_NAME_RTYPE, &types_expr));
    struct plan_path_search search = {.graph = bind->graph,
                                      .from_col = from,
                                      .to_col = dest,
                                      .path_col = PLAN_COL_NONE,
                                      .uniq_scope = walk->uniq,
                                      .selector = PLAN_SELECT_ALL,
                                      .flags = to_bound ? PLAN_PARAM_TO_BOUND : 0};
    CN_TRY(path_mode(walk, 0, &search.mode));
    if (search.mode == PLAN_PATH_WALK && upper < 0) return endless_walk(bind, rel->offset);
    if (!(walk->mode & CY_PF_REPEATABLE))
        CN_TRY(list_concat(bind, &search.bound_rels, walk->frame->keep[1])); // later relationships join keep[1]
    uint64_t last = upper < 0 ? (uint64_t)(lower > 0 ? lower : 1) : (uint64_t)upper;
    if (last > 1) {
        search.min_hops = (uint64_t)lower;
        search.max_hops = upper < 0 ? 0 : (uint64_t)upper;
        lower = 0;
        upper = -1;
        last = 0;
    }
    *transition = 0;
    for (uint64_t state = 0; state < last || (upper < 0 && state == last); state++) {
        uint64_t next = state < last ? state + 1 : state;
        struct plan_path_transition step = {.from_state = (uint32_t)state,
                                            .to_state = (uint32_t)next,
                                            .direction = direction_of(rel->op),
                                            .rel_binding = 1,
                                            .types = types_expr};
        plan_ref ref = 0;
        CN_TRY(cy_new(bind, &step, sizeof step, &ref));
        CN_TRY(cy_append(bind, &search.transitions, ref));
        if (*transition == 0) *transition = ref;
    }
    for (uint64_t state = (uint64_t)(lower > 0 ? lower : 0); state <= last; state++)
        CN_TRY(cy_append(bind, &search.accepting, state));
    CN_TRY(cy_append(bind, &search.bindings, rel_col));
    CN_TRY(cy_source(bind, &input));
    CN_TRY(cy_node(bind, PLAN_OP_PATH_SEARCH, input, &search, sizeof search, &bind->ctx.plan));
    return cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_REL_EXISTENCE);
}

/* A relationship from column from to the next node: Expand, or PathSearch for a variable length. */
static cn_status rel_element(struct walk *walk, plan_ref ref, uint32_t from, plan_ref next_ref, uint32_t *dest)
{
    struct cy_bind *bind = walk->bind;
    struct lang_ast rel;
    plan_ref var_ref = 0, types = 0, props = 0, where = 0, range = 0, transition = 0;
    struct cy_var var;
    bool rel_bound = false, to_bound = false;
    CN_TRY(cy_ast(bind, ref, &rel));
    CN_TRY(cy_child(bind, &rel, 0, &var_ref));
    CN_TRY(cy_child(bind, &rel, 1, &types));
    CN_TRY(cy_child(bind, &rel, 2, &props));
    CN_TRY(cy_child(bind, &rel, 3, &where));
    CN_TRY(cy_child(bind, &rel, 4, &range));
    uint8_t kind = range != 0 ? BIND_KIND_VALUE : BIND_KIND_RELATIONSHIP;
    CN_TRY(element_var(walk, var_ref, kind, &var, &rel_bound));
    if (walk->mode & (CY_PF_MATCH | CY_PF_PREDICATE)) CN_TRY(props_check(bind, props));
    bool repeated = false;
    if (rel_bound) CN_TRY(in_list(bind, walk->frame->keep[1], var.col, &repeated));
    if (repeated && !(walk->mode & CY_PF_REPEATABLE))
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_RELATIONSHIP_UNIQUENESS, rel.offset,
                       "a relationship variable stands twice in one pattern");
    uint32_t rel_col = bind->ctx.n_cols++;
    struct cy_var node_var;
    plan_ref node_var_ref = 0;
    struct lang_ast next;
    CN_TRY(cy_ast(bind, next_ref, &next));
    CN_TRY(cy_child(bind, &next, 0, &node_var_ref));
    CN_TRY(element_var(walk, node_var_ref, BIND_KIND_NODE, &node_var, &to_bound));
    *dest = to_bound ? node_var.col : bind->ctx.n_cols;
    if (range != 0) {
        CN_TRY(var_length(walk, &rel, from, *dest, to_bound, rel_col, &transition));
        struct cy_type list = {CY_BIT(FMT_TAG_LIST), CY_BIT(FMT_TAG_RELATIONSHIP)};
        if (!rel_bound) CN_TRY(declare_var(bind, var_ref, BIND_KIND_VALUE, list, rel_col));
        CN_TRY(cy_append(bind, &walk->frame->keep[1], rel_col)); // its list is unique against the later ones too
        CN_TRY(pend(bind, walk->frame, PEND_VARLEN_PROPS, props, rel_col, transition));
    } else {
        plan_ref types_expr = 0, input = 0;
        CN_TRY(cy_labels(bind, types, FMT_NAME_RTYPE, &types_expr));
        struct plan_expand expand = {.graph = bind->graph,
                                     .from_col = from,
                                     .to_col = *dest,
                                     .rel_col = rel_col,
                                     .direction = direction_of(rel.op),
                                     .flags = to_bound ? PLAN_PARAM_TO_BOUND : 0,
                                     .types = types_expr};
        CN_TRY(cy_source(bind, &input));
        CN_TRY(cy_node(bind, PLAN_OP_EXPAND, input, &expand, sizeof expand, &bind->ctx.plan));
        CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_REL_EXISTENCE));
        CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_TYPE));
        if (!rel_bound) CN_TRY(declare_var(bind, var_ref, kind, cy_kind_type(kind), rel_col));
        CN_TRY(cy_append(bind, &walk->frame->keep[1], rel_col));
        CN_TRY(pend(bind, walk->frame, PEND_PROPS, props, rel_col, 0));
    }
    if (rel_bound) {
        plan_ref lhs = 0, rhs = 0, same = 0;
        CN_TRY(cy_column(bind, rel_col, &lhs));
        CN_TRY(cy_column(bind, var.col, &rhs));
        CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, lhs, rhs, &same));
        CN_TRY(and_predicate(bind, walk->frame, same));
    }
    return pend(bind, walk->frame, PEND_WHERE, where, 0, 0);
}

/* A path variable: a registry call over the path's elements, in a column of its own. */
cn_status cy_path_value(struct cy_bind *bind, plan_ref var_ref, plan_ref cols, uint64_t pos)
{
    uint64_t count = 0;
    plan_ref call = 0, items = 0, args[1] = {0};
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_LIST, 0, 0, 0, &args[0]));
    CN_TRY(plan_list_count(bind->arena, cols, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t col = 0;
        plan_ref column = 0;
        CN_TRY(cy_get(bind, cols, i, &col));
        CN_TRY(cy_column(bind, (uint32_t)col, &column));
        CN_TRY(cy_expr_add(bind, args[0], column));
    }
    CN_TRY(cy_call(bind, pos, "path", args, 1, true, &call));
    CN_TRY(cy_append(bind, &items, call));
    uint32_t col = bind->ctx.n_cols;
    CN_TRY(cy_project(bind, items, true, col + 1));
    return declare_var(bind, var_ref, BIND_KIND_PATH, cy_kind_type(BIND_KIND_PATH), col);
}

/* Searches */

/* A path with a selector or a quantified part is one PathSearch from its first node to its last. The walk lays the
 * elements in between out as a template in path order, with T_OPEN and T_CLOSE around each quantified part; the
 * automaton is built from it once the element tests are bound. */
enum : uint8_t { T_NODE = 1, T_REL, T_OPEN, T_CLOSE };
struct cy_telem {
    uint8_t kind;
    uint8_t direction;
    uint32_t col; /* its binding column; PLAN_COL_NONE when anonymous or bound before */
    uint32_t key;
    uint32_t group; /* 1 + the index of the innermost T_OPEN around it, 0 outside */
    uint32_t close; /* T_OPEN: the index of its T_CLOSE */
    int64_t lower;  /* T_OPEN: the repetitions, upper -1 for no bound */
    int64_t upper;
    plan_ref types;
    plan_ref test; /* over the input row and PLAN_PATH_COL_* */
    plan_ref var;  /* in a group: its variable, a list once the pattern is bound */
};

struct cy_search {
    plan_ref node;
    plan_ref elems;
    plan_ref accept; /* tests over the output row */
    uint32_t from_col;
    uint32_t first_col; /* the template's binding columns are [first_col, tmpl_end), binding i at first_col + i */
    uint32_t tmpl_end;
    uint32_t end_col; /* past to_col and path_col */
    uint32_t saved_cols;
    uint16_t slot0; /* while its tests bind, column first_col + k is the local slot0 + k */
    uint8_t selector;
    uint8_t open; /* its tests are binding */
};

struct swalk {
    struct walk *walk;
    struct cy_search srch;
    bool elem_tests;
    plan_ref ref;
    plan_ref bindings;
    plan_ref after;   /* the tests that filter after it */
    uint32_t counted; /* a group whose WHERE counts its repetitions: its first element gets a binding */
    bool unbounded;   /* a group repeats without an upper bound */
};

/* A search path's names: those it declares (its elements' and its own variable) and those it reads elsewhere. */
struct snames {
    plan_ref path;
    plan_ref declared;
    plan_ref read;
    plan_ref tests;  /* the MATCH WHERE conjuncts it takes */
    plan_ref starts; /* the conjuncts of its start, or of its end when bound before, it takes */
    uint8_t done;
    uint8_t selective;
};
struct nitem {
    plan_ref ref;
    uint64_t decl; /* a path or element position, whose variable is a declaration */
};

static cn_status names_step(struct cy_bind *bind, struct pc_stack *todo, const struct nitem *item, struct snames *out)
{
    struct lang_ast node, var;
    uint64_t count = 0;
    plan_ref name = 0;
    CN_TRY(cy_ast(bind, item->ref, &node));
    CN_TRY(cy_count(bind, &node, &count));
    if (!item->decl && node.kind == LANG_AST_VARIABLE) {
        CN_TRY(cy_name(bind, &node, 0, &name));
        CN_TRY(cy_append(bind, &out->read, name));
    }
    bool elem = item->decl && (node.kind == CY_AST_NODE || node.kind == CY_AST_REL || node.kind == CY_AST_PATH);
    for (uint64_t i = 0; i < count; i++) {
        struct nitem next = {0};
        CN_TRY(cy_child(bind, &node, i, &next.ref));
        if (next.ref == 0) continue;
        if (elem && i == 0) {
            CN_TRY(cy_ast(bind, next.ref, &var));
            CN_TRY(cy_name(bind, &var, 0, &name));
            CN_TRY(cy_append(bind, &out->declared, name));
            continue;
        }
        next.decl = item->decl && (node.kind == CY_AST_PATH ? i >= 2 : node.kind == CY_AST_QUANTIFIED && i == 0);
        CN_TRY(pc_stack_push(todo, &next));
    }
    return CN_OK;
}

/* The names under out->path: with decl, as a path that declares its elements' names; else as an expression. */
static cn_status path_names(struct cy_bind *bind, struct snames *out, uint64_t decl)
{
    struct pc_stack todo;
    struct nitem item = {.ref = out->path, .decl = decl};
    CN_TRY(pc_stack_open(&todo, bind->run, sizeof item));
    cn_status status = pc_stack_push(&todo, &item);
    while (status == CN_OK && (status = pc_stack_pop(&todo, &item)) == CN_OK)
        status = names_step(bind, &todo, &item, out);
    pc_stack_close(&todo);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status has_name(struct cy_bind *bind, plan_ref names, uint64_t name, bool *found)
{
    uint64_t count = 0;
    *found = false;
    CN_TRY(plan_list_count(bind->arena, names, &count));
    for (uint64_t i = 0; i < count && !*found; i++) {
        uint64_t have = 0;
        CN_TRY(cy_get(bind, names, i, &have));
        *found = cy_name_equal(bind, have, name);
    }
    return CN_OK;
}

/* Whether search reader reads a variable that other declares and reader does not. */
static cn_status reads_other(struct cy_bind *bind, const struct snames *reader, const struct snames *other, bool *reads)
{
    uint64_t count = 0;
    *reads = false;
    CN_TRY(plan_list_count(bind->arena, reader->read, &count));
    for (uint64_t i = 0; i < count && !*reads; i++) {
        uint64_t name = 0;
        bool own = false;
        CN_TRY(cy_get(bind, reader->read, i, &name));
        CN_TRY(has_name(bind, reader->declared, name, &own));
        if (!own) CN_TRY(has_name(bind, other->declared, name, reads));
    }
    return CN_OK;
}

struct quant {
    plan_ref ast;
    plan_ref path;
    plan_ref var;
    plan_ref body;
    uint8_t elem;
    bool negate;
};

static bool name_is(const char *text, size_t len, const char *want)
{
    size_t n = strlen(want);
    if (len != n) return false;
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != want[i]) return false;
    }
    return true;
}

static cn_status quant_form(struct cy_bind *bind, plan_ref ref, bool *is, struct quant *q)
{
    struct lang_ast node, list, arg, var;
    plan_ref list_ref = 0, arg_ref = 0, var_ref = 0;
    char text[32];
    uint64_t len = 0, count = 0, k = 0;
    *is = false;
    CN_TRY(cy_ast(bind, ref, &node));
    if (node.kind != CY_AST_QUANTIFIER || (node.op != CY_KW_ALL && node.op != CY_KW_NONE)) return CN_OK;
    CN_TRY(cy_child(bind, &node, 1, &list_ref));
    CN_TRY(cy_child(bind, &node, 2, &q->body));
    if (list_ref == 0 || q->body == 0) return CN_OK;
    CN_TRY(cy_ast(bind, list_ref, &list));
    if (list.kind != LANG_AST_CALL) return CN_OK;
    CN_TRY(cy_text(bind, &list, (uint8_t *)text, sizeof text, &len));
    while (k < len && k < sizeof text && text[k] != '(') k++;
    while (k > 0 && text[k - 1] == ' ') k--;
    if (name_is(text, k, "nodes")) {
        q->elem = T_NODE;
    } else if (name_is(text, k, "relationships")) {
        q->elem = T_REL;
    } else {
        return CN_OK;
    }
    CN_TRY(cy_count(bind, &list, &count));
    if (count != 1) return CN_OK;
    CN_TRY(cy_child(bind, &list, 0, &arg_ref));
    CN_TRY(cy_ast(bind, arg_ref, &arg));
    if (arg.kind != LANG_AST_VARIABLE) return CN_OK;
    CN_TRY(cy_name(bind, &arg, 0, &q->path));
    CN_TRY(cy_child(bind, &node, 0, &var_ref));
    CN_TRY(cy_ast(bind, var_ref, &var));
    CN_TRY(cy_name(bind, &var, 0, &q->var));
    q->ast = ref;
    q->negate = node.op == CY_KW_NONE;
    *is = true;
    return CN_OK;
}

static cn_status has_quant_test(struct cy_bind *bind, plan_ref tests, bool *found)
{
    uint64_t count = 0;
    struct quant q;
    *found = false;
    CN_TRY(plan_list_count(bind->arena, tests, &count));
    for (uint64_t i = 0; i < count && !*found; i++) {
        plan_ref test = 0;
        CN_TRY(cy_get(bind, tests, i, &test));
        CN_TRY(quant_form(bind, test, found, &q));
    }
    return CN_OK;
}

static cn_status quant_route(struct cy_bind *bind, const struct quant *q, plan_ref searches, uint64_t n, bool *taken)
{
    uint32_t subqueries = 0;
    struct snames reads = {.path = q->body};
    *taken = false;
    CN_TRY(cy_count_subqueries(bind, q->body, false, &subqueries));
    if (subqueries != 0) return CN_OK;
    CN_TRY(path_names(bind, &reads, 0));
    for (uint64_t j = 0; j < n && !*taken; j++) {
        uint64_t ref = 0;
        struct snames srch;
        bool own = false, reads_other_search = false;
        CN_TRY(cy_get(bind, searches, j, &ref));
        CN_TRY(cy_read(bind, ref, &srch, sizeof srch));
        CN_TRY(has_name(bind, srch.declared, q->path, &own));
        if (!own) continue;
        for (uint64_t k = 0; k < n && !reads_other_search; k++) {
            struct snames other;
            uint64_t other_ref = 0;
            CN_TRY(cy_get(bind, searches, k, &other_ref));
            bool hit = false;
            CN_TRY(cy_read(bind, other_ref, &other, sizeof other));
            CN_TRY(reads_other(bind, &reads, &other, &hit));
            reads_other_search |= hit;
        }
        if (reads_other_search) return CN_OK;
        CN_TRY(cy_append(bind, &srch.tests, q->ast));
        CN_TRY(cy_write(bind, ref, &srch, sizeof srch));
        *taken = true;
    }
    return CN_OK;
}

/* A test reading a search walked after this one: a selection cannot depend on another, and without one the test
 * filters after the pattern, as it would after both searches. */
static cn_status reads_later(struct swalk *walker, uint8_t kind, plan_ref ast, uint32_t col, plan_ref target,
                             bool *done)
{
    struct cy_bind *bind = walker->walk->bind;
    struct snames reads = {.path = ast}, later = {.declared = walker->walk->later};
    struct lang_ast node;
    CN_TRY(path_names(bind, &reads, 0));
    CN_TRY(reads_other(bind, &reads, &later, done));
    if (!*done) return CN_OK;
    CN_TRY(cy_ast(bind, ast, &node));
    if (walker->srch.selector != PLAN_SELECT_ALL)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_RELATIONSHIP_PATTERN, node.offset,
                       "path searches with a selector whose tests read each other select nothing defined");
    if (target != 0) { // bound in the search, over its group, then filtered after both
        *done = false;
        return CN_OK;
    }
    struct cy_pending record = {.ast = ast, .col = col, .kind = kind == PEND_SEARCH_PROPS ? PEND_PROPS : PEND_WHERE};
    plan_ref ref = 0;
    CN_TRY(cy_new(bind, &record, sizeof record, &ref));
    return cy_append(bind, &walker->after, ref);
}

static cn_status pend_search(struct swalk *walker, uint8_t kind, plan_ref ast, uint32_t col, plan_ref target)
{
    struct cy_pending record = {.ast = ast, .target = target, .search = walker->ref, .col = col, .kind = kind};
    plan_ref ref = 0;
    bool done = false;
    if (ast == 0 && kind != PEND_SEARCH) return CN_OK;
    if (walker->walk->later != 0 && kind != PEND_SEARCH) CN_TRY(reads_later(walker, kind, ast, col, target, &done));
    if (done) return CN_OK;
    CN_TRY(cy_new(walker->walk->bind, &record, sizeof record, &ref));
    return cy_append(walker->walk->bind, &walker->walk->frame->keep[0], ref);
}

/* The last node of a search is tested when a path reaches it. */
static cn_status end_tests(struct swalk *walker, plan_ref labels, plan_ref props, plan_ref where, uint32_t col,
                           bool props_below, bool where_below)
{
    CN_TRY(cy_and(walker->walk->bind, walker->srch.accept, labels, &walker->srch.accept));
    if (!props_below) CN_TRY(pend_search(walker, PEND_SEARCH_PROPS, props, col, 0));
    if (where_below) return CN_OK;
    return pend_search(walker, PEND_SEARCH_WHERE, where, 0, 0);
}

static cn_status telem_get(struct cy_bind *bind, plan_ref elems, uint64_t idx, plan_ref *ref, struct cy_telem *out)
{
    CN_TRY(cy_get(bind, elems, idx, ref));
    return cy_read(bind, *ref, out, sizeof *out);
}

static cn_status telem_add(struct swalk *walker, const struct cy_telem *elem, uint32_t *idx, plan_ref *ref)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(walker->walk->bind->arena, walker->srch.elems, &count));
    *idx = (uint32_t)count;
    CN_TRY(cy_new(walker->walk->bind, elem, sizeof *elem, ref));
    return cy_append(walker->walk->bind, &walker->srch.elems, *ref);
}

static cn_status key_node(struct swalk *walker, uint32_t group)
{
    struct cy_telem tel = {.kind = T_NODE, .col = PLAN_COL_NONE, .group = group};
    uint32_t idx = 0;
    plan_ref ref = 0;
    tel.key = walker->walk->bind->ctx.n_cols++;
    return telem_add(walker, &tel, &idx, &ref);
}

static cn_status elem_pend(struct swalk *walker, const struct quant *q)
{
    struct cy_bind *bind = walker->walk->bind;
    uint64_t count = 0;
    CN_TRY(plan_list_count(bind->arena, walker->srch.elems, &count));
    for (uint64_t i = 0; i < count; i++) {
        struct cy_telem tel;
        plan_ref ref = 0, pending = 0;
        CN_TRY(telem_get(bind, walker->srch.elems, i, &ref, &tel));
        if (tel.kind != q->elem || tel.key == PLAN_COL_NONE) continue;
        struct cy_pending record = {
            .ast = q->ast, .target = ref, .search = walker->ref, .col = tel.key, .kind = PEND_SEARCH_ELEM};
        CN_TRY(cy_new(bind, &record, sizeof record, &pending));
        CN_TRY(cy_append(bind, &walker->walk->frame->keep[0], pending));
    }
    return CN_OK;
}

static cn_status test_pend(struct swalk *walker, plan_ref test)
{
    struct quant q;
    bool is = false;
    CN_TRY(quant_form(walker->walk->bind, test, &is, &q));
    if (!is) return pend_search(walker, PEND_SEARCH_WHERE, test, 0, 0);
    return elem_pend(walker, &q);
}

/* The element of the template that binds col, at UINT32_MAX when none. */
static cn_status telem_of_col(struct cy_bind *bind, plan_ref elems, uint64_t col, uint32_t *idx, struct cy_telem *out)
{
    uint64_t count = 0;
    plan_ref ref = 0;
    *idx = UINT32_MAX;
    CN_TRY(plan_list_count(bind->arena, elems, &count));
    for (uint64_t i = 0; i < count && *idx == UINT32_MAX; i++) {
        CN_TRY(telem_get(bind, elems, i, &ref, out));
        if ((out->kind == T_NODE || out->kind == T_REL) && out->col == col) *idx = (uint32_t)i;
    }
    return CN_OK;
}

static cn_status telem_of_ref(struct cy_bind *bind, plan_ref elems, plan_ref target, uint32_t *idx,
                              struct cy_telem *out)
{
    uint64_t count = 0;
    plan_ref ref = 0;
    *idx = UINT32_MAX;
    CN_TRY(plan_list_count(bind->arena, elems, &count));
    for (uint64_t i = 0; i < count && *idx == UINT32_MAX; i++) {
        CN_TRY(telem_get(bind, elems, i, &ref, out));
        if (ref == target) *idx = (uint32_t)i;
    }
    return CN_OK;
}

/* Whether group inner (1 + the index of its T_OPEN) lies inside group outer. */
static cn_status group_inside(struct cy_bind *bind, plan_ref elems, uint32_t inner, uint32_t outer, bool *inside)
{
    *inside = false;
    while (inner != 0 && !*inside) {
        struct cy_telem open;
        plan_ref ref = 0;
        CN_TRY(telem_get(bind, elems, inner - 1, &ref, &open));
        inner = open.group;
        *inside = inner == outer && outer != 0;
    }
    return CN_OK;
}

/* A quantifier's repetitions: + is one or more, * any number, {m,n} with m 0 and n unbounded when left out. */
static cn_status group_bounds(struct cy_bind *bind, plan_ref range_ref, int64_t *lower, int64_t *upper)
{
    struct lang_ast range;
    plan_ref low = 0, high = 0;
    CN_TRY(cy_ast(bind, range_ref, &range));
    *lower = range.op == CY_P_PLUS ? 1 : 0;
    *upper = range.op == CY_P_QUESTION ? 1 : -1;
    if (range.op != CY_P_LBRACE) return CN_OK;
    CN_TRY(cy_child(bind, &range, 0, &low));
    CN_TRY(cy_child(bind, &range, 1, &high));
    if (low != 0) CN_TRY(literal_int(bind, low, lower));
    if (high != 0) CN_TRY(literal_int(bind, high, upper));
    if (bind->gql && *upper >= 0 && *upper < *lower)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, range.offset,
                       "a quantifier's upper bound is below its lower bound");
    return CN_OK;
}

/* A group nested in another, and the group around it, take the positions where their repetitions start, so that a
 * test can tell which repetition of one holds a repetition of the other. */
static cn_status group_mark(struct swalk *walker, uint32_t group)
{
    struct cy_bind *bind = walker->walk->bind;
    struct cy_telem tel;
    plan_ref ref = 0;
    CN_TRY(telem_get(bind, walker->srch.elems, group - 1, &ref, &tel));
    if (tel.col != PLAN_COL_NONE) return CN_OK;
    tel.col = bind->ctx.n_cols++;
    CN_TRY(cy_append(bind, &walker->bindings, tel.col | PLAN_PATH_BIND_POS));
    return cy_write(bind, ref, &tel, sizeof tel);
}

static cn_status open_group(struct swalk *walker, int64_t lower, int64_t upper, uint32_t group, uint32_t *open)
{
    struct cy_telem tel = {.kind = T_OPEN, .col = PLAN_COL_NONE, .group = group, .lower = lower, .upper = upper};
    walker->unbounded |= upper < 0;
    plan_ref ref = 0;
    CN_TRY(telem_add(walker, &tel, open, &ref));
    ++*open;
    if (group == 0) return CN_OK;
    CN_TRY(group_mark(walker, group));
    return group_mark(walker, *open);
}

static cn_status close_group(struct swalk *walker, uint32_t open)
{
    struct cy_bind *bind = walker->walk->bind;
    struct cy_telem tel;
    plan_ref ref = 0, close_ref = 0;
    uint32_t idx = 0;
    CN_TRY(telem_get(bind, walker->srch.elems, open - 1, &ref, &tel));
    struct cy_telem close = {.kind = T_CLOSE, .group = tel.group};
    CN_TRY(telem_add(walker, &close, &idx, &close_ref));
    tel.close = idx;
    return cy_write(bind, ref, &tel, sizeof tel);
}

/* A node or relationship of the template: a test on its move and, when named, a binding. A variable the search binds
 * already gets a binding of its own, equal to the first at the end. */
static cn_status search_element(struct swalk *walker, plan_ref ref, uint32_t group)
{
    struct walk *walk = walker->walk;
    struct cy_bind *bind = walk->bind;
    struct lang_ast elem;
    plan_ref var_ref = 0, labels = 0, props = 0, where = 0, telem_ref = 0;
    struct cy_var var;
    bool bound = false, repeated = false;
    CN_TRY(cy_ast(bind, ref, &elem));
    bool rel = elem.kind == CY_AST_REL;
    uint8_t kind = rel ? BIND_KIND_RELATIONSHIP : BIND_KIND_NODE;
    uint32_t marker = rel ? PLAN_PATH_COL_REL : PLAN_PATH_COL_TO;
    CN_TRY(cy_child(bind, &elem, 0, &var_ref));
    CN_TRY(cy_child(bind, &elem, 1, &labels));
    CN_TRY(cy_child(bind, &elem, 2, &props));
    CN_TRY(cy_child(bind, &elem, 3, &where));
    CN_TRY(element_var(walk, var_ref, kind, &var, &bound));
    if (walk->mode & (CY_PF_MATCH | CY_PF_PREDICATE)) CN_TRY(props_check(bind, props));
    if (bound && rel) CN_TRY(in_list(bind, walk->frame->keep[1], var.col, &repeated));
    if (repeated)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_RELATIONSHIP_UNIQUENESS, elem.offset,
                       "a relationship variable stands twice in one pattern");
    struct cy_telem tel = {.kind = rel ? T_REL : T_NODE,
                           .direction = rel ? direction_of(elem.op) : 0,
                           .col = PLAN_COL_NONE,
                           .group = group};
    bool own = bound && var.col >= walker->srch.first_col;
    if (own) {
        struct cy_telem first = {0};
        uint32_t idx = 0;
        CN_TRY(telem_of_col(bind, walker->srch.elems, var.col, &idx, &first));
        if (first.group != group)
            return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_VARIABLE_ALREADY_BOUND, elem.offset,
                           "a variable of a quantified group cannot stand outside its group");
    }
    if (bound && !own) {
        plan_ref lhs = 0, rhs = 0;
        CN_TRY(cy_column(bind, marker, &lhs));
        CN_TRY(cy_column(bind, var.col, &rhs));
        CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, lhs, rhs, &tel.test));
    } else if (var_ref != 0 || (rel && walk->shared && elem.op != CY_DIR_NONE) ||
               (group != 0 && group == walker->counted)) {
        tel.col = bind->ctx.n_cols++;
        CN_TRY(cy_append(bind, &walker->bindings, tel.col | (group == 0 ? PLAN_PATH_BIND_ONE : 0)));
        if (group != 0 && group == walker->counted) walker->counted = 0;
        if (var_ref == 0) { // hidden: no variable
            if (rel) CN_TRY(cy_append(bind, &walk->frame->keep[1], tel.col));
        } else if (own) {
            plan_ref lhs = 0, rhs = 0, same = 0;
            CN_TRY(cy_column(bind, var.col, &lhs));
            CN_TRY(cy_column(bind, tel.col, &rhs));
            CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, lhs, rhs, &same));
            CN_TRY(cy_and(bind, walker->srch.accept, same, &walker->srch.accept));
        } else {
            uint64_t n_vars = 0;
            CN_TRY(declare_var(bind, var_ref, kind, cy_kind_type(kind), tel.col));
            CN_TRY(plan_list_count(bind->arena, bind->ctx.vars, &n_vars));
            if (group != 0) CN_TRY(cy_get(bind, bind->ctx.vars, n_vars - 1, &tel.var));
            if (rel) CN_TRY(cy_append(bind, &walk->frame->keep[1], tel.col)); // later searches avoid them too
        }
    }
    if (labels != 0 && rel) CN_TRY(cy_labels(bind, labels, FMT_NAME_RTYPE, &tel.types));
    if (labels != 0 && !rel) {
        plan_ref column = 0, label_expr = 0, test = 0;
        CN_TRY(cy_column(bind, marker, &column));
        CN_TRY(cy_labels(bind, labels, FMT_NAME_LABEL, &label_expr));
        CN_TRY(cy_expr2(bind, PLAN_EXPR_HAS_LABELS, 0, column, label_expr, &test));
        CN_TRY(cy_and(bind, tel.test, test, &tel.test));
    }
    tel.key = tel.col != PLAN_COL_NONE ? tel.col : walker->elem_tests ? bind->ctx.n_cols++ : PLAN_COL_NONE;
    uint32_t idx = 0;
    CN_TRY(telem_add(walker, &tel, &idx, &telem_ref));
    uint32_t subject = tel.col != PLAN_COL_NONE ? tel.col : bound ? var.col : marker;
    CN_TRY(pend_search(walker, PEND_SEARCH_PROPS, props, subject, telem_ref));
    return pend_search(walker, PEND_SEARCH_WHERE, where, 0, telem_ref);
}

/* A relationship of the template, inside a group for its quantifier and one for its variable length. */
static cn_status search_rel(struct swalk *walker, plan_ref ref, uint32_t group, plan_ref quantifier)
{
    struct cy_bind *bind = walker->walk->bind;
    struct lang_ast rel;
    plan_ref range = 0;
    uint32_t outer = 0, inner = 0;
    int64_t lower = 0, upper = 0;
    CN_TRY(cy_ast(bind, ref, &rel));
    CN_TRY(cy_child(bind, &rel, 4, &range));
    if (quantifier != 0) {
        CN_TRY(group_bounds(bind, quantifier, &lower, &upper));
        CN_TRY(open_group(walker, lower, upper, group, &outer));
    }
    if (range != 0) {
        CN_TRY(length_bounds(bind, range, &lower, &upper));
        CN_TRY(open_group(walker, lower, upper, outer != 0 ? outer : group, &inner));
    }
    uint32_t elem_group = inner != 0 ? inner : outer != 0 ? outer : group;
    CN_TRY(search_element(walker, ref, elem_group));
    if (walker->elem_tests && (range != 0 || quantifier != 0)) CN_TRY(key_node(walker, elem_group));
    if (inner != 0) CN_TRY(close_group(walker, inner));
    if (outer != 0) CN_TRY(close_group(walker, outer));
    return CN_OK;
}

/* Where the template walk stands: a path's children [i, end), in the group open - 1 (0: none, for the path itself
 * or a parenthesized part without quantifier), its elements in group. */
struct tcur {
    plan_ref path;
    uint64_t i;
    uint64_t end;
    uint32_t group;
    uint32_t open;
};

static cn_status template_step(struct swalk *walker, struct tcur *cur, struct pc_stack *todo, uint32_t *depth)
{
    struct cy_bind *bind = walker->walk->bind;
    struct lang_ast path, node, inner_ast;
    plan_ref ref = 0, inner = 0, range = 0;
    if (cur->i == cur->end) {
        if (cur->open != 0) CN_TRY(close_group(walker, cur->open));
        --*depth;
        return pc_stack_pop(todo, cur);
    }
    CN_TRY(cy_ast(bind, cur->path, &path));
    CN_TRY(cy_child(bind, &path, cur->i++, &ref));
    CN_TRY(cy_ast(bind, ref, &node));
    if (node.kind == CY_AST_CLAUSE) {
        plan_ref predicate = 0, home = 0;
        struct cy_telem tel;
        CN_TRY(cy_child(bind, &node, 0, &predicate));
        if (cur->group != 0) CN_TRY(telem_get(bind, walker->srch.elems, cur->group - 1, &home, &tel));
        return pend_search(walker, PEND_SEARCH_WHERE, predicate, 0, home);
    }
    if (node.kind == CY_AST_NODE) return search_element(walker, ref, cur->group);
    if (node.kind == CY_AST_REL) return search_rel(walker, ref, cur->group, 0);
    CN_TRY(cy_child(bind, &node, 0, &inner));
    CN_TRY(cy_child(bind, &node, 1, &range));
    CN_TRY(cy_ast(bind, inner, &inner_ast));
    if (inner_ast.kind == CY_AST_REL) return search_rel(walker, inner, cur->group, range);
    struct tcur next = {.path = inner, .i = 2, .group = cur->group};
    CN_TRY(cy_count(bind, &inner_ast, &next.end));
    if (range != 0) {
        int64_t lower = 0, upper = 0;
        plan_ref last = 0;
        struct lang_ast tail;
        CN_TRY(group_bounds(bind, range, &lower, &upper));
        CN_TRY(open_group(walker, lower, upper, cur->group, &next.open));
        next.group = next.open;
        CN_TRY(cy_child(bind, &inner_ast, next.end - 1, &last));
        CN_TRY(cy_ast(bind, last, &tail));
        if (lower == 0 && tail.kind == CY_AST_CLAUSE) walker->counted = next.open;
    }
    CN_TRY(pc_stack_push(todo, cur));
    ++*depth;
    *cur = next;
    return CN_OK;
}

static cn_status search_template(struct swalk *walker, plan_ref path, uint64_t first_el, uint64_t past_el)
{
    struct pc_stack todo;
    struct tcur cur = {.path = path, .i = first_el, .end = past_el};
    uint32_t depth = 0;
    CN_TRY(pc_stack_open(&todo, walker->walk->bind->run, sizeof cur));
    cn_status status = CN_OK;
    while (status == CN_OK && (depth > 0 || cur.i < cur.end)) status = template_step(walker, &cur, &todo, &depth);
    pc_stack_close(&todo);
    return status;
}

static cn_status selector_of(struct cy_bind *bind, plan_ref selector, uint8_t *out, uint64_t *count_out)
{
    struct lang_ast sel;
    plan_ref count = 0;
    int64_t n = 1;
    CN_TRY(cy_ast(bind, selector, &sel));
    CN_TRY(cy_child(bind, &sel, 0, &count));
    if (count != 0) CN_TRY(literal_int(bind, count, &n));
    *count_out = (uint64_t)n;
    bool shortest = sel.flags & CY_SEL_SHORTEST;
    if (sel.op == CY_KW_SHORTEST || (sel.op == CY_KW_ANY && shortest && count != 0))
        *out = (sel.flags & CY_SEL_GROUP) ? PLAN_SELECT_SHORTEST_K_GROUP : PLAN_SELECT_SHORTEST_K;
    else if (sel.op == CY_KW_ANY)
        *out = shortest ? PLAN_SELECT_ANY_SHORTEST : PLAN_SELECT_ANY_K;
    else
        *out = shortest ? PLAN_SELECT_ALL_SHORTEST : PLAN_SELECT_ALL;
    return CN_OK;
}

/* The uses of the variable name under from, the declaration among them. */
static cn_status name_uses(struct cy_bind *bind, plan_ref from, plan_ref name, uint64_t *count)
{
    struct pc_stack todo;
    plan_ref item = from;
    cn_status status = CN_OK;
    *count = 0;
    CN_TRY(pc_stack_open(&todo, bind->run, sizeof item));
    status = pc_stack_push(&todo, &item);
    while (status == CN_OK && (status = pc_stack_pop(&todo, &item)) == CN_OK) {
        struct lang_ast node;
        uint64_t n = 0;
        status = cy_ast(bind, item, &node);
        if (status == CN_OK && node.kind == LANG_AST_VARIABLE) {
            plan_ref var_name = 0;
            status = cy_name(bind, &node, 0, &var_name);
            if (status == CN_OK && cy_name_equal(bind, var_name, name)) ++*count;
        }
        if (status == CN_OK) status = cy_count(bind, &node, &n);
        for (uint64_t i = 0; status == CN_OK && i < n; i++) {
            plan_ref child = 0;
            status = cy_child(bind, &node, i, &child);
            if (status == CN_OK && child != 0) status = pc_stack_push(&todo, &child);
        }
    }
    pc_stack_close(&todo);
    return status == CN_EOF ? CN_OK : status;
}
/* Whether a path variable is read: used in the statement other than as its declaration, and other than inside the
 * quantifier tests that moved onto the search. A path with no variable is not read. */
static cn_status path_read(struct walk *walk, const struct lang_ast *path, plan_ref var_ref, bool *read)
{
    struct cy_bind *bind = walk->bind;
    plan_ref decl = 0, name = 0;
    struct lang_ast var;
    uint64_t uses = 0, n_tests = 0;
    *read = false;
    if (var_ref == 0) return CN_OK;
    CN_TRY(cy_child(bind, path, 0, &decl));
    if (decl == 0) {
        *read = true;
        return CN_OK;
    }
    CN_TRY(cy_ast(bind, decl, &var));
    CN_TRY(cy_name(bind, &var, 0, &name));
    CN_TRY(name_uses(bind, bind->root, name, &uses));
    CN_TRY(plan_list_count(bind->arena, walk->tests, &n_tests));
    for (uint64_t i = 0; i < n_tests; i++) {
        plan_ref test = 0;
        struct quant q;
        bool is_quant = false;
        uint64_t inside = 0;
        CN_TRY(cy_get(bind, walk->tests, i, &test));
        CN_TRY(quant_form(bind, test, &is_quant, &q));
        if (!is_quant || !cy_name_equal(bind, q.path, name)) continue;
        CN_TRY(name_uses(bind, test, name, &inside));
        uses -= inside;
    }
    *read = uses > 1;
    return CN_OK;
}

/* Binds a property of a search's start or bound end, from its inline map, into the Filter below the search. */
static cn_status props_pend(struct swalk *walker, plan_ref props, uint32_t col, plan_ref filter)
{
    struct cy_bind *bind = walker->walk->bind;
    struct cy_pending record = {.ast = props, .target = filter, .col = col, .kind = PEND_START_PROPS};
    plan_ref pending = 0;
    CN_TRY(cy_new(bind, &record, sizeof record, &pending));
    return cy_append(bind, &walker->walk->frame->keep[0], pending);
}

static cn_status start_filter_node(struct cy_bind *bind, plan_ref *out)
{
    struct plan_filter record = {0};
    plan_ref input = 0;
    CN_TRY(cy_place(bind));
    CN_TRY(cy_source(bind, &input));
    CN_TRY(cy_node(bind, PLAN_OP_FILTER, input, &record, sizeof record, &bind->ctx.plan));
    *out = bind->ctx.plan;
    return CN_OK;
}

static cn_status path_ends(struct cy_bind *bind, plan_ref path_ref, plan_ref *start, plan_ref *end);

static cn_status split_starts(struct swalk *walker, plan_ref path_ref, plan_ref *before, plan_ref *after)
{
    struct cy_bind *bind = walker->walk->bind;
    plan_ref start = 0, end = 0;
    uint64_t n = 0;
    CN_TRY(path_ends(bind, path_ref, &start, &end));
    CN_TRY(plan_list_count(bind->arena, walker->walk->starts, &n));
    for (uint64_t i = 0; i < n; i++) {
        struct snames reads = {0};
        plan_ref ast = 0;
        uint64_t m = 0;
        bool at_start = false;
        CN_TRY(cy_get(bind, walker->walk->starts, i, &ast));
        reads.path = ast;
        CN_TRY(path_names(bind, &reads, 0));
        CN_TRY(plan_list_count(bind->arena, reads.read, &m));
        for (uint64_t j = 0; j < m && !at_start; j++) {
            uint64_t name = 0;
            CN_TRY(cy_get(bind, reads.read, j, &name));
            at_start = start != 0 && cy_name_equal(bind, name, start);
        }
        CN_TRY(cy_append(bind, at_start ? after : before, ast));
    }
    return CN_OK;
}

static cn_status start_pend(struct swalk *walker, plan_ref list, plan_ref filter)
{
    struct cy_bind *bind = walker->walk->bind;
    uint64_t n = 0;
    CN_TRY(plan_list_count(bind->arena, list, &n));
    for (uint64_t i = 0; i < n; i++) {
        plan_ref ast = 0, pending = 0;
        CN_TRY(cy_get(bind, list, i, &ast));
        struct cy_pending record = {.ast = ast, .target = filter, .kind = PEND_START};
        CN_TRY(cy_new(bind, &record, sizeof record, &pending));
        CN_TRY(cy_append(bind, &walker->walk->frame->keep[0], pending));
    }
    return CN_OK;
}

/* Whether an inline WHERE of a search's node reads that node and nothing another element of the statement's searches
 * declares, so it can go below the search. */
static cn_status node_where_below(struct walk *walk, plan_ref where, plan_ref name, bool *below)
{
    struct cy_bind *bind = walk->bind;
    struct snames reads = {.path = where};
    uint32_t subqueries = 0;
    uint64_t n_reads = 0, n_searches = 0;
    bool ok = true, at_node = false;
    *below = false;
    if (where == 0 || name == 0) return CN_OK;
    CN_TRY(cy_count_subqueries(bind, where, false, &subqueries));
    if (subqueries != 0) return CN_OK;
    CN_TRY(path_names(bind, &reads, 0));
    CN_TRY(plan_list_count(bind->arena, reads.read, &n_reads));
    CN_TRY(plan_list_count(bind->arena, walk->searches, &n_searches));
    for (uint64_t j = 0; j < n_reads && ok; j++) {
        uint64_t read = 0;
        CN_TRY(cy_get(bind, reads.read, j, &read));
        if (cy_name_equal(bind, read, name)) {
            at_node = true;
            continue;
        }
        for (uint64_t k = 0; k < n_searches && ok; k++) {
            uint64_t search_ref = 0;
            struct snames other;
            bool declared = false;
            CN_TRY(cy_get(bind, walk->searches, k, &search_ref));
            CN_TRY(cy_read(bind, search_ref, &other, sizeof other));
            CN_TRY(has_name(bind, other.declared, read, &declared));
            ok = !declared;
        }
    }
    *below = ok && at_node;
    return CN_OK;
}

/* An inline WHERE of a search's node, bound into the Filter below the search, as a start conjunct is. */
static cn_status where_pend(struct swalk *walker, plan_ref where, plan_ref filter)
{
    struct cy_bind *bind = walker->walk->bind;
    struct cy_pending record = {.ast = where, .target = filter, .kind = PEND_START};
    plan_ref pending = 0;
    CN_TRY(cy_new(bind, &record, sizeof record, &pending));
    return cy_append(bind, &walker->walk->frame->keep[0], pending);
}

static cn_status start_test(struct cy_bind *bind, plan_ref filter, plan_ref test)
{
    struct plan_node *pinned = nullptr;
    struct plan_filter record;
    plan_ref params_ref = 0;
    CN_TRY(plan_node_pin(bind->arena, filter, &pinned));
    params_ref = pinned->params;
    plan_node_unpin(bind->arena, filter);
    CN_TRY(cy_read(bind, params_ref, &record, sizeof record));
    CN_TRY(cy_and(bind, record.predicate, test, &record.predicate));
    return cy_write(bind, params_ref, &record, sizeof record);
}

/* The path from its first node to its last as one PathSearch; a first node that is a group starts at every node. */
static cn_status search_walk(struct walk *walk, plan_ref path_ref, const struct lang_ast *path, uint64_t count,
                             plan_ref var_ref, plan_ref selector)
{
    struct cy_bind *bind = walk->bind;
    struct swalk walker = {.walk = walk};
    CN_TRY(has_quant_test(bind, walk->tests, &walker.elem_tests));
    struct lang_ast head, tail;
    plan_ref first = 0, last = 0, where = 0, input = 0;
    bool bound = false;
    if (walk->mode & CY_PF_MERGE)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_CREATING_VAR_LENGTH, path->offset,
                       "a quantified path or a path selector cannot be merged");
    uint64_t paths = 0;
    walker.srch.selector = PLAN_SELECT_ALL;
    if (selector != 0) CN_TRY(selector_of(bind, selector, &walker.srch.selector, &paths));
    CN_TRY(cy_new(bind, &walker.srch, sizeof walker.srch, &walker.ref));
    CN_TRY(cy_child(bind, path, count - 1, &last));
    CN_TRY(cy_ast(bind, last, &tail));
    if (tail.kind == CY_AST_CLAUSE) {
        CN_TRY(cy_child(bind, &tail, 0, &where));
        CN_TRY(cy_child(bind, path, --count - 1, &last));
        CN_TRY(cy_ast(bind, last, &tail));
    }
    CN_TRY(cy_child(bind, path, 2, &first));
    CN_TRY(cy_ast(bind, first, &head));
    uint64_t first_el = head.kind == CY_AST_NODE ? 3 : 2;
    bool end_node = tail.kind == CY_AST_NODE && count - 1 >= first_el;
    plan_ref start_props = 0, end_props = 0, start_where = 0, end_where = 0, start_name = 0, end_name = 0;
    struct cy_var end_bound = {0};
    bool end_props_below = false, end_where_below = false, start_where_below = false;
    CN_TRY(path_ends(bind, path_ref, &start_name, &end_name));
    if (first_el == 3) {
        CN_TRY(cy_child(bind, &head, 2, &start_props));
        CN_TRY(cy_child(bind, &head, 3, &start_where));
        CN_TRY(node_where_below(walk, start_where, start_name, &start_where_below));
    }
    if (end_node) {
        plan_ref end_var = 0;
        struct lang_ast end_ast;
        bool end_found = false;
        CN_TRY(cy_child(bind, &tail, 2, &end_props));
        CN_TRY(cy_child(bind, &tail, 3, &end_where));
        if (end_name != 0) {
            CN_TRY(cy_child(bind, &tail, 0, &end_var));
            CN_TRY(cy_ast(bind, end_var, &end_ast));
            CN_TRY(cy_lookup(bind, &end_ast, &end_bound, &end_found));
        }
        end_found = end_found && !(end_bound.flags & CY_VAR_LOCAL);
        end_props_below = end_found && end_props != 0;
        CN_TRY(node_where_below(walk, end_where, end_found ? end_name : 0, &end_where_below));
    }
    plan_ref before = 0, after = 0, before_filter = 0, after_filter = 0;
    if (walk->starts != 0) CN_TRY(split_starts(&walker, path_ref, &before, &after));
    if (before != 0 || end_props_below || end_where_below) CN_TRY(start_filter_node(bind, &before_filter));
    if (first_el == 3) {
        CN_TRY(node_element(walk, first, true, &walker.srch.from_col, &bound, &walker, true, start_where_below));
    } else {
        walker.srch.from_col = bind->ctx.n_cols++;
        struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = walker.srch.from_col, .graph = bind->graph};
        CN_TRY(cy_node(bind, PLAN_OP_SCAN, bind->ctx.plan, &scan, sizeof scan, &bind->ctx.plan));
        CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_NODE_EXISTENCE));
    }
    if (after != 0 || start_props != 0 || start_where_below) CN_TRY(start_filter_node(bind, &after_filter));
    struct plan_path_search search = {.graph = bind->graph,
                                      .from_col = walker.srch.from_col,
                                      .path_col = PLAN_COL_NONE,
                                      .uniq_scope = walk->uniq};
    CN_TRY(path_mode(walk, selector, &search.mode));
    if (!(walk->mode & CY_PF_REPEATABLE)) CN_TRY(list_concat(bind, &search.bound_rels, walk->frame->keep[1]));
    walker.srch.first_col = bind->ctx.n_cols;
    if (walker.elem_tests) CN_TRY(key_node(&walker, 0));
    CN_TRY(search_template(&walker, path_ref, first_el, end_node ? count - 1 : count));
    if (search.mode == PLAN_PATH_WALK && walker.unbounded && walker.srch.selector == PLAN_SELECT_ALL)
        return endless_walk(bind, path->offset);
    if (walker.elem_tests && end_node) CN_TRY(key_node(&walker, 0));
    walker.srch.tmpl_end = bind->ctx.n_cols;
    search.to_col = bind->ctx.n_cols;
    if (end_node) {
        plan_ref end_var = 0;
        struct cy_var var;
        bool to_bound = false;
        CN_TRY(cy_child(bind, &tail, 0, &end_var));
        CN_TRY(element_var(walk, end_var, BIND_KIND_NODE, &var, &to_bound));
        CN_TRY(node_element(walk, last, false, &search.to_col, &bound, &walker, end_props_below, end_where_below));
        if (to_bound &&
            var.col >= walker.srch.first_col) { // the search binds it: a column of its own, equal at the end
            plan_ref lhs = 0, rhs = 0, same = 0;
            search.to_col = bind->ctx.n_cols++;
            CN_TRY(cy_column(bind, var.col, &lhs));
            CN_TRY(cy_column(bind, search.to_col, &rhs));
            CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, lhs, rhs, &same));
            CN_TRY(cy_and(bind, walker.srch.accept, same, &walker.srch.accept));
        } else if (to_bound) {
            search.flags = PLAN_PARAM_TO_BOUND;
        }
    } else {
        bind->ctx.n_cols++;
    }
    bool path_used = true;
    CN_TRY(path_read(walk, path, var_ref, &path_used));
    if (!path_used) var_ref = 0;
    if (var_ref != 0 || (walk->mode & CY_PF_VALUE)) search.path_col = bind->ctx.n_cols++;
    if (var_ref != 0) CN_TRY(declare_var(bind, var_ref, BIND_KIND_PATH, cy_kind_type(BIND_KIND_PATH), search.path_col));
    walker.srch.end_col = bind->ctx.n_cols;
    search.selector = walker.srch.selector;
    search.k = paths;
    search.bindings = walker.bindings;
    CN_TRY(cy_source(bind, &input));
    CN_TRY(cy_node(bind, PLAN_OP_PATH_SEARCH, input, &search, sizeof search, &bind->ctx.plan));
    CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_REL_EXISTENCE));
    CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_TYPE));
    walker.srch.node = bind->ctx.plan;
    CN_TRY(cy_write(bind, walker.ref, &walker.srch, sizeof walker.srch));
    CN_TRY(pend_search(&walker, PEND_SEARCH_PATH_WHERE, where, 0, 0));
    uint64_t n_tests = 0;
    CN_TRY(plan_list_count(bind->arena, walk->tests, &n_tests));
    for (uint64_t i = 0; i < n_tests; i++) {
        plan_ref test = 0;
        CN_TRY(cy_get(bind, walk->tests, i, &test));
        CN_TRY(test_pend(&walker, test));
    }
    if (end_props_below) CN_TRY(props_pend(&walker, end_props, end_bound.col, before_filter));
    if (end_where_below) CN_TRY(where_pend(&walker, end_where, before_filter));
    if (start_props != 0) CN_TRY(props_pend(&walker, start_props, walker.srch.from_col, after_filter));
    if (start_where_below) CN_TRY(where_pend(&walker, start_where, after_filter));
    if (before_filter != 0) CN_TRY(start_pend(&walker, before, before_filter));
    if (after_filter != 0) CN_TRY(start_pend(&walker, after, after_filter));
    CN_TRY(pend_search(&walker, PEND_SEARCH, 0, 0, 0));
    return list_concat(bind, &walk->frame->keep[0], walker.after);
}

/* Automaton */

/* A group being unrolled: its next copy, the state its optional copies skip to, the state its loop returns to. */
struct gframe {
    uint32_t open;
    uint32_t close;
    int64_t lower;
    int64_t upper;
    int64_t done;
    uint32_t skip;
    uint32_t entry;
    bool loop;
    uint8_t pad[7];
};

struct abuild {
    struct cy_bind *bind;
    const struct cy_search *srch;
    struct plan_path_search *params;
    struct pc_stack todo;
    struct gframe grp;
    uint64_t i;
    uint32_t state;
    uint32_t n_states;
};

static cn_status move_add(struct abuild *bld, uint32_t dest, const struct cy_telem *tel)
{
    struct plan_path_transition step = {.from_state = bld->state, .to_state = dest};
    plan_ref ref = 0;
    if (tel != nullptr) {
        step.direction = tel->kind == T_REL ? tel->direction : 0;
        step.types = tel->types;
        step.row_predicate = tel->test;
        uint32_t binding = 0;
        uint64_t count = 0;
        CN_TRY(plan_list_count(bld->bind->arena, bld->params->bindings, &count));
        for (uint64_t i = 0; i < count && binding == 0 && tel->col != PLAN_COL_NONE; i++) {
            uint64_t entry = 0;
            CN_TRY(cy_get(bld->bind, bld->params->bindings, i, &entry));
            if ((uint32_t)entry == tel->col) binding = (uint32_t)i + 1; // key columns sit between the bindings'
        }
        if (tel->kind == T_REL) step.rel_binding = binding;
        if (tel->kind == T_NODE && binding != 0) CN_TRY(cy_append(bld->bind, &step.node_bindings, binding));
    }
    CN_TRY(cy_new(bld->bind, &step, sizeof step, &ref));
    CN_TRY(cy_append(bld->bind, &bld->params->transitions, ref));
    bld->state = dest;
    return CN_OK;
}

/* A copy of the group b->g starts with the move that takes its position when the group has one (group_mark). */
static cn_status copy_start(struct abuild *bld)
{
    struct cy_telem open;
    plan_ref ref = 0;
    bld->i = bld->grp.open + 1;
    CN_TRY(telem_get(bld->bind, bld->srch->elems, bld->grp.open, &ref, &open));
    if (open.col == PLAN_COL_NONE) return CN_OK;
    const struct cy_telem mark = {.kind = T_NODE, .col = open.col};
    return move_add(bld, bld->n_states++, &mark);
}

/* Starts the next copy of the group b->g, or leaves it: lower copies, then optional ones that may skip to the end,
 * or one that loops for no upper bound. */
static cn_status group_next(struct abuild *bld)
{
    struct gframe *grp = &bld->grp;
    if (grp->done < grp->lower && (grp->upper < 0 || grp->lower <= grp->upper)) return copy_start(bld);
    if (grp->upper < 0 && !grp->loop) {
        grp->loop = true;
        grp->entry = bld->state;
        return copy_start(bld);
    }
    if (grp->done < grp->upper && grp->lower <= grp->upper) {
        if (grp->skip == UINT32_MAX) grp->skip = bld->n_states++;
        uint32_t idx = bld->state;
        CN_TRY(move_add(bld, grp->skip, nullptr));
        bld->state = idx;
        return copy_start(bld);
    }
    if (grp->upper >= 0 && grp->lower > grp->upper)
        bld->state = bld->n_states++; // no repetition count fits: unreachable
    if (grp->skip != UINT32_MAX) CN_TRY(move_add(bld, grp->skip, nullptr));
    bld->i = grp->close + 1;
    return pc_stack_pop(&bld->todo, grp);
}

static cn_status automaton_step(struct abuild *bld)
{
    struct cy_telem tel;
    plan_ref ref = 0;
    CN_TRY(telem_get(bld->bind, bld->srch->elems, bld->i, &ref, &tel));
    if (tel.kind == T_OPEN) {
        // A single repeated hop can count distance in the search instead of allocating a state per hop.
        if (bld->i == 0 && tel.close == 2 && (tel.upper > 1 || tel.lower > 1)) {
            uint64_t count = 0;
            CN_TRY(plan_list_count(bld->bind->arena, bld->srch->elems, &count));
            if (count == 3 && (tel.upper < 0 || tel.lower <= tel.upper)) {
                bld->params->max_hops = tel.upper < 0 ? 0 : (uint64_t)tel.upper;
                if (tel.lower > 1) {
                    bld->params->min_hops = (uint64_t)tel.lower;
                    tel.lower = 0;
                }
                tel.upper = -1;
            }
        }
        CN_TRY(pc_stack_push(&bld->todo, &bld->grp));
        bld->grp = (struct gframe){
            .open = (uint32_t)bld->i, .close = tel.close, .lower = tel.lower, .upper = tel.upper, .skip = UINT32_MAX};
        return group_next(bld);
    }
    if (tel.kind == T_CLOSE) {
        bld->grp.done++;
        if (!bld->grp.loop) return group_next(bld);
        CN_TRY(move_add(bld, bld->grp.entry, nullptr));
        bld->i = bld->grp.close + 1;
        return pc_stack_pop(&bld->todo, &bld->grp);
    }
    bld->i++;
    if (tel.kind == T_NODE && tel.test == 0 && tel.col == PLAN_COL_NONE) return CN_OK;
    return move_add(bld, bld->n_states++, &tel);
}

/* The home group of a test of target, an element or a group of the template (0: none). */
static cn_status home_group(struct cy_bind *bind, plan_ref elems, plan_ref target, uint32_t *home_at,
                            struct cy_telem *home, uint32_t *group)
{
    *home_at = UINT32_MAX;
    *group = 0;
    if (target != 0) CN_TRY(telem_of_ref(bind, elems, target, home_at, home));
    if (*home_at != UINT32_MAX) *group = home->kind == T_OPEN ? *home_at + 1 : home->group;
    return CN_OK;
}

/* Types the group variables for a test of target: in its group and the groups around it each is its current element,
 * elsewhere (and after the search, target 0) the list of its elements in path order. */
static cn_status search_types(struct cy_bind *bind, plan_ref search_ref, plan_ref target)
{
    struct cy_search srch;
    struct cy_telem home = {0};
    uint64_t count = 0;
    uint32_t home_at = 0, group = 0;
    CN_TRY(cy_read(bind, search_ref, &srch, sizeof srch));
    CN_TRY(home_group(bind, srch.elems, target, &home_at, &home, &group));
    CN_TRY(plan_list_count(bind->arena, srch.elems, &count));
    for (uint64_t i = 0; i < count; i++) {
        struct cy_telem tel;
        struct cy_var var;
        plan_ref ref = 0;
        bool one = false;
        CN_TRY(telem_get(bind, srch.elems, i, &ref, &tel));
        if (tel.var == 0) continue;
        CN_TRY(group_inside(bind, srch.elems, group, tel.group, &one));
        uint8_t kind = tel.kind == T_REL ? BIND_KIND_RELATIONSHIP : BIND_KIND_NODE;
        one |= tel.group == group;
        CN_TRY(cy_read(bind, tel.var, &var, sizeof var));
        var.type = one ? cy_kind_type(kind) : (struct cy_type){CY_BIT(FMT_TAG_LIST), cy_kind_type(kind).tags};
        var.kind = one ? kind : BIND_KIND_VALUE;
        CN_TRY(cy_write(bind, tel.var, &var, sizeof var));
    }
    return CN_OK;
}

/* The variables a search declares, between its tests' locals and its columns. */
static cn_status search_vars(struct cy_bind *bind, const struct cy_search *srch, bool to_locals)
{
    uint64_t count = 0;
    uint32_t n_slots = srch->end_col - srch->first_col;
    uint32_t from = to_locals ? srch->first_col : srch->slot0, dest = to_locals ? srch->slot0 : srch->first_col;
    CN_TRY(plan_list_count(bind->arena, bind->ctx.vars, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t ref = 0;
        struct cy_var var;
        CN_TRY(cy_get(bind, bind->ctx.vars, i, &ref));
        CN_TRY(cy_read(bind, ref, &var, sizeof var));
        if (((var.flags & CY_VAR_LOCAL) != 0) == to_locals || var.col < from || var.col - from >= n_slots) continue;
        var.col = dest + var.col - from;
        var.flags ^= CY_VAR_LOCAL;
        CN_TRY(cy_write(bind, ref, &var, sizeof var));
    }
    return CN_OK;
}

/* While a search's tests bind, the variables it declares are locals and the row ends before them, so a subquery in a
 * test runs inline in the search with the input row and imports the elements it reads. */
static cn_status tests_open(struct cy_bind *bind, plan_ref search_ref)
{
    struct cy_search srch;
    CN_TRY(cy_read(bind, search_ref, &srch, sizeof srch));
    if (srch.open) return CN_OK;
    srch.open = 1;
    srch.slot0 = bind->ctx.locals;
    srch.saved_cols = bind->ctx.n_cols;
    CN_TRY(search_vars(bind, &srch, true));
    bind->ctx.locals = (uint16_t)(bind->ctx.locals + srch.end_col - srch.first_col);
    bind->ctx.n_cols = srch.first_col;
    bind->ctx.search_tests = 1;
    return cy_write(bind, search_ref, &srch, sizeof srch);
}

/* The tests are bound: the variables are columns again, and the inline sub-plans follow the search's input. */
static cn_status tests_close(struct cy_bind *bind, struct cy_search *srch)
{
    uint64_t count = 0;
    if (!srch->open) return CN_OK;
    srch->open = 0;
    CN_TRY(search_vars(bind, srch, false));
    bind->ctx.locals = srch->slot0;
    bind->ctx.n_cols = srch->saved_cols;
    bind->ctx.search_tests = 0;
    CN_TRY(plan_list_count(bind->arena, bind->ctx.inline_exprs, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t ref = 0, plan = 0;
        struct plan_expr sub;
        CN_TRY(cy_get(bind, bind->ctx.inline_exprs, i, &ref));
        CN_TRY(cy_get(bind, bind->ctx.inline_plans, i, &plan));
        CN_TRY(cy_read(bind, ref, &sub, sizeof sub));
        sub.arg = 1 + i;
        CN_TRY(cy_write(bind, ref, &sub, sizeof sub));
        CN_TRY(plan_node_child_add(bind->arena, srch->node, plan));
    }
    bind->ctx.inline_plans = bind->ctx.inline_exprs = 0;
    return CN_OK;
}

/* Builds the transitions of the search once its tests are bound. */
static cn_status search_finish(struct cy_bind *bind, plan_ref search_ref)
{
    struct cy_search srch;
    struct plan_path_search params;
    struct plan_node *pinned = nullptr;
    uint64_t count = 0;
    CN_TRY(cy_read(bind, search_ref, &srch, sizeof srch));
    CN_TRY(tests_close(bind, &srch));
    CN_TRY(cy_write(bind, search_ref, &srch, sizeof srch));
    CN_TRY(search_types(bind, search_ref, 0));
    CN_TRY(plan_node_pin(bind->arena, srch.node, &pinned));
    plan_ref params_ref = pinned->params;
    plan_node_unpin(bind->arena, srch.node);
    CN_TRY(cy_read(bind, params_ref, &params, sizeof params));
    CN_TRY(plan_list_count(bind->arena, srch.elems, &count));
    struct abuild bld = {.bind = bind, .srch = &srch, .params = &params, .n_states = 1};
    CN_TRY(pc_stack_open(&bld.todo, bind->run, sizeof bld.grp));
    cn_status status = CN_OK;
    while (status == CN_OK && bld.i < count) status = automaton_step(&bld);
    pc_stack_close(&bld.todo);
    CN_TRY(status);
    CN_TRY(cy_append(bind, &params.accepting, bld.state));
    params.predicate = srch.accept;
    CN_TRY(cy_write(bind, params_ref, &params, sizeof params));
    CN_TRY(cy_effect(bind, srch.node, false, PLAN_EFFECT_PROP_KEY));
    return cy_effect(bind, srch.node, false, PLAN_EFFECT_LABEL);
}

/* Routing the tests */

/* What an expression reads of a search: its template columns, its end node or path (late), columns after it, a
 * subquery, its first node. */
struct reads {
    plan_ref cols;
    bool late;
    bool after; /* a search walked after it */
};

/* Queues the children of expr, an inline subquery's values among them. */
static cn_status queue_children(struct cy_bind *bind, const struct plan_expr *expr, plan_ref *queue, uint64_t *count)
{
    for (uint32_t j = 0; j < expr->child_count; j++) {
        plan_ref child = 0;
        CN_TRY(cy_get(bind, expr->children, j, &child));
        if (child != 0) CN_TRY(cy_append(bind, queue, child));
    }
    return plan_list_count(bind->arena, *queue, count);
}

static cn_status reads_of(struct cy_bind *bind, plan_ref root, const struct cy_search *srch, struct reads *out)
{
    plan_ref queue = 0;
    uint64_t count = 1;
    *out = (struct reads){0};
    CN_TRY(cy_append(bind, &queue, root));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_read(bind, ref, &expr, sizeof expr));
        uint64_t col = expr.arg;
        if (expr.kind == PLAN_EXPR_COLUMN && col < PLAN_PATH_COL_REL) {
            out->after |= col >= srch->end_col;
            out->late |= col >= srch->tmpl_end && col < srch->end_col;
            if (col >= srch->first_col && col < srch->tmpl_end) CN_TRY(cy_append(bind, &out->cols, col));
        }
        CN_TRY(queue_children(bind, &expr, &queue, &count));
    }
    return CN_OK;
}

/* Rewrites the expression under root in place: columns from[k] read to[k]; with wrap, the expression moves into a
 * quantifier over the local at slot, the locals at slot and above moving one deeper, and the columns of the group read
 * their element at the index the local gives; with record_cols, the local is a record: the index, then the value of
 * each of record_cols. */
struct remap {
    uint32_t from[3];
    uint32_t to[3];
    uint32_t n;
    uint32_t slot;
    bool wrap;
    plan_ref group_cols;
    plan_ref record_cols;
};

static cn_status list_index(struct cy_bind *bind, plan_ref list, uint64_t item, uint64_t *at)
{
    uint64_t count = 0;
    *at = UINT64_MAX;
    CN_TRY(plan_list_count(bind->arena, list, &count));
    for (uint64_t i = 0; i < count && *at == UINT64_MAX; i++) {
        uint64_t have = 0;
        CN_TRY(cy_get(bind, list, i, &have));
        if (have == item) *at = i;
    }
    return CN_OK;
}

static cn_status record_index(struct cy_bind *bind, plan_ref record, plan_ref *out)
{
    plan_ref zero = 0;
    CN_TRY(cy_int(bind, 0, &zero));
    return cy_expr2(bind, PLAN_EXPR_INDEX, 0, record, zero, out);
}

static cn_status remap_expr(struct cy_bind *bind, plan_ref root, const struct remap *map)
{
    plan_ref queue = 0;
    uint64_t count = 1;
    CN_TRY(cy_append(bind, &queue, root));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        bool in_group = false;
        uint64_t field = UINT64_MAX;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_read(bind, ref, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_COLUMN) {
            for (uint32_t k = 0; k < map->n; k++)
                if (expr.arg == map->from[k]) expr.arg = map->to[k];
            if (map->group_cols != 0) CN_TRY(in_list(bind, map->group_cols, expr.arg, &in_group));
            if (map->record_cols != 0) CN_TRY(list_index(bind, map->record_cols, expr.arg, &field));
        }
        if (expr.kind == PLAN_EXPR_LOCAL && map->wrap && expr.arg >= map->slot) expr.arg++;
        if (in_group || field != UINT64_MAX) {
            plan_ref list = 0, at = 0;
            CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, map->slot, 0, &at));
            if (field != UINT64_MAX) {
                list = at;
                CN_TRY(cy_int(bind, (int64_t)field + 1, &at));
            } else {
                CN_TRY(cy_column(bind, (uint32_t)expr.arg, &list));
                if (map->record_cols != 0) CN_TRY(record_index(bind, at, &at));
            }
            expr = (struct plan_expr){.kind = PLAN_EXPR_INDEX, .type = expr.type};
            CN_TRY(cy_write(bind, ref, &expr, sizeof expr));
            CN_TRY(cy_expr_add(bind, ref, list));
            CN_TRY(cy_expr_add(bind, ref, at));
            continue;
        }
        CN_TRY(cy_write(bind, ref, &expr, sizeof expr));
        CN_TRY(queue_children(bind, &expr, &queue, &count));
    }
    return CN_OK;
}

static uint32_t marker_of(const struct cy_telem *tel)
{
    return tel->kind == T_REL ? PLAN_PATH_COL_REL : PLAN_PATH_COL_TO;
}

/* The move that can test an expression of the template element at home that reads the template columns cols: home's
 * own when it reads no other element, else a relationship of home's group whose ends are the others (*at UINT32_MAX
 * when none). */
static cn_status one_move(struct cy_bind *bind, const struct cy_search *srch, uint32_t home_at, plan_ref cols,
                          uint32_t *idx, struct remap *map)
{
    struct cy_telem home, tel;
    plan_ref ref = 0;
    uint64_t n_cols = 0, count = 0;
    *idx = UINT32_MAX;
    CN_TRY(telem_get(bind, srch->elems, home_at, &ref, &home));
    CN_TRY(plan_list_count(bind->arena, cols, &n_cols));
    CN_TRY(plan_list_count(bind->arena, srch->elems, &count));
    uint32_t group = home.kind == T_OPEN ? home_at + 1 : home.group;
    for (uint64_t i = 0; i < count && *idx == UINT32_MAX; i++) {
        CN_TRY(telem_get(bind, srch->elems, i, &ref, &tel));
        bool own = i == home_at && home.kind != T_OPEN;
        bool first = home.kind == T_OPEN && n_cols == 0 && i > home_at && (tel.kind == T_NODE || tel.kind == T_REL);
        if (!own && !first && (tel.kind != T_REL || tel.group != group)) continue;
        *map = (struct remap){.from = {tel.key}, .to = {marker_of(&tel)}, .n = 1};
        for (uint64_t next = i - 1; tel.kind == T_REL && !own && next != i + 3; next += 2) {
            struct cy_telem end;
            if (next >= count) continue; // i - 1 wraps for i 0
            CN_TRY(telem_get(bind, srch->elems, next, &ref, &end));
            if (end.kind != T_NODE || end.key == PLAN_COL_NONE) continue;
            map->from[map->n] = end.key;
            map->to[map->n++] = next < i ? PLAN_PATH_COL_FROM : PLAN_PATH_COL_TO;
        }
        bool fits = true;
        for (uint64_t j = 0; j < n_cols && fits; j++) {
            uint64_t col = 0;
            CN_TRY(cy_get(bind, cols, j, &col));
            fits = false;
            for (uint32_t k = 0; k < map->n; k++) fits |= map->from[k] == col;
        }
        if (fits || first) *idx = (uint32_t)i;
    }
    return CN_OK;
}

/* A test of a group that reads none of its elements holds vacuously when the group repeats zero times: *col gets a
 * list of the group to count them, its positions when it holds only other groups, or *once is set when the group
 * repeats at least once. */
static cn_status group_list(struct cy_bind *bind, plan_ref elems, uint32_t group, uint64_t *col, bool *once)
{
    struct cy_telem tel;
    plan_ref ref = 0;
    uint64_t count = 0;
    CN_TRY(telem_get(bind, elems, group - 1, &ref, &tel));
    *once = tel.lower > 0;
    *col = tel.col;
    CN_TRY(plan_list_count(bind->arena, elems, &count));
    for (uint64_t i = group; i < count && !*once; i++) {
        CN_TRY(telem_get(bind, elems, i, &ref, &tel));
        if (tel.group != group || tel.col == PLAN_COL_NONE || tel.kind == T_OPEN || tel.kind == T_CLOSE) continue;
        *col = tel.col;
        return CN_OK;
    }
    return CN_OK;
}

/* range(0, size(list) - 1) over the list in col. */
static cn_status indices(struct cy_bind *bind, uint64_t pos, uint32_t col, plan_ref *out)
{
    plan_ref args[2] = {0}, list = 0, size = 0, one = 0;
    CN_TRY(cy_column(bind, col, &list));
    CN_TRY(cy_call(bind, pos, "size", &list, 1, true, &size));
    CN_TRY(cy_int(bind, 1, &one));
    CN_TRY(cy_int(bind, 0, &args[0]));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_ARITH, PLAN_ARITH_SUB, size, one, &args[1]));
    return cy_call(bind, pos, "range", args, 2, true, out);
}

static cn_status list_of(struct cy_bind *bind, plan_ref list, plan_ref filter, plan_ref value, plan_ref *out)
{
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_COMPREHENSION, PLAN_COMPREHEND_LIST, 0, 0, out));
    CN_TRY(cy_expr_add(bind, *out, list));
    CN_TRY(cy_expr_add(bind, *out, filter));
    return cy_expr_add(bind, *out, value);
}

/* The element of the list in col at the index the local at slot gives. */
static cn_status at_local(struct cy_bind *bind, uint32_t col, uint32_t slot, plan_ref *out)
{
    plan_ref list = 0, local = 0;
    CN_TRY(cy_column(bind, col, &list));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, slot, 0, &local));
    return cy_expr2(bind, PLAN_EXPR_INDEX, 0, list, local, out);
}

/* Which repetition of the group whose starts are in marks holds the position at: size([q IN marks WHERE q < at]) - 1,
 * q the local at slot. */
static cn_status rep_of(struct cy_bind *bind, uint64_t pos, uint32_t marks, plan_ref at, uint32_t slot, plan_ref *out)
{
    plan_ref list = 0, local = 0, test = 0, before = 0, size = 0, one = 0;
    CN_TRY(cy_column(bind, marks, &list));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, slot, 0, &local));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_LT, local, at, &test));
    CN_TRY(list_of(bind, list, test, 0, &before));
    CN_TRY(cy_call(bind, pos, "size", &before, 1, true, &size));
    CN_TRY(cy_int(bind, 1, &one));
    return cy_expr2(bind, PLAN_EXPR_ARITH, PLAN_ARITH_SUB, size, one, out);
}

/* The positions of group's repetitions (group_mark). */
static cn_status marks_of(struct cy_bind *bind, plan_ref elems, uint32_t group, uint32_t *col)
{
    struct cy_telem open;
    plan_ref ref = 0;
    CN_TRY(telem_get(bind, elems, group - 1, &ref, &open));
    *col = open.col;
    return CN_OK;
}

/* What a test of group home, at the repetition the local at slot counts, reads of col, an element of group other:
 * around home, the element of the repetition of other that holds it; else the list of col's elements in the
 * repetition of common, the innermost group around both, that holds it (common is home when other is nested in it).
 */
static cn_status nest_value(struct cy_bind *bind, uint64_t pos, plan_ref telems, uint32_t home, uint32_t other,
                            uint32_t common, uint32_t col, uint32_t slot, plan_ref *out)
{
    plan_ref elems = 0, start = 0, rep = 0, want = 0;
    uint32_t home_marks = 0, other_marks = 0, common_marks = 0;
    CN_TRY(marks_of(bind, telems, home, &home_marks));
    CN_TRY(marks_of(bind, telems, other, &other_marks));
    CN_TRY(cy_column(bind, col, &elems));
    if (common == 0) {
        CN_TRY(at_local(bind, home_marks, slot, &start));
        CN_TRY(rep_of(bind, pos, other_marks, start, slot + 1, &rep));
        return cy_expr2(bind, PLAN_EXPR_INDEX, 0, elems, rep, out);
    }
    CN_TRY(marks_of(bind, telems, common, &common_marks));
    if (common == home) {
        CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, slot, 0, &want));
    } else {
        CN_TRY(at_local(bind, home_marks, slot, &start));
        CN_TRY(rep_of(bind, pos, common_marks, start, slot + 2, &want));
    }
    plan_ref reps = 0, test = 0, local = 0, value = 0;
    CN_TRY(indices(bind, pos, other_marks, &reps));
    CN_TRY(at_local(bind, other_marks, slot + 1, &start));
    CN_TRY(rep_of(bind, pos, common_marks, start, slot + 2, &rep));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, rep, want, &test));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, slot + 1, 0, &local));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_INDEX, 0, elems, local, &value));
    return list_of(bind, reps, test, value, out);
}

/* The innermost group around both a and b, a itself when b lies in it; 0 for none. */
static cn_status common_group(struct cy_bind *bind, plan_ref elems, uint32_t a, uint32_t b, uint32_t *out)
{
    bool inside = false;
    for (*out = a; *out != 0; *out = inside ? *out : 0) {
        struct cy_telem open;
        plan_ref ref = 0;
        CN_TRY(group_inside(bind, elems, b, *out, &inside));
        if (inside) return CN_OK;
        CN_TRY(telem_get(bind, elems, *out - 1, &ref, &open));
        *out = open.group;
        inside = *out != 0;
    }
    return CN_OK;
}

/* A test inside a group whose elements are not all on one move: at the end, over the lists, for every repetition
 * (all(i IN range(0, size(list) - 1) WHERE test with each element of the group read at i)). A group that shares an
 * outer group with the test's is read at that repetition through a record per repetition (nest_value); another group
 * stands for its whole list. */
static cn_status per_repetition(struct cy_bind *bind, const struct cy_search *srch, uint32_t group, plan_ref cols,
                                uint64_t pos, plan_ref *expr)
{
    struct remap map = {.slot = srch->slot0, .wrap = true};
    struct cy_telem home;
    plan_ref ref = 0, record = 0, list = 0;
    uint64_t n_cols = 0, col = 0;
    CN_TRY(telem_get(bind, srch->elems, group - 1, &ref, &home));
    CN_TRY(plan_list_count(bind->arena, cols, &n_cols));
    for (uint64_t i = 0; i < n_cols; i++) {
        struct cy_telem tel = {0};
        uint32_t idx = 0, common = 0;
        bool around = false;
        plan_ref value = 0;
        CN_TRY(cy_get(bind, cols, i, &col));
        CN_TRY(telem_of_col(bind, srch->elems, col, &idx, &tel));
        if (tel.group == group) {
            CN_TRY(cy_append(bind, &map.group_cols, col));
            continue;
        }
        CN_TRY(group_inside(bind, srch->elems, group, tel.group, &around));
        if (!around && tel.group != 0) CN_TRY(common_group(bind, srch->elems, group, tel.group, &common));
        if (!around && common == 0) continue;
        if (record == 0) {
            CN_TRY(cy_expr_new(bind, PLAN_EXPR_LIST, 0, 0, 0, &record));
            CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, map.slot, 0, &value));
            CN_TRY(cy_expr_add(bind, record, value));
        }
        CN_TRY(nest_value(bind, pos, srch->elems, group, tel.group, common, (uint32_t)col, map.slot, &value));
        CN_TRY(cy_expr_add(bind, record, value));
        CN_TRY(cy_append(bind, &map.record_cols, col));
    }
    if (record != 0) {
        CN_TRY(indices(bind, pos, home.col, &list));
        CN_TRY(list_of(bind, list, 0, record, &list));
    } else {
        bool once = false;
        if (map.group_cols != 0) CN_TRY(cy_get(bind, map.group_cols, 0, &col));
        if (map.group_cols == 0) CN_TRY(group_list(bind, srch->elems, group, &col, &once));
        if (once) return CN_OK;
        CN_TRY(indices(bind, pos, (uint32_t)col, &list));
    }
    CN_TRY(remap_expr(bind, *expr, &map));
    return cy_expr2(bind, PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, list, *expr, expr);
}

/* A test bound while the search's variables were locals reads them as their columns again; its own locals move back
 * below them. */
static cn_status columns_back(struct cy_bind *bind, plan_ref root, const struct cy_search *srch)
{
    uint32_t n_slots = srch->end_col - srch->first_col;
    plan_ref queue = 0;
    uint64_t count = 1;
    CN_TRY(cy_append(bind, &queue, root));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_read(bind, ref, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_LOCAL && expr.arg >= srch->slot0 + n_slots) {
            expr.arg -= n_slots;
        } else if (expr.kind == PLAN_EXPR_LOCAL && expr.arg >= srch->slot0) {
            expr.kind = PLAN_EXPR_COLUMN;
            expr.arg = srch->first_col + expr.arg - srch->slot0;
        }
        CN_TRY(cy_write(bind, ref, &expr, sizeof expr));
        CN_TRY(queue_children(bind, &expr, &queue, &count));
    }
    return CN_OK;
}

/* A test with a subquery that filters the paths after the search: a Project after it computes the test, holding the
 * sub-plans the test's subqueries took; the other tests' stay with the search. */
static cn_status hoist_test(struct cy_bind *bind, plan_ref *expr)
{
    plan_ref queue = 0, mine_plans = 0, mine_exprs = 0, keep_plans = 0, keep_exprs = 0;
    uint64_t count = 1, n_inline = 0;
    CN_TRY(cy_append(bind, &queue, *expr));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_expr node;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_read(bind, ref, &node, sizeof node));
        CN_TRY(queue_children(bind, &node, &queue, &count));
    }
    CN_TRY(plan_list_count(bind->arena, bind->ctx.inline_exprs, &n_inline));
    for (uint64_t i = 0; i < n_inline; i++) {
        uint64_t sub = 0, plan = 0;
        bool mine = false;
        CN_TRY(cy_get(bind, bind->ctx.inline_exprs, i, &sub));
        CN_TRY(cy_get(bind, bind->ctx.inline_plans, i, &plan));
        CN_TRY(in_list(bind, queue, sub, &mine));
        CN_TRY(cy_append(bind, mine ? &mine_exprs : &keep_exprs, sub));
        CN_TRY(cy_append(bind, mine ? &mine_plans : &keep_plans, plan));
    }
    const uint16_t locals = bind->ctx.locals;
    bool hoisted = false;
    bind->ctx.inline_exprs = mine_exprs;
    bind->ctx.inline_plans = mine_plans;
    bind->ctx.locals = 0;
    const cn_status status = cy_inline_hoist(bind, expr, &hoisted);
    bind->ctx.locals = locals;
    bind->ctx.inline_exprs = keep_exprs;
    bind->ctx.inline_plans = keep_plans;
    return status;
}

/* A bound test of a search element, group or path: on one move when it can be, else on each path reaching the end. */
static cn_status search_test(struct cy_bind *bind, struct cy_bind_frame *frame, const struct cy_pending *pending,
                             uint64_t pos, plan_ref expr)
{
    struct cy_search srch;
    struct cy_telem home = {0};
    struct reads reads;
    plan_ref ref = 0;
    uint32_t home_at = UINT32_MAX, idx = UINT32_MAX, group = 0, subqueries = 0;
    CN_TRY(cy_read(bind, pending->search, &srch, sizeof srch));
    CN_TRY(columns_back(bind, expr, &srch));
    CN_TRY(reads_of(bind, expr, &srch, &reads));
    CN_TRY(home_group(bind, srch.elems, pending->target, &home_at, &home, &group));
    if (pending->ast != 0) CN_TRY(cy_count_subqueries(bind, pending->ast, false, &subqueries));
    struct remap map = {0};
    if (!reads.late && !reads.after && subqueries == 0 && home_at != UINT32_MAX)
        CN_TRY(one_move(bind, &srch, home_at, reads.cols, &idx, &map));
    if (idx != UINT32_MAX) {
        struct cy_telem tel;
        CN_TRY(remap_expr(bind, expr, &map));
        CN_TRY(telem_get(bind, srch.elems, idx, &ref, &tel));
        CN_TRY(cy_and(bind, tel.test, expr, &tel.test));
        return cy_write(bind, ref, &tel, sizeof tel);
    }
    if (group != 0) CN_TRY(per_repetition(bind, &srch, group, reads.cols, pos, &expr));
    // With a selector the test holds before it picks paths: its subqueries run in the search, on each path it accepts.
    bool after = reads.after || (subqueries != 0 && srch.selector == PLAN_SELECT_ALL);
    if (subqueries != 0 && after) CN_TRY(hoist_test(bind, &expr));
    if (after) return and_predicate(bind, frame, expr); // over the lists, after the searches
    CN_TRY(cy_and(bind, srch.accept, expr, &srch.accept));
    return cy_write(bind, pending->search, &srch, sizeof srch);
}

static cn_status path_ends(struct cy_bind *bind, plan_ref path_ref, plan_ref *start, plan_ref *end);

static cn_status where_starts(struct cy_bind *bind, plan_ref where, plan_ref path_ref, bool *out)
{
    plan_ref queue = 0;
    uint64_t count = 1;
    struct snames declared = {.path = path_ref};
    *out = false;
    CN_TRY(path_names(bind, &declared, 1));
    CN_TRY(cy_append(bind, &queue, where));
    for (uint64_t i = 0; i < count && !*out; i++) {
        plan_ref ref = 0, start = 0, end = 0;
        struct lang_ast node;
        struct snames reads = {.path = 0};
        uint32_t subqueries = 0;
        uint64_t n_reads = 0;
        bool ok = true, at_start = false, at_end = false;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_ast(bind, ref, &node));
        if (node.kind == LANG_AST_BINARY && node.op == CY_KW_AND) {
            for (uint64_t side = 0; side < 2; side++) {
                plan_ref part = 0;
                CN_TRY(cy_child(bind, &node, side, &part));
                CN_TRY(cy_append(bind, &queue, part));
            }
            count += 2;
            continue;
        }
        CN_TRY(cy_count_subqueries(bind, ref, false, &subqueries));
        if (subqueries != 0) continue;
        CN_TRY(path_ends(bind, path_ref, &start, &end));
        reads.path = ref;
        CN_TRY(path_names(bind, &reads, 0));
        CN_TRY(plan_list_count(bind->arena, reads.read, &n_reads));
        for (uint64_t j = 0; j < n_reads && ok; j++) {
            uint64_t name = 0;
            bool own = false;
            CN_TRY(cy_get(bind, reads.read, j, &name));
            if (start != 0 && cy_name_equal(bind, name, start)) {
                at_start = true;
                continue;
            }
            if (end != 0 && cy_name_equal(bind, name, end)) {
                at_end = true;
                continue;
            }
            CN_TRY(has_name(bind, declared.declared, name, &own));
            ok = !own;
        }
        if (ok && at_start != at_end) *out = true;
    }
    return CN_OK;
}

static cn_status where_quantifies(struct cy_bind *bind, plan_ref where, plan_ref name, bool *out)
{
    plan_ref queue = 0;
    uint64_t count = 1;
    *out = false;
    CN_TRY(cy_append(bind, &queue, where));
    for (uint64_t i = 0; i < count && !*out; i++) {
        plan_ref ref = 0;
        struct lang_ast node;
        struct quant q;
        bool is_quant = false;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_ast(bind, ref, &node));
        if (node.kind == LANG_AST_BINARY && node.op == CY_KW_AND) {
            for (uint64_t side = 0; side < 2; side++) {
                plan_ref part = 0;
                CN_TRY(cy_child(bind, &node, side, &part));
                CN_TRY(cy_append(bind, &queue, part));
            }
            count += 2;
            continue;
        }
        CN_TRY(quant_form(bind, ref, &is_quant, &q));
        if (is_quant && cy_name_equal(bind, q.path, name)) *out = true;
    }
    return CN_OK;
}

/* A search, not an Expand, so that the quantifier tests reach its moves. */
static cn_status quantified_path(struct cy_bind *bind, plan_ref path_ref, plan_ref where, bool *out)
{
    struct lang_ast path, var;
    plan_ref var_ref = 0, name = 0;
    uint64_t count = 0;
    bool varlen = false;
    *out = false;
    if (where == 0) return CN_OK;
    CN_TRY(cy_ast(bind, path_ref, &path));
    CN_TRY(cy_count(bind, &path, &count));
    CN_TRY(cy_child(bind, &path, 0, &var_ref));
    if (var_ref != 0) {
        CN_TRY(cy_ast(bind, var_ref, &var));
        CN_TRY(cy_name(bind, &var, 0, &name));
    }
    for (uint64_t i = 3; i < count && !varlen; i += 2) {
        plan_ref rel_ref = 0, range = 0;
        struct lang_ast rel;
        CN_TRY(cy_child(bind, &path, i, &rel_ref));
        CN_TRY(cy_ast(bind, rel_ref, &rel));
        if (rel.kind != CY_AST_REL) continue;
        CN_TRY(cy_child(bind, &rel, 4, &range));
        varlen = range != 0;
    }
    if (!varlen) return CN_OK;
    if (var_ref != 0) CN_TRY(where_quantifies(bind, where, name, out));
    if (!*out) CN_TRY(where_starts(bind, where, path_ref, out));
    return CN_OK;
}

/* Whether a path lowers into one PathSearch: it has a selector or a quantified part. */
static cn_status is_search(struct cy_bind *bind, const struct lang_ast *path, bool *search)
{
    uint64_t count = 0;
    plan_ref selector = 0;
    CN_TRY(cy_count(bind, path, &count));
    CN_TRY(cy_child(bind, path, 1, &selector));
    *search = selector != 0;
    for (uint64_t i = 2; i < count && !*search; i++) {
        plan_ref ref = 0;
        struct lang_ast node;
        CN_TRY(cy_child(bind, path, i, &ref));
        CN_TRY(cy_ast(bind, ref, &node));
        *search = node.kind == CY_AST_QUANTIFIED;
    }
    return CN_OK;
}

/* One path: its first node, then each relationship and the node after it. */
static cn_status path_walk(struct walk *walk, plan_ref path_ref, bool as_search)
{
    struct cy_bind *bind = walk->bind;
    struct lang_ast path;
    plan_ref var_ref = 0, selector = 0, first = 0, cols = 0;
    uint64_t count = 0;
    uint32_t col = 0;
    bool bound = false, search = false;
    CN_TRY(cy_ast(bind, path_ref, &path));
    CN_TRY(cy_count(bind, &path, &count));
    CN_TRY(cy_child(bind, &path, 0, &var_ref));
    if (var_ref == 0) var_ref = walk->frame->keep[2];
    CN_TRY(cy_child(bind, &path, 1, &selector));
    CN_TRY(is_search(bind, &path, &search));
    if (search || as_search) return search_walk(walk, path_ref, &path, count, var_ref, selector);
    CN_TRY(cy_child(bind, &path, 2, &first));
    CN_TRY(node_element(walk, first, true, &col, &bound, nullptr, false, false));
    if ((walk->mode & CY_PF_PREDICATE) && count == 3 && bound) {
        struct lang_ast node;
        CN_TRY(cy_ast(bind, first, &node));
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, node.offset,
                       "a single node is not a pattern predicate");
    }
    CN_TRY(cy_append(bind, &cols, col));
    for (uint64_t i = 3; i + 1 < count; i += 2) {
        plan_ref rel = 0, next = 0;
        uint32_t dest = 0, rel_col = bind->ctx.n_cols;
        CN_TRY(cy_child(bind, &path, i, &rel));
        CN_TRY(cy_child(bind, &path, i + 1, &next));
        CN_TRY(rel_element(walk, rel, col, next, &dest));
        uint32_t node_col = 0;
        CN_TRY(node_element(walk, next, false, &node_col, &bound, nullptr, false, false));
        CN_TRY(cy_append(bind, &cols, rel_col));
        CN_TRY(cy_append(bind, &cols, node_col));
        col = node_col;
    }
    if (walk->mode & CY_PF_MERGE) {
        walk->frame->keep[2] = cols; // MERGE binds the path once its rows exist
        return CN_OK;
    }
    if (var_ref == 0) return CN_OK;
    return cy_path_value(bind, var_ref, cols, path.offset);
}

/* The order of a pattern's paths: those without a search first, so a search's tests find their variables in its input
 * row; then each search after the searches whose variables its tests read. */

/* Whether the search path has a selector that keeps some of its paths only. */
static cn_status selective(struct cy_bind *bind, plan_ref path_ref, uint8_t *out)
{
    struct lang_ast path;
    plan_ref selector = 0;
    uint8_t mode = PLAN_SELECT_ALL;
    uint64_t paths = 0;
    CN_TRY(cy_ast(bind, path_ref, &path));
    CN_TRY(cy_child(bind, &path, 1, &selector));
    if (selector != 0) CN_TRY(selector_of(bind, selector, &mode, &paths));
    *out = mode != PLAN_SELECT_ALL;
    return CN_OK;
}

/* *rest AND ast, as an expression node of its own. */
static cn_status ast_and(struct cy_bind *bind, plan_ref *rest, plan_ref ast)
{
    struct lang_ast node;
    if (*rest == 0) {
        *rest = ast;
        return CN_OK;
    }
    CN_TRY(cy_ast(bind, ast, &node));
    node = (struct lang_ast){.kind = LANG_AST_BINARY, .op = CY_KW_AND, .offset = node.offset, .len = node.len};
    CN_TRY(cy_append(bind, &node.children, *rest));
    CN_TRY(cy_append(bind, &node.children, ast));
    return cy_new(bind, &node, sizeof node, rest);
}

static cn_status path_ends(struct cy_bind *bind, plan_ref path_ref, plan_ref *start, plan_ref *end)
{
    struct lang_ast path, node, var;
    plan_ref ref = 0, var_ref = 0;
    uint64_t count = 0, last = 0;
    struct cy_var bound;
    bool found = false;
    *start = *end = 0;
    CN_TRY(cy_ast(bind, path_ref, &path));
    CN_TRY(cy_count(bind, &path, &count));
    if (count < 4) return CN_OK;
    CN_TRY(cy_child(bind, &path, 2, &ref));
    CN_TRY(cy_ast(bind, ref, &node));
    if (node.kind == CY_AST_NODE) {
        CN_TRY(cy_child(bind, &node, 0, &var_ref));
        if (var_ref != 0) {
            CN_TRY(cy_ast(bind, var_ref, &var));
            CN_TRY(cy_name(bind, &var, 0, start));
        }
    }
    last = count - 1;
    CN_TRY(cy_child(bind, &path, last, &ref));
    CN_TRY(cy_ast(bind, ref, &node));
    if (node.kind == CY_AST_CLAUSE) {
        last--;
        CN_TRY(cy_child(bind, &path, last, &ref));
        CN_TRY(cy_ast(bind, ref, &node));
    }
    if (node.kind != CY_AST_NODE || last < 3) return CN_OK;
    CN_TRY(cy_child(bind, &node, 0, &var_ref));
    if (var_ref == 0) return CN_OK;
    CN_TRY(cy_ast(bind, var_ref, &var));
    CN_TRY(cy_lookup(bind, &var, &bound, &found));
    if (found) CN_TRY(cy_name(bind, &var, 0, end));
    return CN_OK;
}

static cn_status start_route(struct cy_bind *bind, plan_ref ref, plan_ref searches, uint64_t n, bool *routed)
{
    struct snames reads = {.path = ref};
    uint32_t subqueries = 0;
    uint64_t count = 0;
    *routed = false;
    CN_TRY(cy_count_subqueries(bind, ref, false, &subqueries));
    if (subqueries != 0) return CN_OK;
    CN_TRY(path_names(bind, &reads, 0));
    CN_TRY(plan_list_count(bind->arena, reads.read, &count));
    for (uint64_t j = 0; j < n && !*routed; j++) {
        uint64_t search_ref = 0;
        struct snames srch;
        plan_ref start = 0, end = 0;
        bool ok = true, at_start = false, at_end = false;
        CN_TRY(cy_get(bind, searches, j, &search_ref));
        CN_TRY(cy_read(bind, search_ref, &srch, sizeof srch));
        CN_TRY(path_ends(bind, srch.path, &start, &end));
        if (start == 0 && end == 0) continue;
        for (uint64_t i = 0; i < count && ok; i++) {
            uint64_t name = 0;
            CN_TRY(cy_get(bind, reads.read, i, &name));
            if (start != 0 && cy_name_equal(bind, name, start)) {
                at_start = true;
                continue;
            }
            if (end != 0 && cy_name_equal(bind, name, end)) {
                at_end = true;
                continue;
            }
            for (uint64_t k = 0; k < n && ok; k++) {
                uint64_t other_ref = 0;
                struct snames other;
                bool declared = false;
                CN_TRY(cy_get(bind, searches, k, &other_ref));
                CN_TRY(cy_read(bind, other_ref, &other, sizeof other));
                CN_TRY(has_name(bind, other.declared, name, &declared));
                ok = !declared;
            }
        }
        if (!ok || at_start == at_end) continue;
        CN_TRY(cy_append(bind, &srch.starts, ref));
        CN_TRY(cy_write(bind, search_ref, &srch, sizeof srch));
        *routed = true;
    }
    return CN_OK;
}

/* The WHERE conjuncts that read a search with a selector are its tests, so they hold before it selects (15-opencypher,
 * relevant predicates): each goes to the first such search it reads, walked after the others it reads. *rest gets the
 * conjuncts that filter after the pattern. */
static cn_status where_split(struct cy_bind *bind, plan_ref where, plan_ref searches, plan_ref *rest)
{
    plan_ref queue = 0;
    uint64_t count = 1, n = 0;
    *rest = where;
    CN_TRY(plan_list_count(bind->arena, searches, &n));
    if (where == 0 || n == 0) return CN_OK; // a deep WHERE is not walked again at each MATCH it nests
    *rest = 0;
    CN_TRY(cy_append(bind, &queue, where));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0, part = 0;
        struct lang_ast node;
        struct snames reads = {0};
        bool taken = false;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_ast(bind, ref, &node));
        if (node.kind == LANG_AST_BINARY && node.op == CY_KW_AND) {
            for (uint64_t side = 0; side < 2; side++) {
                CN_TRY(cy_child(bind, &node, side, &part));
                CN_TRY(cy_append(bind, &queue, part));
            }
            count += 2;
            continue;
        }
        struct quant q;
        bool is_quant = false, routed = false;
        CN_TRY(quant_form(bind, ref, &is_quant, &q));
        if (is_quant) CN_TRY(quant_route(bind, &q, searches, n, &routed));
        if (routed) continue;
        CN_TRY(start_route(bind, ref, searches, n, &routed));
        if (routed) continue;
        reads.path = ref;
        CN_TRY(path_names(bind, &reads, 0));
        for (uint64_t j = 0; j < n && !taken; j++) {
            uint64_t search_ref = 0;
            struct snames srch;
            CN_TRY(cy_get(bind, searches, j, &search_ref));
            CN_TRY(cy_read(bind, search_ref, &srch, sizeof srch));
            if (srch.selective) CN_TRY(reads_other(bind, &reads, &srch, &taken));
            if (!taken) continue;
            CN_TRY(cy_append(bind, &srch.tests, ref));
            CN_TRY(list_concat(bind, &srch.read, reads.read));
            CN_TRY(cy_write(bind, search_ref, &srch, sizeof srch));
        }
        if (!taken) CN_TRY(ast_and(bind, rest, ref));
    }
    return CN_OK;
}

/* The names the searches not walked yet declare and pick does not. */
static cn_status later_names(struct cy_bind *bind, plan_ref searches, uint64_t pick, plan_ref *out)
{
    struct snames cand, other;
    uint64_t n = 0, ref = 0, count = 0;
    *out = 0;
    CN_TRY(plan_list_count(bind->arena, searches, &n));
    CN_TRY(cy_get(bind, searches, pick, &ref));
    CN_TRY(cy_read(bind, ref, &cand, sizeof cand));
    for (uint64_t j = 0; j < n; j++) {
        CN_TRY(cy_get(bind, searches, j, &ref));
        CN_TRY(cy_read(bind, ref, &other, sizeof other));
        CN_TRY(plan_list_count(bind->arena, other.declared, &count));
        for (uint64_t i = 0; i < count && j != pick && !other.done; i++) {
            uint64_t name = 0;
            bool own = false;
            CN_TRY(cy_get(bind, other.declared, i, &name));
            CN_TRY(has_name(bind, cand.declared, name, &own));
            if (!own) CN_TRY(cy_append(bind, out, name));
        }
    }
    return CN_OK;
}

/* Walks the searches, each once no search left declares what its tests read; searches that read each other go in
 * text order, and the tests of the earlier one that read the later filter after the pattern. */
static cn_status walk_searches(struct walk *walk, plan_ref searches, plan_ref where, plan_ref *rest)
{
    walk->searches = searches;
    struct cy_bind *bind = walk->bind;
    struct snames cand, other;
    uint64_t n = 0, ref = 0, other_ref = 0;
    CN_TRY(plan_list_count(bind->arena, searches, &n));
    for (uint64_t i = 0; i < n; i++) {
        CN_TRY(cy_get(bind, searches, i, &ref));
        CN_TRY(cy_read(bind, ref, &cand, sizeof cand));
        CN_TRY(path_names(bind, &cand, 1));
        CN_TRY(selective(bind, cand.path, &cand.selective));
        CN_TRY(cy_write(bind, ref, &cand, sizeof cand));
    }
    CN_TRY(where_split(bind, where, searches, rest));
    for (uint64_t left = n; left > 0; left--) {
        uint64_t pick = UINT64_MAX, first = UINT64_MAX;
        for (uint64_t i = 0; i < n && pick == UINT64_MAX; i++) {
            bool blocked = false;
            CN_TRY(cy_get(bind, searches, i, &ref));
            CN_TRY(cy_read(bind, ref, &cand, sizeof cand));
            if (cand.done) continue;
            if (first == UINT64_MAX) first = i;
            for (uint64_t j = 0; j < n && !blocked; j++) {
                CN_TRY(cy_get(bind, searches, j, &other_ref));
                CN_TRY(cy_read(bind, other_ref, &other, sizeof other));
                if (j != i && !other.done) CN_TRY(reads_other(bind, &cand, &other, &blocked));
            }
            if (!blocked) pick = i;
        }
        walk->later = 0;
        if (pick == UINT64_MAX) CN_TRY(later_names(bind, searches, pick = first, &walk->later));
        CN_TRY(cy_get(bind, searches, pick, &ref));
        CN_TRY(cy_read(bind, ref, &cand, sizeof cand));
        cand.done = 1;
        CN_TRY(cy_write(bind, ref, &cand, sizeof cand));
        walk->tests = cand.tests;
        walk->starts = cand.starts;
        CN_TRY(path_walk(walk, cand.path, true));
    }
    walk->later = walk->tests = walk->starts = walk->searches = 0;
    return CN_OK;
}

static cn_status elem_scope(struct cy_bind *bind, const struct cy_pending *pending, plan_ref *body)
{
    struct cy_search srch;
    struct cy_telem tel;
    struct lang_ast quant, name_ast;
    plan_ref var_ref = 0, name = 0;
    CN_TRY(cy_read(bind, pending->search, &srch, sizeof srch));
    CN_TRY(cy_read(bind, pending->target, &tel, sizeof tel));
    CN_TRY(cy_ast(bind, pending->ast, &quant));
    CN_TRY(cy_child(bind, &quant, 0, &var_ref));
    CN_TRY(cy_ast(bind, var_ref, &name_ast));
    CN_TRY(cy_name(bind, &name_ast, 0, &name));
    CN_TRY(cy_child(bind, &quant, 2, body));
    uint8_t kind = tel.kind == T_REL ? BIND_KIND_RELATIONSHIP : BIND_KIND_NODE;
    struct cy_var var = {.type = cy_kind_type(kind),
                         .col = srch.slot0 + (pending->col - srch.first_col),
                         .ctx_id = bind->ctx.id,
                         .kind = kind,
                         .flags = CY_VAR_LOCAL};
    CN_TRY(bind_scope_push(bind->binder));
    return cy_declare_name(bind, name, &var, name_ast.offset);
}

/* Binds the next pending expression, or delivers the predicate and the relationship columns. */
static cn_status pattern_next(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(bind->arena, frame->keep[0], &count));
    while (frame->index < count) {
        plan_ref ref = 0;
        struct cy_pending pending;
        struct lang_ast node;
        uint64_t n = 0;
        CN_TRY(cy_get(bind, frame->keep[0], frame->index, &ref));
        CN_TRY(cy_read(bind, ref, &pending, sizeof pending));
        if (pending.kind == PEND_SEARCH) {
            CN_TRY(search_finish(bind, pending.search));
            frame->index++;
            continue;
        }
        if (pending.search != 0) CN_TRY(tests_open(bind, pending.search));
        if (pending.search != 0) CN_TRY(search_types(bind, pending.search, pending.target));
        if (pending.kind == PEND_SEARCH_ELEM) {
            plan_ref body = 0;
            if (frame->extra != 0) {
                frame->index++;
                frame->extra = 0;
                continue;
            }
            CN_TRY(elem_scope(bind, &pending, &body));
            frame->extra = 1;
            frame->state = PT_VALUE;
            return cy_push_expr(bind, body, CY_EF_PREDICATE);
        }
        CN_TRY(cy_ast(bind, pending.ast, &node));
        if (is_where(pending.kind) && frame->extra == 0) {
            frame->extra = 1;
            frame->state = PT_VALUE;
            return cy_push_expr(bind, pending.ast, CY_EF_PREDICATE);
        }
        CN_TRY(cy_count(bind, &node, &n));
        if (!is_where(pending.kind) && node.kind == LANG_AST_MAP && 2 * (uint64_t)frame->extra + 1 < n) {
            plan_ref value = 0;
            CN_TRY(cy_child(bind, &node, 2 * (uint64_t)frame->extra + 1, &value));
            frame->state = PT_VALUE;
            return cy_push_expr(bind, value, 0);
        }
        if (!is_where(pending.kind) && node.kind != LANG_AST_MAP && frame->extra == 0) {
            frame->state = PT_VALUE;
            return cy_push_expr(bind, pending.ast, 0);
        }
        frame->index++;
        frame->extra = 0;
    }
    plan_ref searches = 0; // those with a selector, for shortestPath as a value
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct cy_pending pending;
        struct cy_search search;
        CN_TRY(cy_get(bind, frame->keep[0], i, &ref));
        CN_TRY(cy_read(bind, ref, &pending, sizeof pending));
        if (pending.kind != PEND_SEARCH) continue;
        CN_TRY(cy_read(bind, pending.search, &search, sizeof search));
        if (search.selector != PLAN_SELECT_ALL) CN_TRY(cy_append(bind, &searches, pending.search));
    }
    bind->value = (struct cy_val){
        .expr = frame->out, .aux = frame->keep[1], .list = (frame->flags & CY_PF_MATCH) ? frame->keep[2] : searches};
    return cy_done(bind);
}

/* A value that varies by row cannot enter the search's transitions, which see only the relationship and its target:
 * every relationship of the list must have it, after the search. */
static cn_status varlen_filter(struct cy_bind *bind, struct cy_bind_frame *frame, uint32_t rels_col, plan_ref name,
                               plan_ref value)
{
    plan_ref list = 0, local = 0, test = 0, all = 0;
    CN_TRY(cy_column(bind, rels_col, &list));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_LOCAL, 0, bind->ctx.locals, 0, &local));
    CN_TRY(cy_prop(bind, local, name, &local));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, local, value, &test));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_QUANTIFIER, PLAN_QUANT_ALL, list, test, &all));
    return and_predicate(bind, frame, all);
}

/* A property value arrived: key = value on the element, or on each relationship of a variable length. */
static cn_status pattern_value(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct cy_val got = bind->value;
    plan_ref ref = 0, subject = 0, test = 0;
    struct cy_pending pending;
    struct lang_ast node, key;
    CN_TRY(cy_get(bind, frame->keep[0], frame->index, &ref));
    CN_TRY(cy_read(bind, ref, &pending, sizeof pending));
    CN_TRY(cy_ast(bind, pending.ast, &node));
    if (pending.kind == PEND_START) return start_test(bind, pending.target, got.expr);
    if (pending.kind == PEND_SEARCH_ELEM) {
        plan_ref element = got.expr;
        CN_TRY(bind_scope_pop(bind->binder));
        if (node.op == CY_KW_NONE) CN_TRY(cy_expr2(bind, PLAN_EXPR_NOT, 0, element, 0, &element));
        return search_test(bind, frame, &pending, node.offset, element);
    }
    if (pending.kind == PEND_WHERE) return and_predicate(bind, frame, got.expr);
    if (pending.kind == PEND_SEARCH_WHERE || pending.kind == PEND_SEARCH_PATH_WHERE)
        return search_test(bind, frame, &pending, node.offset, got.expr);
    if (node.kind != LANG_AST_MAP) {
        CN_TRY(props_check(bind, pending.ast));
        return CN_ERR_INTERNAL;
    }
    plan_ref key_ref = 0, name = 0;
    CN_TRY(cy_child(bind, &node, 2 * (uint64_t)frame->extra, &key_ref));
    CN_TRY(cy_ast(bind, key_ref, &key));
    CN_TRY(cy_name(bind, &key, FMT_NAME_PROPERTY, &name));
    frame->extra++;
    bool varlen = pending.kind == PEND_VARLEN_PROPS;
    if (varlen && !(got.flags & CY_V_CONST)) return varlen_filter(bind, frame, pending.col, name, got.expr);
    CN_TRY(cy_column(bind, varlen ? 0 : pending.col, &subject));
    CN_TRY(cy_prop(bind, subject, name, &subject));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, subject, got.expr, &test));
    if (pending.kind == PEND_SEARCH_PROPS) return search_test(bind, frame, &pending, node.offset, test);
    if (pending.kind == PEND_START_PROPS) return start_test(bind, pending.target, test);
    if (!varlen) return and_predicate(bind, frame, test);
    struct plan_path_transition step;
    CN_TRY(cy_read(bind, pending.target, &step, sizeof step));
    CN_TRY(cy_and(bind, step.predicate, test, &step.predicate));
    return cy_write(bind, pending.target, &step, sizeof step);
}

cn_status cy_pattern_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    if (frame->state == PT_VALUE) {
        CN_TRY(pattern_value(bind, frame));
        return pattern_next(bind, frame);
    }
    struct walk walk = {
        .bind = bind, .frame = frame, .mode = frame->flags, .uniq = ++bind->uniq_next, .shared = frame->count > 1};
    frame->out = frame->keep[0] = frame->keep[1] = 0;
    plan_ref searches = 0, where = bind->match_where, rest = 0;
    bind->match_where = 0;
    for (uint64_t i = 0; i < frame->count; i++) {
        plan_ref path = 0, ref = 0;
        struct lang_ast node;
        bool search = false;
        CN_TRY(cy_child(bind, &frame->node, i, &path));
        CN_TRY(cy_ast(bind, path, &node));
        CN_TRY(is_search(bind, &node, &search));
        if (!search) CN_TRY(quantified_path(bind, path, where, &search));
        if (!search) {
            CN_TRY(path_walk(&walk, path, false));
            continue;
        }
        struct snames names = {.path = path};
        CN_TRY(cy_new(bind, &names, sizeof names, &ref));
        CN_TRY(cy_append(bind, &searches, ref));
    }
    CN_TRY(walk_searches(&walk, searches, where, &rest));
    if (!(frame->flags & CY_PF_MERGE)) frame->keep[2] = rest; // MATCH filters with it after the pattern
    frame->extra = 0;
    frame->index = 0;
    return pattern_next(bind, frame);
}

/* MATCH */

enum : uint8_t { M_ENTER = 0, M_PATTERN, M_WHERE };

/* The filter of the pattern and WHERE, uniqueness of the relationships, and for OPTIONAL MATCH the Apply. */
static cn_status match_finish(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    uint64_t n_rels = 0;
    CN_TRY(cy_filter(bind, frame->keep[1]));
    CN_TRY(plan_list_count(bind->arena, frame->keep[2], &n_rels));
    if (n_rels > 1 && !(frame->node.flags & CY_FLAG_REPEATABLE)) {
        struct plan_unique_rels unique = {.columns = frame->keep[2], .scope = frame->vflags};
        CN_TRY(cy_node(bind, PLAN_OP_UNIQUE_RELS, bind->ctx.plan, &unique, sizeof unique, &bind->ctx.plan));
    }
    bool optional = (frame->node.flags & (CY_FLAG_OPTIONAL | CY_FLAG_MANDATORY)) != 0;
    if (optional) {
        plan_ref items = 0, inner = 0, apply = 0;
        uint32_t n_old = frame->extra;
        for (uint32_t col = n_old; col < bind->ctx.n_cols; col++) {
            plan_ref column = 0;
            CN_TRY(cy_column(bind, col, &column));
            CN_TRY(cy_append(bind, &items, column));
        }
        struct plan_project project = {.items = items};
        CN_TRY(cy_node(bind, PLAN_OP_PROJECT, bind->ctx.plan, &project, sizeof project, &inner));
        CN_TRY(cy_apply(bind, frame->keep[0], inner, n_old, PLAN_JOIN_LEFT, PLAN_COL_NONE, &apply));
        if (frame->node.flags & CY_FLAG_MANDATORY) CN_TRY(cy_node_set(bind, apply, 0, 0, 0, PLAN_NULL_ERROR));
        bind->ctx.plan = apply;
    }
    bind->value = (struct cy_val){0};
    return cy_done(bind);
}

cn_status cy_match_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    plan_ref pattern = 0, where_clause = 0;
    struct lang_ast clause;
    if (frame->state == M_ENTER) {
        CN_TRY(cy_child(bind, &frame->node, 0, &pattern));
        if (frame->node.flags & (CY_FLAG_OPTIONAL | CY_FLAG_MANDATORY)) {
            CN_TRY(cy_place(bind));
            CN_TRY(cy_source(bind, &frame->keep[0]));
            frame->extra = bind->ctx.n_cols;
            CN_TRY(cy_argument(bind, &bind->ctx.plan));
        }
        frame->vflags = bind->uniq_next + 1;
        frame->state = M_PATTERN;
        CN_TRY(cy_child(bind, &frame->node, 1, &where_clause));
        CN_TRY(cy_ast(bind, where_clause, &clause));
        bind->match_where = 0;
        if (where_clause != 0) CN_TRY(cy_child(bind, &clause, 0, &bind->match_where));
        const uint16_t repeatable = (frame->node.flags & CY_FLAG_REPEATABLE) ? CY_PF_REPEATABLE : 0;
        return cy_push(bind, CY_F_PATTERN, pattern, CY_PF_MATCH | repeatable);
    }
    if (frame->state == M_WHERE) {
        CN_TRY(cy_check_predicate(bind, &bind->value, frame->node.offset));
        CN_TRY(cy_and(bind, frame->keep[1], bind->value.expr, &frame->keep[1]));
        return match_finish(bind, frame);
    }
    frame->keep[1] = bind->value.expr;
    frame->keep[2] = bind->value.aux;
    if (bind->value.list == 0) return match_finish(bind, frame);
    frame->state = M_WHERE;
    return cy_push_expr(bind, bind->value.list, CY_EF_PREDICATE);
}

/* Sub-plans */

enum : uint8_t { SP_ENTER = 0, SP_BODY, SP_WHERE, SP_PROJECT };

/* The inner plan's one column: COUNT counts its rows, COLLECT and a comprehension collect a value. */
static cn_status sub_aggregate(struct cy_bind *bind, uint64_t pos, const char *name, plan_ref arg, plan_ref *plan)
{
    plan_ref args = 0, item = 0;
    struct plan_aggregate group = {0};
    uint32_t argc = arg != 0 ? 1 : 0;
    if (arg != 0) CN_TRY(cy_append(bind, &args, arg));
    CN_TRY(cy_agg_item(bind, pos, (const uint8_t *)name, (uint32_t)strlen(name), args, argc, false, &item));
    CN_TRY(cy_append(bind, &group.functions, item));
    return cy_node(bind, PLAN_OP_AGGREGATE, *plan, &group, sizeof group, plan);
}

/* A pattern comprehension's list keeps its null values, which collect() drops: the registry's fold does that, under
 * its Gremlin name, which no openCypher text can call. */
static cn_status keep_nulls(struct cy_bind *bind, plan_ref value, plan_ref *plan)
{
    static const uint8_t fold[] = "fold";
    plan_ref args = 0, item_ref = 0, copy = 0;
    struct plan_aggregate group = {0};
    struct plan_agg_item item = {.func = UINT32_MAX};
    const struct func_entry *entry = nullptr;
    CN_TRY(cy_append(bind, &args, value));
    item.args = args;
    CN_TRY(plan_arena_alloc(bind->arena, sizeof fold - 1, &copy));
    CN_TRY(cy_write(bind, copy, fold, sizeof fold - 1));
    struct lang_name key = {.len = sizeof fold - 1, .u.inline_bytes = copy};
    CN_TRY(bind_func_lookup(bind->binder, CN_LANG_GREMLIN, &key, 1, &entry, &item.func));
    CN_TRY(cy_new(bind, &item, sizeof item, &item_ref));
    CN_TRY(cy_append(bind, &group.functions, item_ref));
    return cy_node(bind, PLAN_OP_AGGREGATE, *plan, &group, sizeof group, plan);
}

static cn_status sub_finish(struct cy_bind *bind, struct cy_bind_frame *frame, plan_ref projection)
{
    plan_ref plan = 0;
    bool comprehension = frame->node.kind == CY_AST_PATTERN_COMPREHENSION || (frame->flags & CY_PF_VALUE);
    uint8_t oper = comprehension                     ? PLAN_SUBQUERY_COLLECT
                   : frame->node.op == 0             ? PLAN_SUBQUERY_EXISTS
                   : frame->node.op == CY_KW_COUNT   ? PLAN_SUBQUERY_COUNT
                   : frame->node.op == CY_KW_COLLECT ? PLAN_SUBQUERY_COLLECT
                                                     : PLAN_SUBQUERY_EXISTS;
    if (frame->vflags) {
        plan = frame->keep[1];
    } else {
        uint64_t n_rels = 0;
        CN_TRY(cy_filter(bind, frame->keep[1]));
        CN_TRY(plan_list_count(bind->arena, frame->keep[2], &n_rels));
        if (n_rels > 1) {
            struct plan_unique_rels unique = {.columns = frame->keep[2], .scope = frame->extra};
            CN_TRY(cy_node(bind, PLAN_OP_UNIQUE_RELS, bind->ctx.plan, &unique, sizeof unique, &bind->ctx.plan));
        }
        CN_TRY(cy_source(bind, &plan));
    }
    if (oper == PLAN_SUBQUERY_COUNT) CN_TRY(sub_aggregate(bind, frame->node.offset, "count", 0, &plan));
    if (oper == PLAN_SUBQUERY_COLLECT) {
        plan_ref value = projection;
        if (value == 0) CN_TRY(cy_column(bind, 0, &value));
        if (comprehension && bind->binder->funcs != nullptr)
            CN_TRY(keep_nulls(bind, value, &plan));
        else
            CN_TRY(sub_aggregate(bind, frame->node.offset, "collect", value, &plan));
    }
    CN_TRY(bind_scope_pop(bind->binder));
    CN_TRY(cy_ctx_restore(bind, frame->keep[0]));
    bool pattern_predicate = frame->node.kind == CY_AST_SUBQUERY && frame->node.op == 0;
    bind->value = (struct cy_val){.expr = plan, .col = oper, .flags = pattern_predicate ? 1u : 0u};
    return cy_done(bind);
}

/* The path column of shortestPath's one search, its last. */
static cn_status path_column(struct cy_bind *bind, plan_ref searches, plan_ref *out)
{
    uint64_t ref = 0;
    struct cy_search srch;
    CN_TRY(cy_get(bind, searches, 0, &ref));
    CN_TRY(cy_read(bind, ref, &srch, sizeof srch));
    return cy_column(bind, srch.end_col - 1, out);
}

/* The comprehension variables an inline subquery reads become variables of its Argument columns, after the row's. */
static cn_status import_locals(struct cy_bind *bind)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(bind->arena, bind->imports, &count));
    for (uint64_t i = 0; i + 1 < count; i += 2) {
        uint64_t name = 0, record = 0;
        struct cy_var var;
        CN_TRY(cy_get(bind, bind->imports, i, &name));
        CN_TRY(cy_get(bind, bind->imports, i + 1, &record));
        CN_TRY(cy_read(bind, record, &var, sizeof var));
        var = (struct cy_var){.type = var.type,
                              .col = bind->ctx.n_cols++,
                              .part = bind->ctx.part,
                              .ctx_id = bind->ctx.id,
                              .kind = var.kind};
        CN_TRY(cy_declare_name(bind, name, &var, 0));
    }
    bind->ctx.base = bind->ctx.n_cols;
    bind->imports = 0;
    return CN_OK;
}

/* EXISTS, COUNT and COLLECT over a query or a pattern, a pattern predicate, a pattern comprehension: a plan over the
 * current row, which the context places in an Apply, or, reading comprehension variables, runs inline. */
cn_status cy_subplan_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    bool comprehension = frame->node.kind == CY_AST_PATTERN_COMPREHENSION;
    uint64_t base = comprehension ? 1 : 0;
    plan_ref body = 0, where = 0, projection = 0;
    struct lang_ast node;
    switch (frame->state) {
    case SP_ENTER:
        CN_TRY(cy_child(bind, &frame->node, base, &body));
        CN_TRY(cy_ast(bind, body, &node));
        CN_TRY(cy_ctx_save(bind, &frame->keep[0]));
        CN_TRY(cy_ctx_nested(bind));
        CN_TRY(bind_scope_push(bind->binder));
        CN_TRY(import_locals(bind));
        frame->extra = bind->uniq_next + 1;
        frame->state = SP_BODY;
        if (comprehension) CN_TRY(cy_child(bind, &frame->node, 0, &projection));
        if (node.kind == CY_AST_QUERY) {
            frame->vflags = 1;
            uint16_t flags = CY_QF_READ_ONLY | (frame->node.op == CY_KW_COLLECT ? 0 : CY_QF_NO_RETURN);
            return cy_push(bind, CY_F_QUERY, body, flags);
        }
        uint16_t mode = frame->node.op == 0 && !comprehension ? CY_PF_PREDICATE : 0;
        CN_TRY(cy_push(bind, CY_F_PATTERN, body, (frame->flags & CY_PF_VALUE) ? CY_PF_VALUE : mode));
        bind->top.keep[2] = projection; // a comprehension's path variable stands outside its pattern
        return CN_OK;
    case SP_BODY:
        frame->keep[1] = bind->value.expr;
        frame->keep[2] = bind->value.aux;
        if (frame->flags & CY_PF_VALUE) CN_TRY(path_column(bind, bind->value.list, &frame->out));
        if (frame->vflags) return sub_finish(bind, frame, 0);
        CN_TRY(cy_child(bind, &frame->node, base + 1, &where));
        frame->state = SP_WHERE;
        if (where != 0) return cy_push_expr(bind, where, CY_EF_PREDICATE);
        bind->value = (struct cy_val){0};
        [[fallthrough]];
    case SP_WHERE:
        CN_TRY(cy_and(bind, frame->keep[1], bind->value.expr, &frame->keep[1]));
        if (!comprehension) return sub_finish(bind, frame, frame->out);
        CN_TRY(cy_child(bind, &frame->node, 3, &projection));
        frame->state = SP_PROJECT;
        return cy_push_expr(bind, projection, 0);
    default: return sub_finish(bind, frame, bind->value.expr);
    }
}
