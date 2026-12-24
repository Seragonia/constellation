/* The static checks of a SPARQL 1.1 request that the grammar cannot express (19.6 and the notes of 19.8). They are an
 * iterative walk in document order, except that a query's SELECT clause comes after its pattern and modifiers, and its
 * trailing VALUES comes before the query. Every scope is therefore known when the walk reaches the clause that depends
 * on it. */
#include "sparql_internal.h"

#include "exec.h"

#include <stdio.h>
#include <string.h>

enum : uint16_t {
    IN_PATTERN = 1, /* variables bind here */
    AGG_OK = 2,     /* aggregates may appear */
    IN_AGG = 4,
    NO_BNODES = 8,
    NO_VARS = 16,
    BIND_TARGET = 32,
    IN_EXPR = 64,
    EXCLUDED = 128, /* bindings end with the node: EXISTS and MINUS */
    TEMPLATE = 256, /* blank nodes are fresh per solution, so labels may repeat across templates */
    INHERITED = IN_PATTERN | AGG_OK | IN_AGG | NO_BNODES | NO_VARS | IN_EXPR | TEMPLATE,
};

static cn_status node_read(struct sparql_check *check, plan_ref ref, struct lang_ast *out)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(check->parse->arena, ref, (void **)&ast));
    *out = *ast;
    plan_arena_unpin(check->parse->arena, ref);
    return CN_OK;
}

static uint16_t terminal(const struct lang_ast *ast)
{
    return ast->kind == LANG_AST_LITERAL ? (uint16_t)(ast->token >> 16) : 0;
}

static cn_status child_read(struct sparql_check *check, plan_ref children, uint64_t index, plan_ref *ref,
                            struct lang_ast *out)
{
    CN_TRY(plan_list_get(check->parse->arena, children, index, ref));
    return node_read(check, *ref, out);
}

/* The symbol of a leaf's name, without its first skip bytes (a sigil or "_:"); prefix_only stops at the first ':'. */
static cn_status leaf_sym(struct sparql_check *check, const struct lang_ast *leaf, uint8_t space, uint32_t skip,
                          bool prefix_only, plan_ref *out)
{
    struct sparql_text text = {check->parse->scanner, leaf->offset + skip};
    struct base_src name = sparql_text_src(&text, leaf->len - skip);
    if (prefix_only) CN_TRY(sparql_trim_prefix(&name));
    return sparql_sym_get_src(check->syms, space, &name, out);
}

/* An error at the node. The message is a format with one %.*s for the text of the node. */
static cn_status fail(struct sparql_check *check, uint32_t detail, uint8_t diag, const struct lang_ast *node_ast,
                      const char *format)
{
    enum : uint32_t { SHOWN = 64 };
    uint32_t n = 0;
    uint32_t cap = node_ast->len < SHOWN ? (uint32_t)node_ast->len : SHOWN;
    if (lang_scan_read(check->parse->scanner, node_ast->offset, check->name, cap, &n) != CN_OK) n = 0;
    char message[256];
    (void)snprintf(message, sizeof message, format, (int)n, (const char *)check->name);
    return sparql_error(check->parse->scanner, CN_ERR_SEMANTIC, detail, diag, node_ast->offset, message);
}

static cn_status sym_pin(struct sparql_check *check, plan_ref ref, struct sparql_sym **out)
{
    return plan_arena_pin(check->parse->arena, ref, (void **)out);
}

/* The symbol of a Var node. */
static cn_status var_sym(struct sparql_check *check, plan_ref var, plan_ref *out)
{
    struct lang_ast ast, leaf;
    plan_ref ref = 0;
    CN_TRY(node_read(check, var, &ast));
    CN_TRY(child_read(check, ast.children, 0, &ref, &leaf));
    return leaf_sym(check, &leaf, SPARQL_SYM_VAR, 1, false, out);
}

/* The last child of the given kind among the children of node; 0 when there is none. */
static cn_status child_of_kind(struct sparql_check *check, plan_ref node, uint16_t kind, plan_ref *out)
{
    struct lang_ast ast, child;
    CN_TRY(node_read(check, node, &ast));
    uint64_t count = 0;
    CN_TRY(plan_list_count(check->parse->arena, ast.children, &count));
    *out = 0;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        CN_TRY(child_read(check, ast.children, i, &ref, &child));
        if (child.kind == kind) *out = ref;
    }
    return CN_OK;
}

