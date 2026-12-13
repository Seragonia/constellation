/* CREATE, MERGE, SET, REMOVE and DELETE. */
#include "cy_bind.h"

/* What an update clause gathers before its plan nodes. */
struct cy_update {
    plan_ref items;  /* plan_create_item records of CREATE or of the MERGE pattern */
    plan_ref props;  /* pairs: a property map's AST, the item record it fills */
    plan_ref paths;  /* pairs: a path variable's AST, its element columns */
    plan_ref sets;   /* pairs: a SET or REMOVE item's AST, 0 or the ON action's flags */
    plan_ref writes; /* plan_write_item records of SET and REMOVE, in order */
    plan_ref on_create;
    plan_ref on_match;
    plan_ref targets; /* DELETE */
    plan_ref unwound; /* DELETE: the indexes of the targets that may be paths */
    plan_ref outer;   /* MERGE: the plan before it, the match plan, the pattern's element columns */
    plan_ref match;
    plan_ref elems;
    plan_ref subjects; /* SET and REMOVE: pairs, a written subject's AST that is not a variable, its expression */
    uint32_t n_old;
    uint32_t subject_base; /* the column of the first subject once they are projected */
    uint32_t n_base;       /* MERGE: the row before it; the subqueries of its created values take [n_base, n_old) */
    uint32_t m_end;        /* MERGE: past its pattern's columns; its created mark when after */
    plan_ref watch;        /* MERGE: the watch its created values interrupted */
    bool projected;
    bool after;  /* MERGE: its ON actions run as writes after it, each on the rows its action names */
    bool merged; /* MERGE: its created values are bound */
};

enum : uint8_t { U_ENTER = 0, U_PATTERN, U_PROPS, U_SUBJECT, U_KEY, U_ITEM, U_DELETE };

/* Where an ON action's writes go. */
enum : uint64_t { ON_NONE = 0, ON_CREATE = 1, ON_MATCH = 2 };

static cn_status syntax(struct cy_bind *bind, uint64_t pos, const char *message)
{
    return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_UNEXPECTED_SYNTAX, pos, message);
}

static cn_status already_bound(struct cy_bind *bind, uint64_t pos)
{
    return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_VARIABLE_ALREADY_BOUND, pos,
                   "a bound variable cannot be created again");
}

static cn_status write_node(struct cy_bind *bind, uint16_t oper, const void *record, uint32_t bytes, plan_ref *out)
{
    static const uint8_t kinds[] = {PLAN_EFFECT_NODE_EXISTENCE, PLAN_EFFECT_REL_EXISTENCE, PLAN_EFFECT_LABEL,
                                    PLAN_EFFECT_TYPE, PLAN_EFFECT_PROP_KEY};
    plan_ref input = 0;
    if (oper != PLAN_OP_MERGE) CN_TRY(cy_source(bind, &input));
    CN_TRY(cy_node(bind, oper, input, record, bytes, out));
    for (size_t i = 0; i < sizeof kinds; i++) CN_TRY(cy_effect(bind, *out, true, kinds[i]));
    return CN_OK;
}

/* A created node's labels: names joined by ':' or '&', as a list of LABEL expressions. */
static cn_status label_list(struct cy_bind *bind, plan_ref labels, uint8_t name_kind, plan_ref *list)
{
    struct pc_stack todo;
    if (labels == 0) return CN_OK;
    CN_TRY(pc_stack_open(&todo, bind->run, sizeof labels));
    cn_status status = pc_stack_push(&todo, &labels);
    plan_ref ref = 0;
    while (status == CN_OK && (status = pc_stack_pop(&todo, &ref)) == CN_OK) {
        struct lang_ast node;
        uint64_t count = 0;
        status = cy_ast(bind, ref, &node);
        if (status == CN_OK && node.kind == CY_AST_LABEL) {
            plan_ref name = 0, expr = 0;
            status = cy_name(bind, &node, name_kind, &name);
            if (status == CN_OK) status = cy_expr_new(bind, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, &expr);
            if (status == CN_OK) status = cy_append(bind, list, expr);
            continue;
        }
        if (status == CN_OK && node.kind != CY_AST_LABEL_AND)
            status = syntax(bind, node.offset, "only label names joined by ':' or '&' can be written");
        if (status == CN_OK) status = cy_count(bind, &node, &count);
        for (uint64_t i = count; status == CN_OK && i > 0; i--) {
            plan_ref child = 0;
            status = plan_list_get(bind->arena, node.children, i - 1, &child);
            if (status == CN_OK) status = pc_stack_push(&todo, &child);
        }
    }
    pc_stack_close(&todo);
    return status == CN_EOF ? CN_OK : status;
}

/* A new item; its properties wait for their map, or are an empty map. */
static cn_status item_add(struct cy_bind *bind, struct cy_update *rec, struct plan_create_item *item, plan_ref props)
{
    plan_ref ref = 0;
    if (props == 0) CN_TRY(cy_expr_new(bind, PLAN_EXPR_MAP, 0, 0, 0, &item->properties));
    CN_TRY(cy_new(bind, item, sizeof *item, &ref));
    CN_TRY(cy_append(bind, &rec->items, ref));
    if (props == 0) return CN_OK;
    CN_TRY(cy_append(bind, &rec->props, props));
    return cy_append(bind, &rec->props, ref);
}

static bool in_items(struct cy_bind *bind, const struct cy_update *rec, uint32_t col)
{
    uint64_t count = 0;
    if (plan_list_count(bind->arena, rec->items, &count) != CN_OK) return false;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_create_item item;
        if (cy_get(bind, rec->items, i, &ref) != CN_OK || cy_read(bind, ref, &item, sizeof item) != CN_OK) return false;
        if (item.out_col == col) return true;
    }
    return false;
}

/* A node of a CREATE or MERGE path: a bound one is only referenced and takes no label or property; merge_col is
 * its MERGE column, or UINT32_MAX for CREATE. */