/* The text of a call's IRI as written, into check->name; a prefixed name is written with the IRI declared for its
 * prefix. False when it does not fit. A relative IRI is not resolved against BASE here; lowering looks up the resolved
 * one. */
static cn_status call_iri(struct sparql_check *check, const struct lang_ast *leaf, uint32_t *len, bool *fits)
{
    uint64_t at = leaf->offset, n = leaf->len, head = 0;
    *fits = false;
    if (terminal(leaf) == LANG_TOK_IRI) {
        at++;
        n -= 2;
    } else {
        plan_ref ref = 0;
        struct sparql_sym *sym = nullptr;
        CN_TRY(leaf_sym(check, leaf, SPARQL_SYM_PREFIX, 0, true, &ref));
        CN_TRY(sym_pin(check, ref, &sym));
        const uint64_t prefix_at = sym->iri_at, prefix_len = sym->iri_len, colon = sym->len + 1;
        plan_arena_unpin(check->parse->arena, ref);
        if (prefix_len > SPARQL_NAME_MAX || colon > n) return CN_OK;
        uint32_t got = 0;
        CN_TRY(lang_scan_read(check->parse->scanner, prefix_at, check->name, (uint32_t)prefix_len, &got));
        head = got;
        at += colon;
        n -= colon;
    }
    if (head + n > SPARQL_NAME_MAX) return CN_OK;
    uint32_t got = 0;
    CN_TRY(lang_scan_read(check->parse->scanner, at, check->name + head, (uint32_t)n, &got));
    *len = (uint32_t)(head + got);
    *fits = true;
    return CN_OK;
}

/* Whether the node is an aggregate: Aggregate, or a call by IRI of a registered aggregate (a host aggregate). */
static cn_status is_aggregate(struct sparql_check *check, plan_ref ref, const struct lang_ast *ast, bool *out)
{
    *out = ast->kind == SPARQL_P_AGGREGATE;
    if (*out || (ast->kind != SPARQL_P_FUNCTIONCALL && ast->kind != SPARQL_P_IRIORFUNCTION) ||
        check->binder == nullptr || check->binder->funcs == nullptr)
        return CN_OK;
    plan_ref iri = 0, args = 0, child = 0;
    CN_TRY(child_of_kind(check, ref, SPARQL_P_ARGLIST, &args));
    CN_TRY(child_of_kind(check, ref, SPARQL_P_IRI, &iri));
    if (args == 0 || iri == 0) return CN_OK;
    struct lang_ast node, leaf;
    CN_TRY(node_read(check, iri, &node));
    CN_TRY(child_read(check, node.children, 0, &child, &leaf));
    uint32_t argc = 0, len = 0;
    uint64_t count = 0;
    CN_TRY(node_read(check, args, &node));
    CN_TRY(plan_list_count(check->parse->arena, node.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        struct lang_ast arg;
        CN_TRY(child_read(check, node.children, i, &child, &arg));
        argc += arg.kind != LANG_AST_LITERAL;
    }
    bool fits = false;
    CN_TRY(call_iri(check, &leaf, &len, &fits));
    if (!fits) return CN_OK;
    plan_ref bytes = 0;
    void *ptr = nullptr;
    CN_TRY(plan_arena_alloc(check->parse->arena, len == 0 ? 1 : len, &bytes));
    CN_TRY(plan_arena_pin(check->parse->arena, bytes, &ptr));
    memcpy(ptr, check->name, len);
    plan_arena_unpin(check->parse->arena, bytes);
    const struct lang_name name = {.len = len, .u.inline_bytes = bytes};
    const struct func_entry *entry = nullptr;
    uint32_t id = 0;
    const cn_status status = bind_func_lookup(check->binder, CN_LANG_SPARQL, &name, argc, &entry, &id);
    if (status == CN_ERR_NOT_FOUND) return CN_OK;
    CN_TRY(status);
    *out = entry->kind == FUNC_AGGREGATE || entry->kind == FUNC_AGGREGATE_COLLECTING;
    return CN_OK;
}

enum subtree_mode : uint8_t { FIND_AGGREGATE, CHECK_GROUPED, MARK_GROUPED };

/* Walks the tree under root without entering nested groups (EXISTS) or aggregates. Depending on mode, it finds an
 * aggregate, checks that every variable met is grouped or is projected by the SELECT of serial, or marks every variable
 * met as grouped. */
static cn_status subtree(struct sparql_check *check, plan_ref root, enum subtree_mode mode, bool *found)
{
    *found = false;
    CN_TRY(pc_stack_push(&check->scratch, &root));
    plan_ref ref = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && pc_stack_pop(&check->scratch, &ref) == CN_OK) {
        struct lang_ast ast;
        status = node_read(check, ref, &ast);
        if (status != CN_OK || ast.kind == SPARQL_P_GROUPGRAPHPATTERN) continue;
        bool aggregate = false;
        status = is_aggregate(check, ref, &ast, &aggregate);
        if (status != CN_OK) break;
        if (aggregate) {
            if (mode == FIND_AGGREGATE) *found = true;
            continue;
        }
        if (mode != FIND_AGGREGATE && terminal(&ast) == LANG_TOK_VARIABLE) {
            plan_ref var = 0;
            struct sparql_sym *sym = nullptr;
            status = leaf_sym(check, &ast, SPARQL_SYM_VAR, 1, false, &var);
            if (status == CN_OK) status = sym_pin(check, var, &sym);
            if (status != CN_OK) break;
            if (mode == MARK_GROUPED) sym->group = check->serial;
            bool grouped = sym->group == check->serial || sym->proj == check->serial;
            plan_arena_unpin(check->parse->arena, var);
            if (!grouped)
                status = fail(check, SPARQL_DETAIL_NOT_GROUPED, CN_DIAG_NOT_ALLOWED, &ast,
                              "%.*s is used outside an aggregate but is not grouped");
            continue;
        }
        uint64_t count = 0;
        status = plan_list_count(check->parse->arena, ast.children, &count);
        for (uint64_t i = 0; i < count && status == CN_OK; i++) {
            plan_ref child = 0;
            status = plan_list_get(check->parse->arena, ast.children, i, &child);
            if (status == CN_OK) status = pc_stack_push(&check->scratch, &child);
        }
    }
    while (pc_stack_pop(&check->scratch, &ref) == CN_OK) {
    }
    return status;
}