static cn_status create_node(struct cy_bind *bind, struct cy_update *rec, plan_ref ref, bool alone, uint32_t merge_col,
                             uint32_t *col)
{
    struct lang_ast node, var_ast = {0};
    plan_ref var_ref = 0, labels = 0, props = 0, where = 0;
    struct cy_var var = {0};
    bool found = false, merge = merge_col != UINT32_MAX;
    CN_TRY(cy_ast(bind, ref, &node));
    if (node.kind != CY_AST_NODE) return cy_refuse(bind, node.offset, "quantified path patterns cannot be written");
    CN_TRY(cy_child(bind, &node, 0, &var_ref));
    CN_TRY(cy_child(bind, &node, 1, &labels));
    CN_TRY(cy_child(bind, &node, 2, &props));
    CN_TRY(cy_child(bind, &node, 3, &where));
    if (where != 0) return syntax(bind, node.offset, "a written node takes no WHERE");
    if (var_ref != 0) {
        CN_TRY(cy_ast(bind, var_ref, &var_ast));
        CN_TRY(cy_lookup(bind, &var_ast, &var, &found));
    }
    bool bound = merge ? merge_col < rec->n_old || in_items(bind, rec, merge_col) : found;
    if (found && var.kind != BIND_KIND_NODE && var.kind != BIND_KIND_VALUE)
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_VARIABLE_TYPE_CONFLICT, var_ast.offset,
                       "the variable is bound to a value of another kind");
    if (bound && (labels != 0 || props != 0 || alone)) return already_bound(bind, var_ast.offset);
    *col = merge ? merge_col : found ? var.col : bind->ctx.n_cols++;
    if (bound) return CN_OK;
    struct plan_create_item item = {.element = PLAN_ELEMENT_NODE, .out_col = *col};
    CN_TRY(label_list(bind, labels, FMT_NAME_LABEL, &item.labels));
    if (!merge && var_ref != 0)
        CN_TRY(cy_declare(bind, &var_ast, BIND_KIND_NODE, cy_kind_type(BIND_KIND_NODE), *col, nullptr));
    return item_add(bind, rec, &item, props);
}

/* A relationship of a CREATE or MERGE path: new, of one type, directed unless merged. */
static cn_status create_rel(struct cy_bind *bind, struct cy_update *rec, plan_ref ref, const uint32_t ends[2],
                            uint32_t merge_col, uint32_t *col)
{
    struct lang_ast rel, types_ast = {0}, var_ast = {0};
    plan_ref var_ref = 0, types = 0, props = 0, where = 0, range = 0;
    bool merge = merge_col != UINT32_MAX, found = false;
    CN_TRY(cy_ast(bind, ref, &rel));
    if (rel.kind != CY_AST_REL) return cy_refuse(bind, rel.offset, "quantified path patterns cannot be written");
    CN_TRY(cy_child(bind, &rel, 0, &var_ref));
    CN_TRY(cy_child(bind, &rel, 1, &types));
    CN_TRY(cy_child(bind, &rel, 2, &props));
    CN_TRY(cy_child(bind, &rel, 3, &where));
    CN_TRY(cy_child(bind, &rel, 4, &range));
    if (range != 0)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_CREATING_VAR_LENGTH, rel.offset,
                       "a variable-length relationship cannot be created");
    struct cy_var var = {0};
    if (var_ref != 0) {
        CN_TRY(cy_ast(bind, var_ref, &var_ast));
        CN_TRY(cy_lookup(bind, &var_ast, &var, &found));
    }
    if (found && (!merge || var.col < rec->n_old)) return already_bound(bind, var_ast.offset);
    if (types != 0) CN_TRY(cy_ast(bind, types, &types_ast));
    if (types == 0 || types_ast.kind != CY_AST_LABEL)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_NO_SINGLE_RELATIONSHIP_TYPE, rel.offset,
                       "a created relationship needs exactly one type");
    if (!merge && rel.op != CY_DIR_RIGHT && rel.op != CY_DIR_LEFT)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_REQUIRES_DIRECTED_RELATIONSHIP, rel.offset,
                       "a created relationship needs one direction");
    if (where != 0) return syntax(bind, rel.offset, "a written relationship takes no WHERE");
    *col = merge ? merge_col : bind->ctx.n_cols++;
    bool left = rel.op == CY_DIR_LEFT;
    struct plan_create_item item = {.element = PLAN_ELEMENT_RELATIONSHIP,
                                    .direction = PLAN_DIR_OUT,
                                    .out_col = *col,
                                    .from_col = ends[left ? 1 : 0],
                                    .to_col = ends[left ? 0 : 1]};
    CN_TRY(label_list(bind, types, FMT_NAME_RTYPE, &item.labels));
    if (!merge && var_ref != 0)
        CN_TRY(cy_declare(bind, &var_ast, BIND_KIND_RELATIONSHIP, cy_kind_type(BIND_KIND_RELATIONSHIP), *col, nullptr));
    return item_add(bind, rec, &item, props);
}

/* The column MERGE gave the element at position pos of its path, or UINT32_MAX for CREATE. */
static cn_status merge_col_at(struct cy_bind *bind, const struct cy_update *rec, uint64_t pos, uint32_t *col)
{
    uint64_t value = UINT32_MAX;
    if (rec->elems != 0) CN_TRY(cy_get(bind, rec->elems, pos, &value));
    *col = (uint32_t)value;
    return CN_OK;
}

/* Each path of the pattern: its nodes and relationships in order, then its variable. */
static cn_status create_walk(struct cy_bind *bind, plan_ref pattern_ref, struct cy_update *rec)
{
    struct lang_ast pattern;
    uint64_t n_paths = 0;
    CN_TRY(cy_ast(bind, pattern_ref, &pattern));
    CN_TRY(cy_count(bind, &pattern, &n_paths));
    for (uint64_t nth = 0; nth < n_paths; nth++) {
        struct lang_ast path;
        plan_ref path_ref = 0, var_ref = 0, selector = 0, cols = 0, ref = 0;
        uint64_t count = 0;
        uint32_t ends[2] = {0}, merge_col = 0, rel_col = 0;
        CN_TRY(cy_child(bind, &pattern, nth, &path_ref));
        CN_TRY(cy_ast(bind, path_ref, &path));
        CN_TRY(cy_count(bind, &path, &count));
        CN_TRY(cy_child(bind, &path, 0, &var_ref));
        CN_TRY(cy_child(bind, &path, 1, &selector));
        if (selector != 0) return syntax(bind, path.offset, "a written path takes no selector");
        CN_TRY(cy_child(bind, &path, 2, &ref));
        CN_TRY(merge_col_at(bind, rec, 0, &merge_col));
        CN_TRY(create_node(bind, rec, ref, count == 3, merge_col, &ends[1]));
        CN_TRY(cy_append(bind, &cols, ends[1]));
        for (uint64_t i = 3; i + 1 < count; i += 2) {
            plan_ref rel_ref = 0;
            ends[0] = ends[1];
            CN_TRY(cy_child(bind, &path, i + 1, &ref));
            CN_TRY(merge_col_at(bind, rec, i - 1, &merge_col));
            CN_TRY(create_node(bind, rec, ref, false, merge_col, &ends[1]));
            CN_TRY(cy_child(bind, &path, i, &rel_ref));
            CN_TRY(merge_col_at(bind, rec, i - 2, &merge_col));
            CN_TRY(create_rel(bind, rec, rel_ref, ends, merge_col, &rel_col));
            CN_TRY(cy_append(bind, &cols, rel_col));
            CN_TRY(cy_append(bind, &cols, ends[1]));
        }
        if (var_ref == 0) continue;
        CN_TRY(cy_append(bind, &rec->paths, var_ref));
        CN_TRY(cy_append(bind, &rec->paths, cols));
    }
    return CN_OK;
}

static cn_status bind_paths(struct cy_bind *bind, const struct cy_update *rec)
{
    uint64_t count = 0;
    CN_TRY(plan_list_count(bind->arena, rec->paths, &count));
    for (uint64_t i = 0; i + 1 < count; i += 2) {
        plan_ref var_ref = 0, cols = 0;
        struct lang_ast var;
        CN_TRY(cy_get(bind, rec->paths, i, &var_ref));
        CN_TRY(cy_get(bind, rec->paths, i + 1, &cols));
        CN_TRY(cy_ast(bind, var_ref, &var));
        CN_TRY(cy_path_value(bind, var_ref, cols, var.offset));
    }
    return CN_OK;
}

/* SET and REMOVE items */

/* The column of a written variable, or of a subject expression SET or REMOVE projected. */
static cn_status target_col(struct cy_bind *bind, const struct cy_update *rec, plan_ref subject, uint32_t *col)
{
    struct lang_ast node;
    struct cy_var var;
    bool found = false;
    uint64_t count = 0;
    CN_TRY(plan_list_count(bind->arena, rec->subjects, &count));
    for (uint64_t i = 0; i < count; i += 2) {
        plan_ref ast = 0;
        CN_TRY(cy_get(bind, rec->subjects, i, &ast));
        if (ast != subject) continue;
        *col = rec->subject_base + (uint32_t)(i / 2);
        return CN_OK;
    }
    CN_TRY(cy_ast(bind, subject, &node));
    if (node.kind != LANG_AST_VARIABLE) return CN_ERR_INTERNAL; // subjects_next projected every other subject
    CN_TRY(cy_lookup(bind, &node, &var, &found));
    if (!found)
        return cy_undefined(bind, &node, "variable not defined");
    if (var.flags & CY_VAR_LOCAL) return cy_refuse(bind, node.offset, "writing to a local variable is not supported");
    *col = var.col;
    return CN_OK;
}

static cn_status write_add(struct cy_bind *bind, struct cy_update *rec, uint64_t action,
                           const struct plan_write_item *item)
{
    plan_ref ref = 0;
    CN_TRY(cy_new(bind, item, sizeof *item, &ref));
    return cy_append(bind,
                     action == ON_NONE      ? &rec->writes
                     : (action & ON_CREATE) ? &rec->on_create
                                            : &rec->on_match,
                     ref);
}

/* n:L:M as one LABEL write per name. */
static cn_status label_writes(struct cy_bind *bind, struct cy_update *rec, uint64_t action, const struct lang_ast *test)
{
    plan_ref subject = 0, labels = 0, list = 0;
    uint64_t count = 0;
    struct plan_write_item item = {.op = PLAN_WRITE_LABEL, .key = PLAN_ID_ANY};
    CN_TRY(cy_child(bind, test, 0, &subject));
    CN_TRY(cy_child(bind, test, 1, &labels));
    CN_TRY(target_col(bind, rec, subject, &item.target_col));
    CN_TRY(label_list(bind, labels, FMT_NAME_LABEL, &list));
    CN_TRY(plan_list_count(bind->arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref label = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, list, i, &label));
        CN_TRY(cy_read(bind, label, &expr, sizeof expr));
        item.name = expr.aux;
        CN_TRY(write_add(bind, rec, action, &item));
    }
    return CN_OK;
}

/* n.key as a PROPERTY write without its value yet. */
static cn_status property_write(struct cy_bind *bind, const struct cy_update *rec, const struct lang_ast *prop,
                                struct plan_write_item *item)
{
    plan_ref subject = 0, key_ref = 0;
    struct lang_ast key;
    CN_TRY(cy_child(bind, prop, 0, &subject));
    CN_TRY(cy_child(bind, prop, 1, &key_ref));
    CN_TRY(cy_ast(bind, key_ref, &key));
    *item = (struct plan_write_item){.op = PLAN_WRITE_PROPERTY, .key = PLAN_ID_ANY};
    CN_TRY(cy_name(bind, &key, FMT_NAME_PROPERTY, &item->name));
    return target_col(bind, rec, subject, &item->target_col);
}

/* One SET or REMOVE item: labels and removed properties are written at once; the others wait for their value, whose
 * AST asts[0] names, and a computed key's, whose AST asts[1] names. */
static cn_status set_item(struct cy_bind *bind, struct cy_update *rec, plan_ref ref, uint64_t action, bool remove,
                          struct plan_write_item *item, plan_ref asts[2])
{
    struct lang_ast node, lhs;
    plan_ref lhs_ref = 0;
    uint64_t count = 0;
    asts[0] = asts[1] = 0;
    CN_TRY(cy_ast(bind, ref, &node));
    CN_TRY(cy_count(bind, &node, &count));
    if (node.kind == CY_AST_LABEL_TEST) return label_writes(bind, rec, action, &node);
    if (remove && node.kind == LANG_AST_PROPERTY) {
        CN_TRY(property_write(bind, rec, &node, item));
        return write_add(bind, rec, action, item);
    }
    bool merge = !remove && node.kind == CY_AST_SET_ITEM;
    bool assign = !remove && node.kind == LANG_AST_CHAIN && node.op == CY_P_EQ && count == 3;
    if (!merge && !assign)
        return syntax(bind, node.offset,
                      remove ? "REMOVE takes n.key or n:Label" : "SET takes n.key = value or n:Label");
    CN_TRY(cy_child(bind, &node, 0, &lhs_ref));
    CN_TRY(cy_child(bind, &node, merge ? 1 : 2, &asts[0]));
    CN_TRY(cy_ast(bind, lhs_ref, &lhs));
    if (assign && lhs.kind == LANG_AST_PROPERTY) return property_write(bind, rec, &lhs, item);
    if (assign && lhs.kind == LANG_AST_INDEX) {
        plan_ref subject = 0;
        CN_TRY(cy_child(bind, &lhs, 0, &subject));
        CN_TRY(cy_child(bind, &lhs, 1, &asts[1]));
        *item = (struct plan_write_item){.op = PLAN_WRITE_PROPERTY, .key = PLAN_ID_ANY};
        return target_col(bind, rec, subject, &item->target_col);
    }
    *item = (struct plan_write_item){.op = merge ? PLAN_WRITE_PROPS_MERGE : PLAN_WRITE_PROPS_REPLACE};
    return target_col(bind, rec, lhs_ref, &item->target_col);
}