/* Marks the variables that a query groups by, and those of its trailing VALUES, which is joined before the SELECT
 * expressions. Says whether the query groups at all (GROUP BY, HAVING). */
static cn_status mark_grouping(struct sparql_check *check, plan_ref query, bool *grouping)
{
    plan_ref modifier = 0, group = 0, having = 0, values = check->request_values;
    *grouping = false;
    bool unused = false;
    if (query != check->select_query) CN_TRY(child_of_kind(check, query, SPARQL_P_VALUESCLAUSE, &values));
    if (values != 0) CN_TRY(subtree(check, values, MARK_GROUPED, &unused));
    CN_TRY(child_of_kind(check, query, SPARQL_P_SOLUTIONMODIFIER, &modifier));
    if (modifier == 0) return CN_OK;
    CN_TRY(child_of_kind(check, modifier, SPARQL_P_GROUPCLAUSE, &group));
    CN_TRY(child_of_kind(check, modifier, SPARQL_P_HAVINGCLAUSE, &having));
    *grouping = group != 0 || having != 0;
    if (group == 0) return CN_OK;
    struct lang_ast ast, condition;
    CN_TRY(node_read(check, group, &ast));
    uint64_t count = 0;
    CN_TRY(plan_list_count(check->parse->arena, ast.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0, var = 0, sym_ref = 0;
        CN_TRY(child_read(check, ast.children, i, &ref, &condition));
        if (condition.kind != SPARQL_P_GROUPCONDITION) continue;
        CN_TRY(child_of_kind(check, ref, SPARQL_P_VAR, &var));
        if (var == 0) continue;
        CN_TRY(var_sym(check, var, &sym_ref));
        struct sparql_sym *sym = nullptr;
        CN_TRY(sym_pin(check, sym_ref, &sym));
        sym->group = check->serial;
        plan_arena_unpin(check->parse->arena, sym_ref);
    }
    return CN_OK;
}

/* Checks the SELECT clause of the query frame q: there is no SELECT * when grouping, projected variables are grouped,
 * and an alias is neither in scope in the query's pattern nor projected twice. */
static cn_status select_check(struct sparql_check *check, struct sparql_check_frame *query, plan_ref clause)
{
    check->serial++;
    bool grouping = false, aggregates = false;
    CN_TRY(mark_grouping(check, query->node, &grouping));
    CN_TRY(subtree(check, clause, FIND_AGGREGATE, &aggregates));
    grouping = grouping || aggregates;
    struct lang_ast ast, item, part;
    CN_TRY(node_read(check, clause, &ast));
    uint64_t count = 0;
    CN_TRY(plan_list_count(check->parse->arena, ast.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        CN_TRY(child_read(check, ast.children, i, &ref, &item));
        if (terminal(&item) == SPARQL_T_STAR) {
            if (grouping)
                return fail(check, SPARQL_DETAIL_NOT_GROUPED, CN_DIAG_NOT_ALLOWED, &item,
                            "SELECT %.*s cannot be used with grouping or aggregates");
            query->aux = 1;
        }
        if (item.kind != SPARQL_P_SELECTITEM) continue;
        uint64_t parts = 0;
        plan_ref var = 0, expression = 0, sym_ref = 0;
        CN_TRY(plan_list_count(check->parse->arena, item.children, &parts));
        for (uint64_t j = 0; j < parts; j++) {
            plan_ref part_ref = 0;
            CN_TRY(child_read(check, item.children, j, &part_ref, &part));
            if (part.kind == SPARQL_P_VAR) var = part_ref;
            if (part.kind == SPARQL_P_EXPRESSION) expression = part_ref;
        }
        CN_TRY(var_sym(check, var, &sym_ref));
        struct sparql_sym *sym = nullptr;
        CN_TRY(sym_pin(check, sym_ref, &sym));
        bool in_scope = sym->last > query->mark, projected = sym->proj == check->serial,
             grouped = sym->group == check->serial;
        plan_arena_unpin(check->parse->arena, sym_ref);
        CN_TRY(node_read(check, var, &part));
        if (expression == 0 && grouping && !grouped)
            return fail(check, SPARQL_DETAIL_NOT_GROUPED, CN_DIAG_NOT_ALLOWED, &part,
                        "%.*s is projected but is not grouped");
        if (expression != 0 && (in_scope || projected))
            return fail(check, SPARQL_DETAIL_ALIAS_IN_SCOPE, CN_DIAG_NOT_ALLOWED, &part,
                        "%.*s is already in scope and cannot be the name of a SELECT expression");
        bool unused = false;
        if (expression != 0 && grouping) CN_TRY(subtree(check, expression, CHECK_GROUPED, &unused));
        CN_TRY(sym_pin(check, sym_ref, &sym));
        sym->proj = check->serial;
        plan_arena_unpin(check->parse->arena, sym_ref);
    }
    return CN_OK;
}

/* After a subquery, its projected variables are the only ones it brings into scope. */
static cn_status subselect_exit(struct sparql_check *check, const struct sparql_check_frame *frame)
{
    if (frame->aux != 0) return CN_OK; /* SELECT *: everything in scope inside stays in scope */
    CN_TRY(sparql_var_truncate(check->syms, frame->mark));
    plan_ref clause = 0;
    CN_TRY(child_of_kind(check, frame->node, SPARQL_P_SELECTCLAUSE, &clause));
    struct lang_ast ast, item;
    CN_TRY(node_read(check, clause, &ast));
    uint64_t count = 0;
    CN_TRY(plan_list_count(check->parse->arena, ast.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0, var = 0, sym = 0;
        CN_TRY(child_read(check, ast.children, i, &ref, &item));
        if (item.kind != SPARQL_P_SELECTITEM) continue;
        CN_TRY(child_of_kind(check, ref, SPARQL_P_VAR, &var));
        CN_TRY(var_sym(check, var, &sym));
        CN_TRY(sparql_var_add(check->syms, sym));
    }
    return CN_OK;
}

/* Every row of a VALUES block has one value per variable. */
static cn_status values_width(struct sparql_check *check, plan_ref block)
{
    struct lang_ast ast, child;
    CN_TRY(node_read(check, block, &ast));
    uint64_t count = 0, vars = 0, values = 0;
    bool header = true;
    CN_TRY(plan_list_count(check->parse->arena, ast.children, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        CN_TRY(child_read(check, ast.children, i, &ref, &child));
        uint16_t token_kind = terminal(&child);
        if (header) {
            if (child.kind == SPARQL_P_VAR) {
                plan_ref name = 0;
                struct sparql_sym *sym = nullptr;
                CN_TRY(var_sym(check, ref, &name));
                CN_TRY(sym_pin(check, name, &sym));
                bool repeated = sym->scope == block;
                sym->scope = block;
                plan_arena_unpin(check->parse->arena, name);
                if (repeated)
                    return fail(check, SPARQL_DETAIL_ALIAS_IN_SCOPE, CN_DIAG_NOT_ALLOWED, &child,
                                "%.*s occurs twice in the VALUES header");
                vars++;
            }
            header = token_kind != SPARQL_T_LBRACE;
        } else if (token_kind == SPARQL_T_LPAREN) {
            values = 0;
        } else if (child.kind == SPARQL_P_DATABLOCKVALUE) {
            values++;
        } else if ((token_kind == SPARQL_T_RPAREN && values != vars) || (token_kind == SPARQL_T_NIL && vars != 0)) {
            return fail(check, SPARQL_DETAIL_VALUES_WIDTH, CN_DIAG_ARGUMENTS, &child,
                        "a VALUES row ending at %.*s does not have one value per variable");
        }
    }
    return CN_OK;
}

static cn_status leaf_check(struct sparql_check *check, const struct sparql_check_frame *frame,
                            const struct lang_ast *leaf)
{
    uint16_t token_kind = terminal(leaf);
    plan_ref ref = 0;
    struct sparql_sym *sym = nullptr;
    if (token_kind == LANG_TOK_VARIABLE) {
        if (frame->flags & NO_VARS)
            return fail(check, SPARQL_DETAIL_DATA_VARIABLE, CN_DIAG_NOT_ALLOWED, leaf,
                        "variable %.*s cannot appear in INSERT DATA or DELETE DATA");
        CN_TRY(leaf_sym(check, leaf, SPARQL_SYM_VAR, 1, false, &ref));
        CN_TRY(sym_pin(check, ref, &sym));
        bool bound = sym->last > frame->group_mark;
        plan_arena_unpin(check->parse->arena, ref);
        if ((frame->flags & BIND_TARGET) && bound)
            return fail(check, SPARQL_DETAIL_ALIAS_IN_SCOPE, CN_DIAG_NOT_ALLOWED, leaf,
                        "%.*s is already in scope and cannot be the target of BIND");
        if ((frame->flags & (IN_PATTERN | IN_EXPR)) == IN_PATTERN) CN_TRY(sparql_var_add(check->syms, ref));
    } else if (token_kind == SPARQL_T_BLANK_NODE_LABEL || token_kind == SPARQL_T_ANON) {
        if (frame->flags & NO_BNODES)
            return fail(check, SPARQL_DETAIL_DELETE_BLANK, CN_DIAG_NOT_ALLOWED, leaf,
                        "blank node %.*s cannot appear in a DELETE pattern or DELETE DATA");
        if (token_kind == SPARQL_T_ANON) return CN_OK;
        if (frame->flags & TEMPLATE) return CN_OK;
        CN_TRY(leaf_sym(check, leaf, SPARQL_SYM_LABEL, 2, false, &ref));
        CN_TRY(sym_pin(check, ref, &sym));
        if (sym->scope == 0) sym->scope = frame->label_scope;
        bool shared = sym->scope != frame->label_scope;
        plan_arena_unpin(check->parse->arena, ref);
        if (shared)
            return fail(check, SPARQL_DETAIL_LABEL_SCOPE, CN_DIAG_NOT_ALLOWED, leaf,
                        "blank node label %.*s is already used in another graph pattern or operation");
    } else if (token_kind == SPARQL_T_PNAME_NS || token_kind == SPARQL_T_PNAME_LN) {
        CN_TRY(leaf_sym(check, leaf, SPARQL_SYM_PREFIX, 0, true, &ref));
        CN_TRY(sym_pin(check, ref, &sym));
        if (frame->kind == SPARQL_P_PREFIXDECL) {
            sym->scope = 1;
            check->prefix = ref;
        }
        bool declared = sym->scope != 0;
        plan_arena_unpin(check->parse->arena, ref);
        if (!declared)
            return fail(check, SPARQL_DETAIL_UNKNOWN_PREFIX, CN_DIAG_UNKNOWN_NAME, leaf,
                        "the prefix of %.*s is not declared");
    } else if (token_kind == LANG_TOK_IRI && frame->kind == SPARQL_P_PREFIXDECL && check->prefix != 0) {
        CN_TRY(sym_pin(check, check->prefix, &sym));
        sym->iri_at = leaf->offset + 1;
        sym->iri_len = leaf->len - 2;
        plan_arena_unpin(check->parse->arena, check->prefix);
    }
    return CN_OK;
}

/* Sets up the child frame from its parent. It may update the parent, namely the current basic graph pattern of a
 * group. */
static cn_status enter(struct sparql_check *check, struct sparql_check_frame *parent, struct sparql_check_frame *frame,
                       const struct lang_ast *ast)
{
    frame->flags = parent->flags & INHERITED;
    frame->group_mark = parent->group_mark;
    frame->label_scope = parent->label_scope;
    frame->mark = check->syms->log_len;
    switch (ast->kind) {
    case SPARQL_P_EXPRESSION: frame->flags |= IN_EXPR; break;
    case SPARQL_P_GROUPGRAPHPATTERN:
        if (frame->flags & IN_EXPR) frame->flags |= EXCLUDED;
        frame->flags = (uint16_t)((frame->flags & ~(IN_EXPR | AGG_OK | IN_AGG)) | IN_PATTERN);
        break;
    case SPARQL_P_GROUPGRAPHPATTERNSUB: frame->group_mark = frame->mark; break;
    case SPARQL_P_TRIPLESBLOCK:
        if (parent->kind != SPARQL_P_GROUPGRAPHPATTERNSUB) break;
        if (parent->aux == 0) parent->aux = ++check->scopes;
        frame->label_scope = parent->aux;
        break;
    case SPARQL_P_GRAPHPATTERNNOTTRIPLES: {
        struct lang_ast first;
        plan_ref ref = 0;
        CN_TRY(child_read(check, ast->children, 0, &ref, &first));
        if (first.kind != SPARQL_P_FILTER) parent->aux = 0; /* only a FILTER keeps a basic graph pattern open */
        break;
    }
    case SPARQL_P_QUADDATA: frame->flags |= NO_VARS; [[fallthrough]];
    case SPARQL_P_QUADPATTERN:
        if (parent->kind == SPARQL_P_DELETEOP) frame->flags |= NO_BNODES;
        if (ast->kind == SPARQL_P_QUADPATTERN) frame->flags |= TEMPLATE;
        frame->label_scope = ++check->scopes;
        break;
    case SPARQL_P_DELETECLAUSE: frame->flags |= NO_BNODES; break;
    case SPARQL_P_CONSTRUCTTEMPLATE: frame->flags |= TEMPLATE; break;
    case SPARQL_P_TRIPLESTEMPLATE:
        if (parent->kind == SPARQL_P_CONSTRUCTQUERY) frame->label_scope = ++check->scopes;
        break;
    case SPARQL_P_BLANKNODEPROPERTYLIST:
    case SPARQL_P_BLANKNODEPROPERTYLISTPATH:
    case SPARQL_P_COLLECTION:
    case SPARQL_P_COLLECTIONPATH:
        if (frame->flags & NO_BNODES)
            return fail(check, SPARQL_DETAIL_DELETE_BLANK, CN_DIAG_NOT_ALLOWED, ast,
                        "blank node %.*s cannot appear in a DELETE pattern or DELETE DATA");
        break;
    case SPARQL_P_SOLUTIONMODIFIER: frame->flags &= (uint16_t)~IN_PATTERN; break;
    case SPARQL_P_GROUPCLAUSE: frame->flags &= (uint16_t)~(IN_PATTERN | AGG_OK); break;
    case SPARQL_P_VALUESCLAUSE:
        frame->flags |= IN_PATTERN;
        if (parent->kind == SPARQL_P_REQUEST) check->request_values = frame->node;
        break;
    case SPARQL_P_SELECTCLAUSE: CN_TRY(select_check(check, parent, frame->node)); [[fallthrough]];
    case SPARQL_P_HAVINGCLAUSE:
    case SPARQL_P_ORDERCLAUSE: frame->flags = (uint16_t)((frame->flags & ~IN_PATTERN) | AGG_OK); break;
    case SPARQL_P_FUNCTIONCALL:
    case SPARQL_P_IRIORFUNCTION:
    case SPARQL_P_AGGREGATE: {
        bool aggregate = false;
        CN_TRY(is_aggregate(check, frame->node, ast, &aggregate));
        if (!aggregate) break;
        if (!(frame->flags & AGG_OK) || (frame->flags & IN_AGG))
            return fail(check, SPARQL_DETAIL_AGGREGATE_PLACE, CN_DIAG_NOT_ALLOWED, ast,
                        "aggregate %.*s is not allowed here");
        frame->flags |= IN_AGG;
        break;
    }
    case SPARQL_P_MINUSGRAPHPATTERN: frame->flags |= EXCLUDED; break;
    case SPARQL_P_SELECTQUERY:
        frame->mark = 0; /* the request's trailing VALUES is in the query's scope */
        check->select_query = frame->node;
        break;
    case SPARQL_P_VAR:
        if (parent->kind == SPARQL_P_BIND) frame->flags |= BIND_TARGET;
        break;
    case SPARQL_P_INLINEDATAFULL: CN_TRY(values_width(check, frame->node)); break;
    default: break;
    }
    return CN_OK;
}

static cn_status leave(struct sparql_check *check, const struct sparql_check_frame *frame)
{
    if (frame->flags & EXCLUDED) return sparql_var_truncate(check->syms, frame->mark);
    if (frame->kind == SPARQL_P_SUBSELECT) return subselect_exit(check, frame);
    return CN_OK;
}

/* The order in which children are visited: a SELECT clause comes last in its query, and the VALUES of a request comes
 * before its query. */
static uint64_t visit_index(uint16_t kind, uint64_t count, uint64_t index)
{
    if (kind == SPARQL_P_SELECTQUERY || kind == SPARQL_P_SUBSELECT) return (index + 1) % count;
    if (kind == SPARQL_P_REQUEST && count == 3) return index == 0 ? 0 : 3 - index;
    return index;
}

void sparql_check_open(struct sparql_check *check, struct sparql_parse *parse, struct sparql_syms *syms,
                       struct binder *binder)
{
    *check = (struct sparql_check){.parse = parse, .syms = syms, .binder = binder};
}

void sparql_check_close(struct sparql_check *check)
{
    if (check->frames_open) pc_stack_close(&check->frames);
    if (check->scratch_open) pc_stack_close(&check->scratch);
    check->frames_open = check->scratch_open = false;
}

static cn_status check_start(struct sparql_check *check)
{
    CN_TRY(pc_stack_open(&check->frames, check->parse->ctx, sizeof(struct sparql_check_frame)));
    check->frames_open = true;
    CN_TRY(pc_stack_open(&check->scratch, check->parse->ctx, sizeof(plan_ref)));
    check->scratch_open = true;
    check->started = true;
    struct lang_ast root;
    CN_TRY(node_read(check, check->parse->root, &root));
    check->cur = (struct sparql_check_frame){.node = check->parse->root, .children = root.children, .kind = root.kind};
    return plan_list_count(check->parse->arena, root.children, &check->cur.count);
}

cn_status sparql_check_step(struct sparql_check *check)
{
    if (!check->started) CN_TRY(check_start(check));
    for (uint32_t nodes = 0;; nodes++) {
        if (nodes == SPARQL_TURN_NODES) return LANG_YIELD;
        struct sparql_check_frame *frame = &check->cur;
        if (frame->next == frame->count) {
            CN_TRY(leave(check, frame));
            cn_status status = pc_stack_pop(&check->frames, frame);
            if (status == CN_EOF) return CN_OK;
            CN_TRY(status);
            continue;
        }
        plan_ref ref = 0;
        struct lang_ast ast;
        CN_TRY(child_read(check, frame->children, visit_index(frame->kind, frame->count, frame->next++), &ref, &ast));
        if (ast.kind == LANG_AST_LITERAL) {
            CN_TRY(leaf_check(check, frame, &ast));
            continue;
        }
        struct sparql_check_frame child = {.node = ref, .children = ast.children, .kind = ast.kind};
        CN_TRY(plan_list_count(check->parse->arena, ast.children, &child.count));
        CN_TRY(enter(check, frame, &child, &ast));
        CN_TRY(pc_stack_push(&check->frames, frame));
        check->cur = child;
    }
}