/* The element a SET or REMOVE item writes to, or 0 for a malformed item set_item reports. */
static cn_status item_subject(struct cy_bind *bind, plan_ref ref, plan_ref *subject)
{
    struct lang_ast node, lhs;
    uint64_t count = 0;
    *subject = 0;
    CN_TRY(cy_ast(bind, ref, &node));
    CN_TRY(cy_count(bind, &node, &count));
    if (node.kind == CY_AST_LABEL_TEST || node.kind == LANG_AST_PROPERTY || node.kind == CY_AST_SET_ITEM)
        return cy_child(bind, &node, 0, subject);
    if (node.kind != LANG_AST_CHAIN || node.op != CY_P_EQ || count != 3) return CN_OK;
    CN_TRY(cy_child(bind, &node, 0, subject));
    CN_TRY(cy_ast(bind, *subject, &lhs));
    if (lhs.kind == LANG_AST_PROPERTY || lhs.kind == LANG_AST_INDEX) return cy_child(bind, &lhs, 0, subject);
    return CN_OK;
}

/* SET and REMOVE bind each subject that is not a variable, MERGE after its node every subject, then project them all
 * into columns the writes target; frame->index counts from first. */
static cn_status subjects_next(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_update *rec, uint64_t first,
                               bool *pushed)
{
    uint64_t n_sets = 0, count = 0;
    plan_ref items = 0;
    *pushed = false;
    CN_TRY(plan_list_count(bind->arena, rec->sets, &n_sets));
    while (2 * (frame->index - first) < n_sets) {
        plan_ref ast = 0, subject = 0;
        struct lang_ast node;
        CN_TRY(cy_get(bind, rec->sets, 2 * (frame->index - first), &ast));
        CN_TRY(cy_get(bind, rec->sets, 2 * (frame->index - first) + 1, &frame->keep[1]));
        frame->index++;
        CN_TRY(item_subject(bind, ast, &subject));
        if (subject == 0) continue;
        CN_TRY(cy_ast(bind, subject, &node));
        if (node.kind == LANG_AST_VARIABLE && !rec->after) continue;
        frame->keep[0] = subject;
        frame->state = U_SUBJECT;
        *pushed = true;
        return cy_push_expr(bind, subject, 0);
    }
    rec->projected = true;
    CN_TRY(plan_list_count(bind->arena, rec->subjects, &count));
    if (count == 0) return CN_OK;
    CN_TRY(cy_place(bind));
    rec->subject_base = bind->ctx.n_cols;
    for (uint64_t i = 1; i < count; i += 2) {
        plan_ref expr = 0;
        CN_TRY(cy_get(bind, rec->subjects, i, &expr));
        CN_TRY(cy_append(bind, &items, expr));
    }
    return cy_project(bind, items, true, rec->subject_base + (uint32_t)(count / 2));
}

/* SET, REMOVE and DELETE nodes */

/* Runs of property writes become SetProperty or RemoveProperty, runs of labels SetLabels or RemoveLabels. */
static cn_status writes_finish(struct cy_bind *bind, const struct cy_update *rec, bool remove)
{
    uint64_t count = 0;
    struct plan_writes run = {.graph = bind->graph};
    bool labels = false;
    CN_TRY(cy_place(bind));
    CN_TRY(plan_list_count(bind->arena, rec->writes, &count));
    for (uint64_t i = 0; i <= count; i++) {
        plan_ref ref = 0, node = 0;
        struct plan_write_item item = {0};
        if (i < count) {
            CN_TRY(cy_get(bind, rec->writes, i, &ref));
            CN_TRY(cy_read(bind, ref, &item, sizeof item));
        }
        bool label = item.op == PLAN_WRITE_LABEL;
        if (run.items != 0 && (i == count || label != labels)) {
            uint16_t oper = remove ? (labels ? PLAN_OP_REMOVE_LABELS : PLAN_OP_REMOVE_PROPERTY)
                                   : (labels ? PLAN_OP_SET_LABELS : PLAN_OP_SET_PROPERTY);
            CN_TRY(write_node(bind, oper, &run, sizeof run, &node));
            CN_TRY(cy_node_set(bind, node, 0, 0, PLAN_ROW_ORDER_SEQUENCE, 0));
            bind->ctx.plan = node;
            run.items = 0;
        }
        if (i == count) break;
        labels = label;
        CN_TRY(cy_append(bind, &run.items, ref));
    }
    return CN_OK;
}

/* Adds shift to every column in [from, from + n) that the expression under root reads, breadth first. */
static cn_status shift_columns(struct cy_bind *bind, plan_ref root, uint32_t from, uint32_t n, uint32_t shift)
{
    plan_ref queue = 0;
    uint64_t count = 0;
    if (root == 0) return CN_OK;
    CN_TRY(cy_append(bind, &queue, root));
    for (uint64_t i = 0; i < (count == 0 ? 1 : count); i++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_read(bind, ref, &expr, sizeof expr));
        if (expr.kind == PLAN_EXPR_COLUMN && expr.arg >= from && expr.arg < (uint64_t)from + n) {
            expr.arg += shift;
            CN_TRY(cy_write(bind, ref, &expr, sizeof expr));
        }
        for (uint32_t j = 0; j < expr.child_count; j++) {
            plan_ref child = 0;
            CN_TRY(cy_get(bind, expr.children, j, &child));
            CN_TRY(cy_append(bind, &queue, child));
        }
        CN_TRY(plan_list_count(bind->arena, queue, &count));
    }
    return CN_OK;
}

/* Subqueries in CREATE's property values run in Applies before it, so their columns come right after the old ones:
 * the created elements move up past them, and a Project after the Create puts them back where the variables say. */
static cn_status create_with_subs(struct cy_bind *bind, const struct cy_update *rec, plan_ref *items_out)
{
    uint32_t base = rec->n_old, n_made = bind->ctx.n_cols - rec->n_old, n_subs = bind->ctx.n_subs;
    uint64_t count = 0;
    plan_ref items = 0;
    CN_TRY(plan_list_count(bind->arena, rec->items, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_create_item item;
        CN_TRY(cy_get(bind, rec->items, i, &ref));
        CN_TRY(cy_read(bind, ref, &item, sizeof item));
        CN_TRY(shift_columns(bind, item.properties, base, n_made, n_subs));
        uint32_t *cols[] = {&item.out_col, &item.from_col, &item.to_col};
        size_t n_ends = item.element == PLAN_ELEMENT_RELATIONSHIP ? 3 : 1;
        for (size_t j = 0; j < n_ends; j++)
            if (*cols[j] != PLAN_COL_NONE && *cols[j] >= base) *cols[j] += n_subs;
        CN_TRY(cy_write(bind, ref, &item, sizeof item));
    }
    bind->ctx.n_cols = base;
    CN_TRY(cy_place(bind));
    for (uint32_t col = 0; col < base + n_made; col++) {
        plan_ref column = 0;
        CN_TRY(cy_column(bind, col < base ? col : col + n_subs, &column));
        CN_TRY(cy_append(bind, &items, column));
    }
    *items_out = items;
    return CN_OK;
}

/* Whether the expression under root reads a column in [from, to). */
static cn_status reads_columns(struct cy_bind *bind, plan_ref root, uint32_t from, uint32_t to, bool *reads)
{
    plan_ref queue = 0;
    uint64_t count = 1;
    *reads = false;
    if (root == 0 || from >= to) return CN_OK;
    CN_TRY(cy_append(bind, &queue, root));
    for (uint64_t i = 0; i < count && !*reads; i++) {
        plan_ref ref = 0;
        struct plan_expr expr;
        CN_TRY(cy_get(bind, queue, i, &ref));
        CN_TRY(cy_read(bind, ref, &expr, sizeof expr));
        *reads = expr.kind == PLAN_EXPR_COLUMN && expr.arg >= from && expr.arg < to;
        for (uint32_t j = 0; j < expr.child_count; j++) {
            plan_ref child = 0;
            CN_TRY(cy_get(bind, expr.children, j, &child));
            CN_TRY(cy_append(bind, &queue, child));
        }
        CN_TRY(plan_list_count(bind->arena, queue, &count));
    }
    return CN_OK;
}

/* Create evaluates properties over its input row, so an element whose properties read one made earlier in the same
 * clause, as in CREATE (a {id: 0}), ({num: a.id}), starts another Create over the first one's output. */
static cn_status create_runs(struct cy_bind *bind, const struct cy_update *rec)
{
    uint64_t count = 0;
    plan_ref run = 0;
    uint32_t first = 0;
    CN_TRY(plan_list_count(bind->arena, rec->items, &count));
    for (uint64_t i = 0; i <= count; i++) {
        plan_ref ref = 0;
        struct plan_create_item item = {0};
        bool reads = i == count;
        if (i < count) {
            CN_TRY(cy_get(bind, rec->items, i, &ref));
            CN_TRY(cy_read(bind, ref, &item, sizeof item));
            if (run != 0) CN_TRY(reads_columns(bind, item.properties, first, item.out_col, &reads));
        }
        if (reads && (run != 0 || count == 0)) {
            struct plan_writes record = {.items = run, .graph = bind->graph};
            CN_TRY(write_node(bind, PLAN_OP_CREATE, &record, sizeof record, &bind->ctx.plan));
            run = 0;
        }
        if (i == count) break;
        if (run == 0) first = item.out_col;
        CN_TRY(cy_append(bind, &run, ref));
    }
    return CN_OK;
}

static cn_status create_finish(struct cy_bind *bind, const struct cy_update *rec)
{
    uint32_t n_cols = bind->ctx.n_cols;
    plan_ref reorder = 0;
    if (bind->ctx.n_subs > 0) CN_TRY(create_with_subs(bind, rec, &reorder));
    CN_TRY(create_runs(bind, rec));
    if (reorder != 0) CN_TRY(cy_project(bind, reorder, false, n_cols));
    return bind_paths(bind, rec);
}

/* A target that may be a path deletes its elements: per row, an Apply unwinds what each such target removes, so the
 * row count after DELETE stays. */
static cn_status delete_finish(struct cy_bind *bind, const struct cy_update *rec)
{
    struct plan_delete record = {
        .targets = rec->targets, .graph = bind->graph, .detach = (bind->top.node.flags & CY_FLAG_DETACH) ? 1 : 0};
    CN_TRY(cy_place(bind));
    if (rec->unwound == 0) return write_node(bind, PLAN_OP_DELETE, &record, sizeof record, &bind->ctx.plan);
    uint64_t n_unwound = 0, n_targets = 0;
    plan_ref saved = 0, targets = 0, inner = 0, outer = 0, apply = 0;
    CN_TRY(plan_list_count(bind->arena, rec->unwound, &n_unwound));
    CN_TRY(plan_list_count(bind->arena, rec->targets, &n_targets));
    CN_TRY(cy_ctx_save(bind, &saved));
    CN_TRY(cy_ctx_nested(bind));
    for (uint64_t i = 0, next = 0; i < n_targets; i++) {
        plan_ref target = 0;
        CN_TRY(cy_get(bind, rec->targets, i, &target));
        if (next < n_unwound) {
            uint64_t at = 0;
            CN_TRY(cy_get(bind, rec->unwound, next, &at));
            if (at == i) {
                struct plan_unwind unwind = {.out_col = bind->ctx.n_cols};
                CN_TRY(cy_call(bind, 0, "delete:items", &target, 1, true, &unwind.list));
                CN_TRY(cy_node(bind, PLAN_OP_UNWIND, bind->ctx.plan, &unwind, sizeof unwind, &bind->ctx.plan));
                CN_TRY(cy_column(bind, bind->ctx.n_cols++, &target));
                next++;
            }
        }
        CN_TRY(cy_append(bind, &targets, target));
    }
    record.targets = targets;
    CN_TRY(write_node(bind, PLAN_OP_DELETE, &record, sizeof record, &bind->ctx.plan));
    struct plan_aggregate one_row = {0}; // the Apply keeps each row once
    CN_TRY(cy_node(bind, PLAN_OP_AGGREGATE, bind->ctx.plan, &one_row, sizeof one_row, &inner));
    CN_TRY(cy_ctx_restore(bind, saved));
    CN_TRY(cy_source(bind, &outer));
    CN_TRY(cy_apply(bind, outer, inner, bind->ctx.n_cols, PLAN_JOIN_INNER, PLAN_COL_NONE, &apply));
    bind->ctx.plan = apply;
    return CN_OK;
}

/* MERGE */

/* The subqueries of the property maps of the MERGE pattern. */
static cn_status pattern_subqueries(struct cy_bind *bind, plan_ref pattern_ref, uint32_t *count)
{
    struct lang_ast pattern;
    uint64_t n_paths = 0;
    CN_TRY(cy_ast(bind, pattern_ref, &pattern));
    CN_TRY(cy_count(bind, &pattern, &n_paths));
    for (uint64_t nth = 0; nth < n_paths; nth++) {
        struct lang_ast path;
        plan_ref path_ref = 0;
        uint64_t n_parts = 0;
        CN_TRY(cy_child(bind, &pattern, nth, &path_ref));
        CN_TRY(cy_ast(bind, path_ref, &path));
        CN_TRY(cy_count(bind, &path, &n_parts));
        for (uint64_t i = 2; i < n_parts; i++) {
            struct lang_ast element;
            plan_ref ref = 0, props = 0;
            CN_TRY(cy_child(bind, &path, i, &ref));
            CN_TRY(cy_ast(bind, ref, &element));
            if (element.kind != CY_AST_NODE && element.kind != CY_AST_REL) continue;
            CN_TRY(cy_child(bind, &element, 2, &props));
            CN_TRY(cy_count_subqueries(bind, props, false, count));
        }
    }
    return CN_OK;
}

/* An ON action that holds a subquery or writes to an expression runs after the Merge, over the rows it gives. */
static cn_status runs_after(struct cy_bind *bind, plan_ref item, bool *after)
{
    plan_ref subject = 0;
    uint32_t n_subs = 0;
    struct lang_ast node = {0};
    CN_TRY(cy_count_subqueries(bind, item, false, &n_subs));
    CN_TRY(item_subject(bind, item, &subject));
    if (subject != 0) CN_TRY(cy_ast(bind, subject, &node));
    if (n_subs > 0 || (subject != 0 && node.kind != LANG_AST_VARIABLE)) *after = true;
    return CN_OK;
}

/* MERGE matches its pattern below the row before it, as OPTIONAL MATCH does, and collects its ON actions. The
 * subqueries of its created values run before it, in columns kept for them now. */
static cn_status merge_enter(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_update *rec)
{
    plan_ref pattern = 0;
    uint32_t n_subs = 0;
    CN_TRY(cy_place(bind));
    CN_TRY(cy_source(bind, &rec->outer));
    CN_TRY(cy_child(bind, &frame->node, 0, &pattern));
    CN_TRY(pattern_subqueries(bind, pattern, &n_subs));
    rec->n_base = bind->ctx.n_cols;
    bind->ctx.n_cols += n_subs;
    rec->n_old = bind->ctx.n_cols;
    CN_TRY(cy_argument(bind, &bind->ctx.plan));
    for (uint64_t i = 1; i < frame->count; i++) {
        plan_ref action_ref = 0;
        struct lang_ast action;
        uint64_t n_items = 0;
        CN_TRY(cy_child(bind, &frame->node, i, &action_ref));
        CN_TRY(cy_ast(bind, action_ref, &action));
        CN_TRY(cy_count(bind, &action, &n_items));
        for (uint64_t j = 0; j < n_items; j++) {
            plan_ref item = 0;
            CN_TRY(cy_child(bind, &action, j, &item));
            CN_TRY(cy_append(bind, &rec->sets, item));
            CN_TRY(cy_append(bind, &rec->sets, (action.flags & CY_FLAG_ON_CREATE) ? ON_CREATE : ON_MATCH));
            CN_TRY(runs_after(bind, item, &rec->after));
        }
    }
    frame->vflags = bind->uniq_next + 1;
    frame->state = U_PATTERN;
    return CN_OK;
}

/* The match plan: the pattern's filter and uniqueness, then only the pattern's columns; then the items to create. */
static cn_status merge_pattern(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_update *rec)
{
    plan_ref items = 0, pattern = 0;
    uint64_t n_rels = 0;
    struct cy_val got = bind->value;
    rec->m_end = bind->ctx.n_cols;
    CN_TRY(cy_filter(bind, got.expr));
    CN_TRY(plan_list_count(bind->arena, got.aux, &n_rels));
    if (n_rels > 1) {
        struct plan_unique_rels unique = {.columns = got.aux, .scope = frame->vflags};
        CN_TRY(cy_node(bind, PLAN_OP_UNIQUE_RELS, bind->ctx.plan, &unique, sizeof unique, &bind->ctx.plan));
    }
    for (uint32_t col = rec->n_old; col < rec->m_end; col++) {
        plan_ref column = 0;
        CN_TRY(cy_column(bind, col, &column));
        CN_TRY(cy_append(bind, &items, column));
    }
    struct plan_project project = {.items = items};
    CN_TRY(cy_node(bind, PLAN_OP_PROJECT, bind->ctx.plan, &project, sizeof project, &rec->match));
    bind->ctx.n_cols = rec->m_end;
    rec->elems = got.list;
    CN_TRY(cy_child(bind, &frame->node, 0, &pattern));
    return create_walk(bind, pattern, rec);
}

/* The Merge sees its own writes row by row, and a null in its pattern fails. */
static cn_status merge_node(struct cy_bind *bind, const struct cy_update *rec, plan_ref *out)
{
    struct plan_merge record = {.pattern = rec->items,
                                .on_create = rec->on_create,
                                .on_match = rec->on_match,
                                .graph = bind->graph,
                                .created_col = rec->after ? rec->m_end : PLAN_COL_NONE,
                                .flags = rec->after ? PLAN_MERGE_MARK : 0};
    CN_TRY(write_node(bind, PLAN_OP_MERGE, &record, sizeof record, out));
    CN_TRY(plan_node_child_add(bind->arena, *out, rec->match));
    return cy_node_set(bind, *out, 0, 0, PLAN_ROW_ORDER_SEQUENCE, PLAN_NULL_ERROR);
}

/* The created values are bound: their subqueries run on the row before the MERGE, in the columns merge_enter kept.
 * ON actions that run after the Merge then bind over its rows, with its created mark in m_end. */
static cn_status merge_values_done(struct cy_bind *bind, struct cy_update *rec)
{
    struct cy_ctx inner = bind->ctx;
    rec->merged = true;
    bind->ctx.plan = rec->outer;
    bind->ctx.n_cols = rec->n_base;
    CN_TRY(cy_place(bind));
    if (bind->ctx.n_cols != rec->n_old) return CN_ERR_INTERNAL;
    rec->outer = bind->ctx.plan;
    inner.n_subs = 0;
    inner.sub_plans = inner.sub_exprs = 0;
    bind->ctx = inner;
    if (!rec->after) return CN_OK;
    CN_TRY(merge_node(bind, rec, &bind->ctx.plan));
    if (rec->n_old > 0) {
        /* A Merge's rows leave the row before it out (10-operators.md): an Apply over that row puts it back in
         * front, where the ON actions' columns count it. */
        plan_ref before = 0;
        CN_TRY(cy_argument(bind, &before));
        CN_TRY(cy_apply(bind, before, bind->ctx.plan, rec->n_old, PLAN_JOIN_INNER, PLAN_COL_NONE, &bind->ctx.plan));
    }
    bind->ctx.n_cols = rec->m_end + 1;
    return CN_OK;
}

/* The Merge, or after it the ON actions' writes, below an Apply over the row before it. */
static cn_status merge_finish(struct cy_bind *bind, const struct cy_update *rec)
{
    plan_ref inner = 0, apply = 0;
    if (rec->after) {
        CN_TRY(writes_finish(bind, rec, false));
        if (rec->n_old > 0) { /* the Apply below puts the row before the MERGE in front once */
            plan_ref items = 0;
            uint32_t n_cols = bind->ctx.n_cols;
            for (uint32_t col = rec->n_old; col < n_cols; col++) {
                plan_ref column = 0;
                CN_TRY(cy_column(bind, col, &column));
                CN_TRY(cy_append(bind, &items, column));
            }
            CN_TRY(cy_project(bind, items, false, n_cols));
        }
        inner = bind->ctx.plan;
    } else {
        if (bind->ctx.n_subs > 0) return CN_ERR_INTERNAL;
        CN_TRY(merge_node(bind, rec, &inner));
    }
    CN_TRY(cy_apply(bind, rec->outer, inner, rec->n_old, PLAN_JOIN_INNER, PLAN_COL_NONE, &apply));
    bind->ctx.plan = apply;
    return bind_paths(bind, rec);
}

/* An ON action's subject after the Merge: the element on the rows of its action, null on the others. */
static cn_status on_target(struct cy_bind *bind, const struct cy_update *rec, uint64_t action, plan_ref *expr)
{
    plan_ref mark = 0, when = 0, out = 0;
    val_ref created = {.tag = (action & ON_CREATE) ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    CN_TRY(cy_column(bind, rec->m_end, &mark));
    CN_TRY(cy_const(bind, 0, &created, &when));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_CASE, PLAN_CASE_SIMPLE, 0, 0, &out));
    CN_TRY(cy_expr_add(bind, out, mark));
    CN_TRY(cy_expr_add(bind, out, when));
    CN_TRY(cy_expr_add(bind, out, *expr));
    *expr = out;
    return CN_OK;
}

/* The machine */

/* What each clause gathers before its first child. */
static cn_status update_enter(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_update *rec)
{
    plan_ref pattern = 0;
    switch (frame->kind) {
    case CY_F_CREATE:
        CN_TRY(cy_place(bind));
        rec->n_old = bind->ctx.n_cols;
        CN_TRY(cy_child(bind, &frame->node, 0, &pattern));
        return create_walk(bind, pattern, rec);
    case CY_F_MERGE: return merge_enter(bind, frame, rec);
    case CY_F_SET:
    case CY_F_REMOVE:
        for (uint64_t i = 0; i < frame->count; i++) {
            plan_ref item = 0;
            CN_TRY(cy_child(bind, &frame->node, i, &item));
            CN_TRY(cy_append(bind, &rec->sets, item));
            CN_TRY(cy_append(bind, &rec->sets, ON_NONE));
        }
        return CN_OK;
    default: return CN_OK;
    }
}

/* Takes the value the last state asked for. */
static cn_status update_absorb(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_update *rec)
{
    struct cy_val got = bind->value;
    switch (frame->state) {
    case U_PATTERN: return merge_pattern(bind, frame, rec);
    case U_PROPS: {
        struct plan_create_item item;
        plan_ref hits = 0;
        if (frame->kind == CY_F_MERGE) CN_TRY(cy_watch_end(bind, rec->watch, &hits));
        if (hits != 0)
            return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, frame->node.offset,
                           "a subquery in MERGE's property values runs before MERGE binds its new variables");
        CN_TRY(cy_read(bind, frame->keep[0], &item, sizeof item));
        item.properties = got.expr;
        frame->index++;
        return cy_write(bind, frame->keep[0], &item, sizeof item);
    }
    case U_SUBJECT: {
        struct lang_ast subject;
        plan_ref expr = got.expr;
        CN_TRY(cy_ast(bind, frame->keep[0], &subject));
        if (subject.kind != LANG_AST_VARIABLE && cy_type_known(got.type) && !(got.type.tags & (CY_ENTITY | CY_NULL)))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, subject.offset,
                           "SET and REMOVE write to a node or a relationship");
        if (rec->after) CN_TRY(on_target(bind, rec, frame->keep[1], &expr));
        CN_TRY(cy_append(bind, &rec->subjects, frame->keep[0]));
        return cy_append(bind, &rec->subjects, expr);
    }
    case U_KEY: {
        struct plan_write_item item;
        struct lang_ast key;
        CN_TRY(cy_read(bind, frame->keep[0], &item, sizeof item));
        CN_TRY(cy_ast(bind, frame->keep[2], &key));
        if (cy_type_known(got.type) && !(got.type.tags & (CY_NULL | CY_BIT(FMT_TAG_STRING))))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, key.offset,
                           "a property key must be a string");
        item.key_expr = got.expr;
        return cy_write(bind, frame->keep[0], &item, sizeof item);
    }
    case U_ITEM: {
        struct plan_write_item item;
        CN_TRY(cy_read(bind, frame->keep[0], &item, sizeof item));
        item.value = got.expr;
        // A property holds a simple value or a list of them: anything else is a TypeError when the value is known.
        const uint32_t nested = CY_BIT(FMT_TAG_LIST) | CY_BIT(FMT_TAG_MAP);
        bool may_nest = !cy_type_known(got.type) || (got.type.tags & CY_BIT(FMT_TAG_MAP)) ||
                        ((got.type.tags & CY_BIT(FMT_TAG_LIST)) && (got.type.elem == 0 || (got.type.elem & nested)));
        if (item.op == PLAN_WRITE_PROPERTY && may_nest)
            CN_TRY(cy_call(bind, 0, "property:value", &got.expr, 1, true, &item.value));
        frame->extra++;
        return write_add(bind, rec, frame->keep[1], &item);
    }
    default: {
        struct lang_ast target;
        CN_TRY(cy_ast(bind, frame->keep[0], &target));
        if (cy_type_known(got.type) && !(got.type.tags & (CY_ENTITY | CY_NULL | CY_BIT(FMT_TAG_PATH) |
                                                          CY_BIT(FMT_TAG_LIST) | CY_BIT(FMT_TAG_MAP))))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, target.offset,
                           "DELETE takes a node, a relationship or a path");
        if (!cy_type_known(got.type) || (got.type.tags & CY_BIT(FMT_TAG_PATH)))
            CN_TRY(cy_append(bind, &rec->unwound, frame->extra));
        frame->extra++;
        return cy_append(bind, &rec->targets, got.expr);
    }
    }
}

/* The next value to bind: property maps, then SET values, then DELETE targets; *pushed when one was pushed. */
static cn_status update_next(struct cy_bind *bind, struct cy_bind_frame *frame, struct cy_update *rec, bool *pushed)
{
    uint64_t n_props = 0, n_sets = 0;
    *pushed = true;
    CN_TRY(plan_list_count(bind->arena, rec->props, &n_props));
    CN_TRY(plan_list_count(bind->arena, rec->sets, &n_sets));
    if (2 * (uint64_t)frame->index < n_props) {
        plan_ref ast = 0;
        CN_TRY(cy_get(bind, rec->props, 2 * (uint64_t)frame->index, &ast));
        CN_TRY(cy_get(bind, rec->props, 2 * (uint64_t)frame->index + 1, &frame->keep[0]));
        frame->state = U_PROPS;
        if (frame->kind == CY_F_MERGE) {
            // A subquery here runs before the Merge, so it must not read the pattern's columns.
            CN_TRY(cy_watch_begin(bind, rec->n_old, rec->m_end, &rec->watch));
        }
        return cy_push_expr(bind, ast, 0);
    }
    if (frame->kind == CY_F_MERGE && !rec->merged) CN_TRY(merge_values_done(bind, rec));
    bool subjects = frame->kind == CY_F_SET || frame->kind == CY_F_REMOVE || rec->after;
    if (subjects && !rec->projected) {
        CN_TRY(subjects_next(bind, frame, rec, n_props / 2, pushed));
        if (*pushed) return CN_OK;
    }
    *pushed = true;
    if (frame->state == U_KEY) {
        plan_ref ast = 0, value = 0;
        struct lang_ast node;
        CN_TRY(cy_get(bind, rec->sets, 2 * (uint64_t)frame->extra, &ast));
        CN_TRY(cy_ast(bind, ast, &node));
        CN_TRY(cy_child(bind, &node, 2, &value));
        frame->state = U_ITEM;
        return cy_push_expr(bind, value, 0);
    }
    while (frame->kind != CY_F_DELETE && 2 * (uint64_t)frame->extra < n_sets) {
        plan_ref ast = 0, asts[2] = {0}, ref = 0;
        uint64_t action = 0;
        struct plan_write_item item = {0};
        CN_TRY(cy_get(bind, rec->sets, 2 * (uint64_t)frame->extra, &ast));
        CN_TRY(cy_get(bind, rec->sets, 2 * (uint64_t)frame->extra + 1, &action));
        if (rec->after) action = ON_NONE; // its subject column already picks the rows
        CN_TRY(set_item(bind, rec, ast, action, frame->kind == CY_F_REMOVE, &item, asts));
        if (asts[0] == 0) {
            frame->extra++;
            continue;
        }
        CN_TRY(cy_new(bind, &item, sizeof item, &ref));
        frame->keep[0] = ref;
        frame->keep[1] = action;
        if (asts[1] != 0) {
            // The key binds first; the value's AST is found again from the SET item.
            frame->keep[2] = asts[1];
            frame->state = U_KEY;
            return cy_push_expr(bind, asts[1], 0);
        }
        frame->state = U_ITEM;
        return cy_push_expr(bind, asts[0], 0);
    }
    if (frame->kind == CY_F_DELETE && frame->extra < frame->count) {
        plan_ref target = 0;
        struct lang_ast node;
        CN_TRY(cy_child(bind, &frame->node, frame->extra, &target));
        CN_TRY(cy_ast(bind, target, &node));
        if (node.kind == CY_AST_LABEL_TEST)
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_DELETE, node.offset,
                           "DELETE takes an element, not a label");
        frame->keep[0] = target;
        frame->state = U_DELETE;
        return cy_push_expr(bind, target, 0);
    }
    *pushed = false;
    return CN_OK;
}

static cn_status update_finish(struct cy_bind *bind, uint8_t kind, const struct cy_update *rec)
{
    switch (kind) {
    case CY_F_CREATE: CN_TRY(create_finish(bind, rec)); break;
    case CY_F_MERGE: CN_TRY(merge_finish(bind, rec)); break;
    case CY_F_DELETE: CN_TRY(delete_finish(bind, rec)); break;
    default: CN_TRY(writes_finish(bind, rec, kind == CY_F_REMOVE)); break;
    }
    bind->value = (struct cy_val){0};
    return cy_done(bind);
}

cn_status cy_update_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    struct cy_update rec = {0};
    bool pushed = false;
    if (frame->state == U_ENTER) {
        CN_TRY(update_enter(bind, frame, &rec));
        CN_TRY(cy_new(bind, &rec, sizeof rec, &frame->out));
        if (frame->state == U_PATTERN) {
            plan_ref pattern = 0;
            CN_TRY(cy_child(bind, &frame->node, 0, &pattern));
            return cy_push(bind, CY_F_PATTERN, pattern, CY_PF_MATCH | CY_PF_MERGE);
        }
    } else {
        CN_TRY(cy_read(bind, frame->out, &rec, sizeof rec));
        CN_TRY(update_absorb(bind, frame, &rec));
    }
    plan_ref rec_ref = frame->out; // frame turns into the child's once a child is pushed
    uint8_t kind = frame->kind;
    CN_TRY(update_next(bind, frame, &rec, &pushed));
    CN_TRY(cy_write(bind, rec_ref, &rec, sizeof rec));
    if (pushed) return CN_OK;
    return update_finish(bind, kind, &rec);
}
