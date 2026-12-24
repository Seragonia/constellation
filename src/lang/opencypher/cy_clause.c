/* UNWIND, CALL (subquery or procedure), FOREACH, LOAD CSV, and COPY ... FROM. */
#include "cy_bind.h"

#include <stdio.h>
#include <string.h>

static cn_status finish(struct cy_bind *bind)
{
    bind->value = (struct cy_val){0};
    return cy_done(bind);
}

static cn_status push_child(struct cy_bind *bind, struct cy_bind_frame *frame, uint64_t index, uint16_t flags)
{
    plan_ref child = 0;
    CN_TRY(cy_child(bind, &frame->node, index, &child));
    frame->state++;
    return cy_push_expr(bind, child, flags);
}

static cn_status declare_at(struct cy_bind *bind, const struct lang_ast *clause, uint64_t index, struct cy_type type,
                            uint32_t col)
{
    plan_ref ref = 0;
    struct lang_ast var;
    CN_TRY(cy_child(bind, clause, index, &ref));
    CN_TRY(cy_ast(bind, ref, &var));
    return cy_declare(bind, &var, cy_kind_of(type), type, col);
}

/* UNWIND list AS x */
static cn_status unwind_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    if (frame->state == 0) return push_child(bind, frame, 0, 0);
    struct cy_val got = bind->value;
    plan_ref source = 0;
    CN_TRY(cy_place(bind));
    CN_TRY(cy_source(bind, &source));
    struct plan_unwind record = {.list = got.expr, .out_col = bind->ctx.n_cols};
    CN_TRY(cy_node(bind, PLAN_OP_UNWIND, source, &record, sizeof record, &bind->ctx.plan));
    struct cy_type type = {got.type.elem != 0 ? got.type.elem : CY_ANY, 0};
    if (cy_type_known(got.type) && !(got.type.tags & CY_BIT(FMT_TAG_LIST))) type = got.type;
    CN_TRY(declare_at(bind, &frame->node, 1, type, bind->ctx.n_cols++));
    return finish(bind);
}

/* A plan with no output columns but one row: a unit subquery or the body of a FOREACH, under an Aggregate with no
 * keys. */
static cn_status one_row(struct cy_bind *bind, plan_ref inner, plan_ref *out)
{
    struct plan_aggregate group = {0};
    return cy_node(bind, PLAN_OP_AGGREGATE, inner, &group, sizeof group, out);
}

/* CALL (scope) { query }: the variables that the scope names must be defined. The subquery reads the variables of the
 * row as CALL { } does. */
static cn_status scope_check(struct cy_bind *bind, plan_ref scope)
{
    struct lang_ast list;
    uint64_t count = 0;
    CN_TRY(cy_ast(bind, scope, &list));
    CN_TRY(cy_count(bind, &list, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct lang_ast var;
        struct cy_var found_var;
        bool found = false;
        CN_TRY(cy_child(bind, &list, i, &ref));
        CN_TRY(cy_ast(bind, ref, &var));
        CN_TRY(cy_lookup(bind, &var, &found_var, &found));
        if (!found) return cy_undefined(bind, &var);
    }
    return CN_OK;
}

/* CALL { query }: an Apply of the subquery, whose returned columns join the row. OPTIONAL CALL keeps a row for which
 * the subquery gives nothing, with nulls. */
static cn_status subquery_step(struct cy_bind *bind, struct cy_bind_frame *frame, plan_ref query)
{
    if (frame->state == 0) {
        CN_TRY(cy_place(bind));
        CN_TRY(cy_ctx_save(bind, &frame->keep[0]));
        CN_TRY(cy_ctx_nested(bind));
        frame->state = 1;
        return cy_push(bind, CY_F_QUERY, query, CY_QF_UNIT_OK);
    }
    struct cy_val got = bind->value;
    plan_ref inner = got.expr, outer = 0, apply = 0;
    CN_TRY(cy_ctx_restore(bind, frame->keep[0]));
    if (got.col == 0) CN_TRY(one_row(bind, inner, &inner));
    CN_TRY(cy_source(bind, &outer));
    uint32_t n_cols = bind->ctx.n_cols;
    const uint8_t join = frame->node.flags & CY_FLAG_OPTIONAL ? PLAN_JOIN_LEFT : PLAN_JOIN_INNER;
    CN_TRY(cy_apply(bind, outer, inner, n_cols, join, PLAN_COL_NONE, &apply));
    bind->ctx.plan = apply;
    for (uint32_t j = 0; j < got.col; j++) {
        plan_ref name = 0;
        CN_TRY(cy_get(bind, got.aux, j, &name));
        struct cy_var var = {.type = {CY_ANY, 0},
                             .col = n_cols + j,
                             .part = bind->ctx.part,
                             .ctx_id = bind->ctx.id,
                             .kind = BIND_KIND_VALUE};
        CN_TRY(cy_declare_name(bind, name, &var, frame->node.offset));
    }
    bind->ctx.n_cols = n_cols + got.col;
    return finish(bind);
}

/* An openCypher procedure of this name, with any number of arguments, or nullptr. */
static const struct func_entry *procedure_named(const struct cy_bind *bind, const uint8_t *text, uint32_t len)
{
    const struct exec_funcs *funcs = bind->binder->funcs;
    const struct func_entry *entry = nullptr;
    for (uint32_t id = 0; funcs != nullptr && (entry = exec_func_get(funcs, id)) != nullptr; id++)
        if ((entry->kind == FUNC_PROCEDURE_TABLE || entry->kind == FUNC_PROCEDURE_OPERATOR) &&
            (entry->langs & (UINT32_C(1) << CN_LANG_OPENCYPHER)) && entry->name_len == len &&
            memcmp(entry->name, text, len) == 0)
            return entry;
    return nullptr;
}

/* A call without parentheses takes the parameters named after the procedure's arguments, and only when the call is the
 * whole query; *argc is set to their number. */
static cn_status implicit_args(struct cy_bind *bind, struct cy_bind_frame *frame, const struct lang_ast *name,
                               uint64_t *argc)
{
    uint8_t text[256];
    uint32_t len = 0;
    uint32_t want = name->len < sizeof text ? (uint32_t)name->len : (uint32_t)sizeof text;
    CN_TRY(lang_scan_read(bind->parser->scanner, name->offset, text, want, &len));
    const struct func_entry *entry = procedure_named(bind, text, len);
    if (entry == nullptr || entry->argc_max == 0) return CN_OK;
    if (!(frame->flags & CY_QF_ALONE) || entry->args == nullptr)
        return cy_fail(bind, CN_ERR_SYNTAX, CY_DETAIL_INVALID_ARGUMENT_PASSING_MODE, name->offset,
                       "only a call that is the whole query takes its arguments from parameters");
    for (uint16_t i = 0; i < entry->argc_max; i++) {
        plan_ref param = 0, expr = 0;
        uint64_t index = 0;
        CN_TRY(cy_name_bytes(bind, (const uint8_t *)entry->args[i].name, entry->args[i].name_len, 0, &param));
        CN_TRY(bind_name_index_find(bind->binder, &bind->param_index, &bind->params, param, &index));
        CN_TRY(cy_expr_new(bind, PLAN_EXPR_PARAM, 0, index, param, &expr));
        CN_TRY(cy_append(bind, &frame->keep[0], expr));
        CN_TRY(cy_append(bind, &frame->keep[2], CY_ANY));
    }
    *argc = entry->argc_max;
    return CN_OK;
}

/* An argument whose type is known and is not admitted by any type of the procedure's argument. */
static cn_status argument_types(struct cy_bind *bind, const struct func_entry *entry, plan_ref types, uint64_t argc,
                                uint64_t offset)
{
    for (uint64_t i = 0; entry != nullptr && i < argc; i++) {
        uint64_t tags = 0;
        uint32_t want =
            entry->args != nullptr && i < entry->argc_max ? entry->args[i].types : entry->arg_types[i < 8 ? i : 7];
        CN_TRY(cy_get(bind, types, i, &tags));
        if (want & CY_BIT(FMT_TAG_FLOAT)) want |= CY_BIT(FMT_TAG_INTEGER); // an integer is assignable to a float
        if (want != 0 && tags != CY_ANY && (tags & ~CY_NULL) != 0 && (tags & want) == 0)
            return cy_fail(bind, CN_ERR_SYNTAX, CY_DETAIL_INVALID_ARGUMENT_TYPE, offset,
                           "an argument has a type the procedure does not take");
    }
    return CN_OK;
}

/* The registry id of the procedure, or a recorded ProcedureNotFound; InvalidNumberOfArguments when the name is
 * known. */
static cn_status procedure_id(struct cy_bind *bind, const struct lang_ast *name, uint32_t argc, uint32_t *id,
                              const struct func_entry **entry)
{
    uint8_t text[256];
    uint32_t len = 0;
    *id = UINT32_MAX;
    *entry = nullptr;
    uint32_t want = name->len < sizeof text ? (uint32_t)name->len : (uint32_t)sizeof text;
    CN_TRY(lang_scan_read(bind->parser->scanner, name->offset, text, want, &len));
    if (bind->binder->funcs != nullptr) {
        plan_ref bytes = 0;
        CN_TRY(cy_new(bind, text, len == 0 ? 1 : len, &bytes));
        struct lang_name key = {.len = len, .u.inline_bytes = bytes};
        cn_status status = bind_func_lookup(bind->binder, CN_LANG_OPENCYPHER, &key, argc, entry, id);
        if (status != CN_ERR_NOT_FOUND) return status;
        if (procedure_named(bind, text, len) != nullptr)
            return cy_fail(bind, CN_ERR_SYNTAX, CY_DETAIL_INVALID_NUMBER_OF_ARGUMENTS, name->offset,
                           "the procedure takes another number of arguments");
    }
    char message[320];
    (void)snprintf(message, sizeof message, "there is no procedure %.*s with %u arguments", (int)len,
                   (const char *)text, argc);
    return cy_miss(bind, CN_ERR_SEMANTIC, CY_DETAIL_PROCEDURE_NOT_FOUND, name->offset, message);
}

/* The yielded fields join the row as variables, under their alias when they have one. *fields, *cols and *aliases list
 * the name, the column and the variable name of each field. */
static cn_status yield_items(struct cy_bind *bind, const struct lang_ast *proc, uint64_t first, plan_ref *fields,
                             plan_ref *cols, plan_ref *aliases, plan_ref *where)
{
    uint64_t count = 0;
    CN_TRY(cy_count(bind, proc, &count));
    for (uint64_t i = first; i < count; i++) {
        plan_ref ref = 0, field_ref = 0, alias_ref = 0, field = 0;
        struct lang_ast node, field_ast, alias_ast;
        CN_TRY(cy_child(bind, proc, i, &ref));
        CN_TRY(cy_ast(bind, ref, &node));
        if (node.kind == CY_AST_CLAUSE) {
            CN_TRY(cy_child(bind, &node, 0, where));
            continue;
        }
        CN_TRY(cy_child(bind, &node, 0, &field_ref));
        CN_TRY(cy_child(bind, &node, 1, &alias_ref));
        CN_TRY(cy_ast(bind, field_ref, &field_ast));
        CN_TRY(cy_ast(bind, alias_ref != 0 ? alias_ref : field_ref, &alias_ast));
        CN_TRY(cy_name(bind, &field_ast, 0, &field));
        CN_TRY(cy_append(bind, fields, field));
        if (alias_ref == 0) {
            CN_TRY(cy_append(bind, aliases, field));
        } else {
            plan_ref alias = 0;
            CN_TRY(cy_name(bind, &alias_ast, 0, &alias));
            CN_TRY(cy_append(bind, aliases, alias));
        }
        CN_TRY(cy_append(bind, cols, bind->ctx.n_cols));
        CN_TRY(cy_declare(bind, &alias_ast, BIND_KIND_VALUE, (struct cy_type){CY_ANY, 0}, bind->ctx.n_cols++));
    }
    return CN_OK;
}

/* Each output of the signature takes the column of the field that yields it, or none. A call that is the whole query,
 * without YIELD or with YIELD *, returns every output under its own name, in *names. */
static cn_status procedure_yields(struct cy_bind *bind, const struct func_entry *entry, plan_ref fields, plan_ref cols,
                                  bool all, struct plan_procedure_call *call, plan_ref *names)
{
    uint64_t n_fields = 0, matched = 0;
    CN_TRY(plan_list_count(bind->arena, fields, &n_fields));
    for (uint16_t out = 0; entry != nullptr && out < entry->n_outputs; out++) {
        plan_ref name = 0;
        uint64_t col = PLAN_COL_NONE;
        const struct func_column *output = &entry->outputs[out];
        CN_TRY(cy_name_bytes(bind, (const uint8_t *)output->name, output->name_len, 0, &name));
        for (uint64_t i = 0; i < n_fields && col == PLAN_COL_NONE; i++) {
            plan_ref field = 0;
            CN_TRY(cy_get(bind, fields, i, &field));
            if (cy_name_equal(bind, field, name)) CN_TRY(cy_get(bind, cols, i, &col));
        }
        matched += col != PLAN_COL_NONE ? 1 : 0;
        if (all) {
            col = bind->ctx.n_cols++;
            CN_TRY(cy_append(bind, names, name));
        }
        CN_TRY(cy_append(bind, &call->yields, col));
    }
    if (entry != nullptr && !all && matched < n_fields)
        return cy_fail(bind, CN_ERR_SEMANTIC, LANG_DETAIL_UNDEFINED_VARIABLE, 0,
                       "YIELD names a field the procedure lacks");
    return CN_OK;
}

/* CALL name(arguments) YIELD fields WHERE predicate: the arguments, one frame each, then the call. */
static cn_status procedure_step(struct cy_bind *bind, struct cy_bind_frame *frame, plan_ref proc_ref)
{
    struct lang_ast proc, child;
    uint64_t count = 0;
    if (frame->state == 2) {
        CN_TRY(cy_check_predicate(bind, &bind->value, frame->node.offset));
        CN_TRY(cy_filter(bind, bind->value.expr));
        if (frame->keep[1] == 0) return finish(bind);
        bind->value = (struct cy_val){.aux = frame->keep[1]};
        return cy_done(bind);
    }
    if (frame->state == 0) {
        frame->index = 1;
        frame->state = 1;
    } else {
        struct cy_type type = bind->value.type;
        CN_TRY(cy_append(bind, &frame->keep[0], bind->value.expr));
        CN_TRY(cy_append(bind, &frame->keep[2], cy_type_known(type) ? type.tags : CY_ANY));
        frame->index++;
    }
    CN_TRY(cy_ast(bind, proc_ref, &proc));
    CN_TRY(cy_count(bind, &proc, &count));
    if (frame->index < count) {
        plan_ref ref = 0;
        CN_TRY(cy_child(bind, &proc, frame->index, &ref));
        CN_TRY(cy_ast(bind, ref, &child));
        if (child.kind != CY_AST_ITEM && child.kind != CY_AST_CLAUSE) return cy_push_expr(bind, ref, 0);
    }
    if ((proc.flags & CY_FLAG_STAR) && !(frame->flags & CY_QF_ALONE))
        return cy_fail(bind, CN_ERR_SYNTAX, CY_DETAIL_UNEXPECTED_SYNTAX, proc.offset,
                       "YIELD * is only allowed when the procedure call is the whole query");
    uint64_t argc = 0;
    plan_ref name_ref = 0, where = 0, source = 0;
    struct lang_ast name;
    CN_TRY(plan_list_count(bind->arena, frame->keep[0], &argc));
    CN_TRY(cy_child(bind, &proc, 0, &name_ref));
    CN_TRY(cy_ast(bind, name_ref, &name));
    if (proc.flags & CY_FLAG_IMPLICIT_ARGS) CN_TRY(implicit_args(bind, frame, &name, &argc));
    struct plan_procedure_call call = {.args = frame->keep[0], .graph = bind->graph};
    const struct func_entry *entry = nullptr;
    plan_ref fields = 0, cols = 0, aliases = 0, names = 0;
    CN_TRY(procedure_id(bind, &name, (uint32_t)argc, &call.func, &entry));
    CN_TRY(argument_types(bind, entry, frame->keep[2], argc, name.offset));
    CN_TRY(cy_place(bind));
    CN_TRY(cy_source(bind, &source));
    CN_TRY(yield_items(bind, &proc, frame->index, &fields, &cols, &aliases, &where));
    bool all = (frame->flags & CY_QF_ALONE) && (fields == 0 || (proc.flags & CY_FLAG_STAR));
    CN_TRY(procedure_yields(bind, entry, fields, cols, all, &call, &names));
    if (entry != nullptr && entry->kind == FUNC_PROCEDURE_OPERATOR) {
        // The core sets the operator and its declared effects; exec reads effects only from the node.
        CN_TRY(
            bind_procedure_node(bind->binder, entry, call.func, call.args, call.yields, call.graph, &bind->ctx.plan));
        if (source != 0) CN_TRY(plan_node_child_add(bind->arena, bind->ctx.plan, source));
    } else {
        call.mode = entry != nullptr ? entry->side_effect : 0;
        CN_TRY(cy_node(bind, PLAN_OP_PROCEDURE_CALL, source, &call, sizeof call, &bind->ctx.plan));
        // The statement becomes a writing one only when the procedure declares writes.
        if (call.mode == FUNC_FX_WRITES) CN_TRY(cy_effect(bind, bind->ctx.plan, true, PLAN_EFFECT_PROP_KEY));
        if (call.mode == FUNC_FX_READS) { // so an earlier write in the statement is done before it reads
            CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_PROP_KEY));
            CN_TRY(cy_effect(bind, bind->ctx.plan, false, PLAN_EFFECT_LABEL));
        }
    }
    if (all) {
        bind->value = (struct cy_val){.aux = names, .col = bind->ctx.n_cols};
        return cy_done(bind);
    }
    // A call that is the whole query returns what it yields, in the order of YIELD.
    if (frame->flags & CY_QF_ALONE) frame->keep[1] = aliases;
    if (where == 0 && frame->keep[1] != 0) {
        bind->value = (struct cy_val){.aux = frame->keep[1]};
        return cy_done(bind);
    }
    if (where == 0) return finish(bind);
    frame->state = 2;
    return cy_push_expr(bind, where, CY_EF_PREDICATE);
}

/* FOREACH (x IN list | updates): for each row, an Apply of the updates over each element, which adds no column. */
static cn_status foreach_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    if (frame->state == 0) return push_child(bind, frame, 1, 0);
    if (frame->state == 1) {
        struct cy_val got = bind->value;
        plan_ref body = 0;
        CN_TRY(cy_place(bind));
        CN_TRY(cy_ctx_save(bind, &frame->keep[0]));
        CN_TRY(cy_ctx_nested(bind));
        struct plan_unwind record = {.list = got.expr, .out_col = bind->ctx.n_cols};
        CN_TRY(cy_node(bind, PLAN_OP_UNWIND, bind->ctx.plan, &record, sizeof record, &bind->ctx.plan));
        CN_TRY(bind_scope_push(bind->binder));
        struct cy_type type = {got.type.elem != 0 ? got.type.elem : CY_ANY, 0};
        CN_TRY(declare_at(bind, &frame->node, 0, type, bind->ctx.n_cols++));
        CN_TRY(cy_child(bind, &frame->node, 2, &body));
        frame->state = 2;
        return cy_push(bind, CY_F_QUERY, body, CY_QF_NO_RETURN | CY_QF_UPDATES_ONLY);
    }
    plan_ref inner = 0, outer = 0, apply = 0;
    CN_TRY(bind_scope_pop(bind->binder));
    CN_TRY(one_row(bind, bind->value.expr, &inner));
    CN_TRY(cy_ctx_restore(bind, frame->keep[0]));
    CN_TRY(cy_source(bind, &outer));
    CN_TRY(cy_apply(bind, outer, inner, bind->ctx.n_cols, PLAN_JOIN_INNER, PLAN_COL_NONE, &apply));
    bind->ctx.plan = apply;
    return finish(bind);
}

/* LOAD CSV [WITH HEADERS] FROM url AS row [FIELDTERMINATOR separator] */
static cn_status load_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    if (frame->state == 0) return push_child(bind, frame, 0, 0);
    if (frame->state == 1) {
        frame->keep[0] = bind->value.expr;
        return push_child(bind, frame, 2, 0);
    }
    plan_ref headers = 0, source = 0;
    bool with_headers = (frame->node.flags & CY_FLAG_HEADERS) != 0;
    val_ref flag = {.tag = with_headers ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    struct plan_load record = {.source = frame->keep[0]};
    CN_TRY(cy_const(bind, frame->node.offset, &flag, &headers));
    CN_TRY(cy_append(bind, &record.options, headers));
    CN_TRY(cy_append(bind, &record.options, bind->value.expr));
    CN_TRY(cy_place(bind));
    CN_TRY(cy_source(bind, &source));
    CN_TRY(cy_node(bind, PLAN_OP_LOAD, source, &record, sizeof record, &bind->ctx.plan));
    struct cy_type type = {with_headers ? CY_BIT(FMT_TAG_MAP) : CY_BIT(FMT_TAG_LIST), 0};
    CN_TRY(declare_at(bind, &frame->node, 1, type, bind->ctx.n_cols++));
    return finish(bind);
}

/* COPY ... FROM is the statement's only clause. Each item's source is bound, and each value of an item's map or of
 * OPTIONS is bound on its own, so its constness, type and enumerated value are checked by key. The maps are built here
 * as MAP expressions. CopyFrom is the plan, under a Result of the seven counts, which query_finish adds. COPY (query)
 * TO binds the query, then its target and map in the same way: FileWrite over the query, under rows_written. COPY GRAPH
 * [name] TO binds the graph's own query, chosen by the format literal. */
enum : uint8_t { CP_NEXT = 1, CP_SOURCE, CP_PAIR, CP_VALUE, CP_QUERY, CP_TARGET };
/* The frame->index of an export: whether its format is the literal 'parquet'; for COPY GRAPH, whether it is 'graphml'
 * or an RDF format, else CSV. */
enum : uint32_t { EXPORT_COLUMNAR = 1, GRAPH_GRAPHML, GRAPH_RDF };
enum : uint8_t {
    COPY_IN_NODE = 1,
    COPY_IN_REL = 2,
    COPY_IN_ITEM = COPY_IN_NODE | COPY_IN_REL,
    COPY_IN_OPTIONS = 4,
    COPY_IN_EXPORT = 8,
    COPY_IN_GRAPH = 16,
    COPY_IN_TEXT = COPY_IN_ITEM | COPY_IN_EXPORT | COPY_IN_GRAPH
};
enum : uint8_t { COPY_STRING = 1, COPY_BOOL, COPY_INT, COPY_LIST, COPY_NAMES, COPY_MAP };
enum : uint32_t { COPY_NAME_MAX = 64, COPY_MESSAGE_MAX = 512 };

static const char *const copy_formats[] = {"csv",        "tsv",     "edges",  "jsonl",  "json",    "parquet",
                                           "ntriples",   "nquads",  "turtle", "trig",   "arrow_c", "arrow_stream",
                                           "arrow_file", "graphml", "rdfxml", "jsonld", nullptr};
static const char *const copy_codecs[] = {"none", "gzip", "zstd", nullptr};
static const char *const copy_export_codecs[] = {"none", "gzip", "snappy", nullptr};
static const char *const copy_graph_formats[] = {"csv",  "graphml", "ntriples", "nquads", "turtle",
                                                 "trig", "rdfxml",  "jsonld",   nullptr};
static const char *const copy_duplicates[] = {"error", "first", "last", nullptr};
static const char *const copy_missing[] = {"error", "reject", "create", nullptr};
static const char *const copy_on_error[] = {"stop", "skip", nullptr};

struct copy_key {
    const char *name;
    uint8_t scope;
    uint8_t shape;
    bool one_char;
    const char *const *values; /* the values a string literal may take; nullptr for any */
};

/* The keys of items (the reader options of io_options that a statement sets, then the item's own keys) and of
 * OPTIONS. */
static const struct copy_key copy_keys[] = {
    {"all_text", COPY_IN_ITEM, COPY_BOOL, false, nullptr},
    {"base_iri", COPY_IN_ITEM, COPY_STRING, false, nullptr},
    {"batch_rows", COPY_IN_OPTIONS, COPY_INT, false, nullptr},
    {"bulk", COPY_IN_OPTIONS, COPY_BOOL, false, nullptr},
    {"columns", COPY_IN_ITEM, COPY_LIST, false, nullptr},
    {"comment", COPY_IN_ITEM, COPY_STRING, true, nullptr},
    {"delimiter", COPY_IN_TEXT, COPY_STRING, true, nullptr},
    {"duplicates", COPY_IN_OPTIONS, COPY_STRING, false, copy_duplicates},
    {"encoding", COPY_IN_ITEM, COPY_STRING, false, nullptr},
    {"escape", COPY_IN_TEXT, COPY_STRING, true, nullptr},
    {"format", COPY_IN_TEXT, COPY_STRING, false, copy_formats},
    {"from", COPY_IN_REL, COPY_NAMES, false, nullptr},
    {"from_label", COPY_IN_REL, COPY_STRING, false, nullptr},
    {"graph", COPY_IN_OPTIONS, COPY_STRING, false, nullptr},
    {"header", COPY_IN_TEXT, COPY_BOOL, false, nullptr},
    {"key", COPY_IN_NODE, COPY_NAMES, false, nullptr},
    {"key_label", COPY_IN_NODE, COPY_STRING, false, nullptr},
    {"label_column", COPY_IN_NODE, COPY_STRING, false, nullptr},
    {"missing", COPY_IN_OPTIONS, COPY_STRING, false, copy_missing},
    {"null_text", COPY_IN_TEXT, COPY_STRING, false, nullptr},
    {"on_error", COPY_IN_ITEM | COPY_IN_OPTIONS, COPY_STRING, false, copy_on_error},
    {"outer_codec", COPY_IN_ITEM, COPY_STRING, false, copy_codecs},
    {"outer_codec", COPY_IN_EXPORT | COPY_IN_GRAPH, COPY_STRING, false, copy_export_codecs},
    {"properties", COPY_IN_ITEM, COPY_MAP, false, nullptr},
    {"quote", COPY_IN_TEXT, COPY_STRING, true, nullptr},
    {"reject", COPY_IN_OPTIONS, COPY_STRING, false, nullptr},
    {"reject_limit", COPY_IN_OPTIONS, COPY_INT, false, nullptr},
    {"relationships", COPY_IN_GRAPH, COPY_STRING, false, nullptr},
    {"skip", COPY_IN_ITEM, COPY_LIST, false, nullptr},
    {"to", COPY_IN_REL, COPY_NAMES, false, nullptr},
    {"to_label", COPY_IN_REL, COPY_STRING, false, nullptr},
    {"type_column", COPY_IN_REL, COPY_STRING, false, nullptr},
    {"types", COPY_IN_ITEM, COPY_MAP, false, nullptr},
};

/* The seven counts of a load, in the order of struct ld_result. */
static const char *const copy_counts[] = {"rows_read",     "nodes_loaded",       "rels_loaded",  "quads_loaded",
                                          "rows_rejected", "duplicates_dropped", "nodes_created"};

struct copy_name {
    uint8_t text[COPY_NAME_MAX];
    uint64_t len;
};

static cn_status copy_name_read(struct cy_bind *bind, const struct lang_ast *node, struct copy_name *out)
{
    uint64_t len = 0;
    CN_TRY(cy_text(bind, node, out->text, (uint32_t)sizeof out->text, &len));
    out->len = len < sizeof out->text ? len : sizeof out->text;
    return CN_OK;
}

static bool copy_is(const struct copy_name *name, const char *word)
{
    size_t n = strlen(word);
    return name->len == n && memcmp(name->text, word, n) == 0;
}

static cn_status copy_fail(struct cy_bind *bind, const struct copy_name *name, uint32_t detail, uint64_t pos,
                           const char *reason)
{
    char message[COPY_MESSAGE_MAX];
    (void)snprintf(message, sizeof message, "COPY key '%.*s' %s", (int)name->len, (const char *)name->text, reason);
    return cy_fail(bind, CN_ERR_SEMANTIC, detail, pos, message);
}

static cn_status copy_fail_values(struct cy_bind *bind, const struct copy_name *name, uint64_t pos,
                                  const char *const *values)
{
    char message[COPY_MESSAGE_MAX];
    size_t used = (size_t)snprintf(message, sizeof message, "COPY key '%.*s' takes one of", (int)name->len,
                                   (const char *)name->text);
    for (const char *const *value = values; *value != nullptr && used < sizeof message; value++) {
        int n = snprintf(message + used, sizeof message - used, " '%s'", *value);
        used += n > 0 ? (size_t)n : 0;
    }
    if (used >= sizeof message) used = sizeof message - 1;
    message[used] = 0;
    return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, pos, message);
}

/* Whether the type of a bound value fits a shape. The type of a parameter is not known yet, so it fits. */
static bool copy_fits(struct cy_type type, uint8_t shape)
{
    if (!cy_type_known(type)) return true;
    uint32_t allowed = CY_NULL;
    switch (shape) {
    case COPY_STRING: allowed = CY_NULL | CY_BIT(FMT_TAG_STRING); break;
    case COPY_BOOL: allowed = CY_NULL | CY_BOOL; break;
    case COPY_INT: allowed = CY_NULL | CY_BIT(FMT_TAG_INTEGER); break;
    case COPY_LIST: allowed = CY_NULL | CY_BIT(FMT_TAG_LIST); break;
    case COPY_MAP: allowed = CY_NULL | CY_BIT(FMT_TAG_MAP); break;
    case COPY_NAMES: allowed = CY_NULL | CY_BIT(FMT_TAG_STRING) | CY_BIT(FMT_TAG_LIST); break;
    default: break;
    }
    if ((type.tags & ~allowed) != 0) return false;
    if (shape == COPY_NAMES || shape == COPY_LIST) {
        uint32_t elems = CY_NULL | CY_BIT(FMT_TAG_STRING);
        if (type.elem != 0 && type.elem != CY_ANY && (type.elem & ~elems) != 0) return false;
    }
    return true;
}

/* The row of the key for scope, else the key's first row, so that a key that belongs elsewhere is reported as such. */
static const struct copy_key *copy_find(const struct copy_name *name, uint32_t scope)
{
    const struct copy_key *named = nullptr;
    for (size_t i = 0; i < sizeof copy_keys / sizeof copy_keys[0]; i++) {
        if (!copy_is(name, copy_keys[i].name)) continue;
        if (copy_keys[i].scope & scope) return &copy_keys[i];
        if (named == nullptr) named = &copy_keys[i];
    }
    return named;
}

/* Whether map of item names key word. */
static cn_status copy_has_key(struct cy_bind *bind, const struct lang_ast *map, const char *word, bool *found)
{
    uint64_t count = 0;
    *found = false;
    CN_TRY(cy_count(bind, map, &count));
    for (uint64_t i = 0; i < count && !*found; i += 2) {
        plan_ref key = 0;
        struct lang_ast node;
        struct copy_name name;
        CN_TRY(cy_child(bind, map, i, &key));
        CN_TRY(cy_ast(bind, key, &node));
        CN_TRY(copy_name_read(bind, &node, &name));
        *found = copy_is(&name, word);
    }
    return CN_OK;
}

/* An item: it is a relationship when its map names from and to, and it then takes one name, its type. */
static cn_status copy_item_check(struct cy_bind *bind, const struct lang_ast *item, uint8_t *scope)
{
    plan_ref names_ref = 0, map = 0;
    struct lang_ast names, map_node;
    uint64_t n_names = 0;
    bool from = false, to = false;
    CN_TRY(cy_child(bind, item, 0, &names_ref));
    CN_TRY(cy_ast(bind, names_ref, &names));
    CN_TRY(cy_count(bind, &names, &n_names));
    *scope = COPY_IN_NODE;
    CN_TRY(cy_child(bind, item, 2, &map));
    if (map == 0) return CN_OK;
    CN_TRY(cy_ast(bind, map, &map_node));
    if (map_node.kind != LANG_AST_MAP) return CN_OK;
    CN_TRY(copy_has_key(bind, &map_node, "from", &from));
    CN_TRY(copy_has_key(bind, &map_node, "to", &to));
    if (!(from && to)) return CN_OK;
    *scope = COPY_IN_REL;
    if (n_names != 1) {
        struct copy_name name = {.len = 4, .text = {'f', 'r', 'o', 'm'}};
        return copy_fail(bind, &name, CY_DETAIL_UNEXPECTED_SYNTAX, names.offset,
                         "belongs to a relationship item, which takes one name (its type)");
    }
    return CN_OK;
}

/* The map of the clause at the cursor: the map of OPTIONS, or the map of the item at the cursor. */
static cn_status copy_map_of(struct cy_bind *bind, const struct cy_bind_frame *frame, plan_ref *map)
{
    plan_ref child = 0;
    struct lang_ast node;
    if (frame->vflags == COPY_IN_EXPORT || frame->vflags == COPY_IN_GRAPH) return cy_child(bind, &frame->node, 2, map);
    CN_TRY(cy_child(bind, &frame->node, frame->index, &child));
    CN_TRY(cy_ast(bind, child, &node));
    return cy_child(bind, &node, frame->vflags == COPY_IN_OPTIONS ? 0 : 2, map);
}

/* A pair of the map being walked: the name and table row of its key, and the syntax of its value. */
struct copy_pair {
    struct copy_name name;
    const struct copy_key *entry;
    struct lang_ast key;
    struct lang_ast value;
    plan_ref value_ref;
};

static cn_status copy_pair_at(struct cy_bind *bind, const struct cy_bind_frame *frame, struct copy_pair *pair,
                              bool *more)
{
    plan_ref map = 0, key = 0;
    struct lang_ast map_node;
    uint64_t count = 0, at = 2 * (uint64_t)frame->extra;
    CN_TRY(copy_map_of(bind, frame, &map));
    CN_TRY(cy_ast(bind, map, &map_node));
    CN_TRY(cy_count(bind, &map_node, &count));
    *more = at < count;
    if (!*more) return CN_OK;
    CN_TRY(cy_child(bind, &map_node, at, &key));
    CN_TRY(cy_ast(bind, key, &pair->key));
    CN_TRY(copy_name_read(bind, &pair->key, &pair->name));
    pair->entry = copy_find(&pair->name, frame->vflags);
    CN_TRY(cy_child(bind, &map_node, at + 1, &pair->value_ref));
    return cy_ast(bind, pair->value_ref, &pair->value);
}

/* Starts the walk of a map. Its MAP expression is built pair by pair, and scope says which keys it takes. */
static cn_status copy_map_start(struct cy_bind *bind, struct cy_bind_frame *frame, plan_ref map, uint8_t scope)
{
    struct lang_ast node;
    CN_TRY(cy_ast(bind, map, &node));
    if (node.kind != LANG_AST_MAP)
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, node.offset,
                       "COPY takes a map literal of options");
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_MAP, 0, 0, 0, &frame->out));
    frame->extra = 0;
    frame->vflags = scope;
    frame->state = CP_PAIR;
    return CN_OK;
}

/* The item at the cursor, once its source and map are walked: adds one plan_copy_item to the items. */
static cn_status copy_item_done(struct cy_bind *bind, struct cy_bind_frame *frame, plan_ref map, uint8_t scope)
{
    plan_ref child = 0, names_ref = 0, record_ref = 0;
    struct lang_ast item, names;
    struct plan_copy_item record = {0};
    uint64_t count = 0;
    CN_TRY(cy_child(bind, &frame->node, frame->index, &child));
    CN_TRY(cy_ast(bind, child, &item));
    CN_TRY(cy_child(bind, &item, 0, &names_ref));
    CN_TRY(cy_ast(bind, names_ref, &names));
    CN_TRY(cy_count(bind, &names, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref name_ref = 0, name_record = 0;
        struct lang_ast name;
        CN_TRY(cy_child(bind, &names, i, &name_ref));
        CN_TRY(cy_ast(bind, name_ref, &name));
        CN_TRY(cy_name(bind, &name, scope == COPY_IN_REL ? FMT_NAME_RTYPE : FMT_NAME_LABEL, &name_record));
        CN_TRY(cy_append(bind, &record.names, name_record));
    }
    record.source = frame->keep[2];
    record.options = map;
    CN_TRY(cy_new(bind, &record, sizeof record, &record_ref));
    CN_TRY(cy_append(bind, &frame->keep[0], record_ref));
    frame->keep[2] = 0;
    frame->index++;
    frame->state = CP_NEXT;
    return CN_OK;
}

/* The statement's plan: CopyFrom, which writes the target graph and the names of the catalog, under the seven
 * counts. */
static cn_status copy_finish(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct plan_copy_from record = {.items = frame->keep[0], .options = frame->keep[1], .reject = frame->keep[2]};
    plan_ref names = 0;
    CN_TRY(cy_node(bind, PLAN_OP_COPY_FROM, 0, &record, sizeof record, &bind->ctx.plan));
    CN_TRY(plan_effect_add(bind->arena, bind->ctx.plan, true, PLAN_EFFECT_GRAPH, bind->graph));
    CN_TRY(plan_effect_add(bind->arena, bind->ctx.plan, true, PLAN_EFFECT_CATALOG, PLAN_ID_ANY));
    for (uint32_t i = 0; i < sizeof copy_counts / sizeof copy_counts[0]; i++) {
        plan_ref name = 0;
        CN_TRY(cy_name_bytes(bind, (const uint8_t *)copy_counts[i], strlen(copy_counts[i]), 0, &name));
        CN_TRY(cy_append(bind, &names, name));
    }
    bind->value = (struct cy_val){.aux = names, .col = (uint32_t)(sizeof copy_counts / sizeof copy_counts[0])};
    return cy_done(bind);
}

static bool copy_text_is(const uint8_t *text, uint64_t len, const char *word)
{
    return len == strlen(word) && memcmp(text, word, len) == 0;
}

/* The one column a file write gives. */
static cn_status rows_written(struct cy_bind *bind)
{
    static const char text[] = "rows_written";
    plan_ref names = 0, name = 0;
    CN_TRY(cy_name_bytes(bind, (const uint8_t *)text, sizeof text - 1, 0, &name));
    CN_TRY(cy_append(bind, &names, name));
    bind->value = (struct cy_val){.aux = names, .col = 1};
    return cy_done(bind);
}

/* The export's plan: a FileWrite over the query. For Parquet and Arrow IPC, named by a literal, it is a ParquetWrite
 * over a Sort, by group, column and row, of the cells that a ParquetTranspose cuts from the query. */
static cn_status export_finish(struct cy_bind *bind, const struct cy_bind_frame *frame, plan_ref map)
{
    struct plan_file_write record = {.target = frame->keep[0], .options = map, .names = frame->keep[2]};
    plan_ref input = frame->keep[1];
    uint16_t kind = PLAN_OP_FILE_WRITE;
    if (frame->index == EXPORT_COLUMNAR) {
        struct plan_sort sort = {0};
        for (uint32_t col = 0; col < 3; col++) {
            plan_ref key = 0;
            struct plan_sort_key record_key = {0};
            CN_TRY(cy_column(bind, col, &record_key.expr));
            CN_TRY(cy_new(bind, &record_key, sizeof record_key, &key));
            CN_TRY(cy_append(bind, &sort.keys, key));
        }
        CN_TRY(cy_node(bind, PLAN_OP_PARQUET_TRANSPOSE, input, &record, sizeof record, &input));
        CN_TRY(cy_node(bind, PLAN_OP_SORT, input, &sort, sizeof sort, &input));
        kind = PLAN_OP_PARQUET_WRITE;
    }
    CN_TRY(cy_node(bind, kind, input, &record, sizeof record, &bind->ctx.plan));
    return rows_written(bind);
}

/* The query of COPY GRAPH, with its own columns from 0: Scans of the graph, Projects of expressions over them, and
 * Unions. */

static cn_status graph_call(struct cy_bind *bind, const char *name, plan_ref arg, plan_ref *out)
{
    return cy_call(bind, 0, name, &arg, 1, out);
}

static cn_status graph_scan(struct cy_bind *bind, uint8_t element, uint64_t graph, plan_ref *out)
{
    struct plan_scan scan = {.element = element, .graph = graph};
    CN_TRY(cy_node(bind, PLAN_OP_SCAN, 0, &scan, sizeof scan, out));
    CN_TRY(cy_effect(bind, *out, false,
                     element == PLAN_ELEMENT_NODE ? PLAN_EFFECT_NODE_EXISTENCE : PLAN_EFFECT_REL_EXISTENCE));
    CN_TRY(cy_effect(bind, *out, false, PLAN_EFFECT_LABEL));
    return cy_effect(bind, *out, false, PLAN_EFFECT_PROP_KEY);
}

/* A Project of items, each given by a character: 'c' for column 0 of the input, 'k' for column 1, 'n' for null, a digit
 * for that integer, or 'x' for the next of exprs. */
static cn_status graph_project(struct cy_bind *bind, plan_ref input, const char *items, const plan_ref *exprs,
                               plan_ref *out)
{
    const val_ref null = {.tag = FMT_TAG_NULL};
    struct plan_project record = {0};
    for (const char *item = items; *item != '\0'; item++) {
        plan_ref expr = 0;
        if (*item == 'c' || *item == 'k')
            CN_TRY(cy_column(bind, *item == 'c' ? 0 : 1, &expr));
        else if (*item == 'n')
            CN_TRY(cy_const(bind, 0, &null, &expr));
        else if (*item == 'x')
            expr = *exprs++;
        else
            CN_TRY(cy_int(bind, *item - '0', &expr));
        CN_TRY(cy_append(bind, &record.items, expr));
    }
    return cy_node(bind, PLAN_OP_PROJECT, input, &record, sizeof record, out);
}

/* A Union of the branches in their order, each giving its columns 0 to n_cols - 1. */
static cn_status graph_union(struct cy_bind *bind, const plan_ref *branches, uint32_t n, uint32_t n_cols, plan_ref *out)
{
    struct plan_set_op record = {0};
    for (uint32_t i = 0; i < n; i++) {
        plan_ref columns = 0;
        for (uint32_t col = 0; col < n_cols; col++) CN_TRY(cy_append(bind, &columns, col));
        CN_TRY(cy_append(bind, &record.columns, columns));
    }
    CN_TRY(cy_node(bind, PLAN_OP_UNION, branches[0], &record, sizeof record, out));
    for (uint32_t i = 1; i < n; i++) CN_TRY(plan_node_child_add(bind->arena, *out, branches[i]));
    return cy_node_set(bind, *out, PLAN_NODE_ORDERED_BRANCHES, 0, 0, 0);
}

/* (domain, key, value) for each property of each element of the kind: domain 1 for nodes, 2 for relationships. */
static cn_status graph_keys(struct cy_bind *bind, uint8_t element, uint64_t graph, plan_ref *out)
{
    plan_ref element_col = 0, key_col = 0, value = 0;
    struct plan_unwind unwind = {.out_col = 1};
    CN_TRY(graph_scan(bind, element, graph, out));
    CN_TRY(cy_column(bind, 0, &element_col));
    CN_TRY(graph_call(bind, "keys", element_col, &unwind.list));
    CN_TRY(cy_node(bind, PLAN_OP_UNWIND, *out, &unwind, sizeof unwind, out));
    CN_TRY(cy_column(bind, 0, &element_col));
    CN_TRY(cy_column(bind, 1, &key_col));
    CN_TRY(cy_expr2(bind, PLAN_EXPR_INDEX, 0, element_col, key_col, &value));
    return graph_project(bind, *out, element == PLAN_ELEMENT_NODE ? "1kx" : "2kx", &value, out);
}

/* The rows that plan_file_write describes for graph 1: the keys sorted by domain and name, then the nodes, then the
 * relationships. */
static cn_status graph_lpg(struct cy_bind *bind, uint64_t graph, plan_ref *out)
{
    plan_ref parts[3] = {0}, exprs[4] = {0}, col = 0, ends[2] = {0};
    struct plan_sort sort = {0};
    CN_TRY(graph_keys(bind, PLAN_ELEMENT_NODE, graph, &parts[0]));
    CN_TRY(graph_keys(bind, PLAN_ELEMENT_RELATIONSHIP, graph, &parts[1]));
    CN_TRY(graph_union(bind, parts, 2, 3, &parts[0]));
    for (uint32_t i = 0; i < 2; i++) {
        plan_ref key = 0;
        struct plan_sort_key record = {0};
        CN_TRY(cy_column(bind, i, &record.expr));
        CN_TRY(cy_new(bind, &record, sizeof record, &key));
        CN_TRY(cy_append(bind, &sort.keys, key));
    }
    CN_TRY(cy_node(bind, PLAN_OP_SORT, parts[0], &sort, sizeof sort, &parts[0]));
    CN_TRY(cy_column(bind, 2, &col));
    CN_TRY(graph_project(bind, parts[0], "0cknnx", &col, &parts[0]));
    CN_TRY(graph_scan(bind, PLAN_ELEMENT_NODE, graph, &parts[1]));
    CN_TRY(cy_column(bind, 0, &col));
    CN_TRY(graph_call(bind, "id", col, &exprs[0]));
    CN_TRY(graph_call(bind, "labels", col, &exprs[1]));
    CN_TRY(graph_call(bind, "properties", col, &exprs[2]));
    CN_TRY(graph_project(bind, parts[1], "1xxnnx", exprs, &parts[1]));
    CN_TRY(graph_scan(bind, PLAN_ELEMENT_RELATIONSHIP, graph, &parts[2]));
    CN_TRY(cy_column(bind, 0, &col));
    CN_TRY(graph_call(bind, "id", col, &exprs[0]));
    CN_TRY(graph_call(bind, "type", col, &exprs[1]));
    CN_TRY(graph_call(bind, "startNode", col, &ends[0]));
    CN_TRY(graph_call(bind, "endNode", col, &ends[1]));
    CN_TRY(graph_call(bind, "id", ends[0], &exprs[2]));
    CN_TRY(graph_call(bind, "id", ends[1], &exprs[3]));
    plan_ref props = 0;
    CN_TRY(graph_call(bind, "properties", col, &props));
    const plan_ref rel_exprs[5] = {exprs[0], exprs[1], exprs[2], exprs[3], props};
    CN_TRY(graph_project(bind, parts[2], "2xxxxx", rel_exprs, &parts[2]));
    return graph_union(bind, parts, 3, 6, out);
}

/* The graph's quads: those of its default graph, with a null graph, then those of its named graphs. */
static cn_status graph_rdf(struct cy_bind *bind, uint64_t graph, plan_ref *out)
{
    plan_ref scans[2] = {0};
    for (uint32_t i = 0; i < 2; i++) {
        struct plan_quad quad = {0};
        struct plan_scan scan = {.element = PLAN_ELEMENT_QUAD, .graph = graph};
        if (i == 1) CN_TRY(cy_expr_new(bind, PLAN_EXPR_WILDCARD, 0, 0, 0, &quad.g));
        CN_TRY(cy_new(bind, &quad, sizeof quad, &scan.quad));
        CN_TRY(cy_node(bind, PLAN_OP_SCAN, 0, &scan, sizeof scan, &scans[i]));
        CN_TRY(plan_effect_add(bind->arena, scans[i], false, PLAN_EFFECT_GRAPH, PLAN_ID_ANY));
    }
    return graph_union(bind, scans, 2, 4, out);
}

/* The FileWrite of COPY GRAPH: over the quads for an RDF format, else over the rows of the graph's elements. */
static cn_status graph_finish(struct cy_bind *bind, const struct cy_bind_frame *frame, plan_ref map)
{
    static const char *const rdf_names[] = {"subject", "predicate", "object", "graph"};
    static const char *const lpg_names[] = {"kind", "id", "labels", "start", "end", "properties"};
    const bool rdf = frame->index == GRAPH_RDF;
    struct plan_file_write record = {
        .target = frame->keep[0], .options = map, .relationships = frame->keep[2], .graph = rdf ? 0 : 1};
    plan_ref input = 0, name = 0;
    CN_TRY(rdf ? graph_rdf(bind, frame->keep[1], &input) : graph_lpg(bind, frame->keep[1], &input));
    for (uint32_t i = 0; i < (rdf ? 4u : 6u); i++) {
        const char *word = rdf ? rdf_names[i] : lpg_names[i];
        CN_TRY(cy_name_bytes(bind, (const uint8_t *)word, strlen(word), 0, &name));
        CN_TRY(cy_append(bind, &record.names, name));
    }
    CN_TRY(cy_node(bind, PLAN_OP_FILE_WRITE, input, &record, sizeof record, &bind->ctx.plan));
    return rows_written(bind);
}

static cn_status copy_pair(struct cy_bind *bind, struct cy_bind_frame *frame);
static cn_status copy_value(struct cy_bind *bind, struct cy_bind_frame *frame);

/* The bound target of COPY ... TO, which is a constant or a parameter, and then its map, walked in scope. */
static cn_status copy_target(struct cy_bind *bind, struct cy_bind_frame *frame, uint8_t scope)
{
    plan_ref child = 0;
    struct lang_ast target;
    CN_TRY(cy_child(bind, &frame->node, 1, &child));
    CN_TRY(cy_ast(bind, child, &target));
    if (!(bind->value.flags & CY_V_CONST) || !copy_fits(bind->value.type, COPY_STRING))
        return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_ARGUMENT_TYPE, target.offset,
                       "COPY TO takes a path or a parameter bound to a host sink");
    frame->keep[0] = bind->value.expr;
    CN_TRY(cy_child(bind, &frame->node, 2, &child));
    if (child != 0) return copy_map_start(bind, frame, child, scope);
    return scope == COPY_IN_GRAPH ? graph_finish(bind, frame, 0) : export_finish(bind, frame, 0);
}

/* COPY (query) TO target [map]: the query, in a scope of its own, then the target. */
static cn_status export_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref child = 0;
    if (frame->state == 0) {
        CN_TRY(cy_child(bind, &frame->node, 0, &child));
        CN_TRY(cy_place(bind));
        CN_TRY(cy_ctx_save(bind, &frame->keep[0]));
        // COPY is its statement's only clause: the query has no outer row, so it is bound as a statement of its own,
        // from no input, and plans like one.
        bind->ctx = (struct cy_ctx){.part = ++bind->next_id, .id = bind->next_id};
        frame->state = CP_QUERY;
        return cy_push(bind, CY_F_QUERY, child, 0);
    }
    if (frame->state == CP_QUERY) {
        frame->keep[1] = bind->value.expr;
        frame->keep[2] = bind->value.aux;
        CN_TRY(cy_ctx_restore(bind, frame->keep[0]));
        CN_TRY(cy_child(bind, &frame->node, 1, &child));
        frame->state = CP_TARGET;
        return cy_push_expr(bind, child, 0);
    }
    if (frame->state == CP_TARGET) return copy_target(bind, frame, COPY_IN_EXPORT);
    if (frame->state == CP_PAIR) return copy_pair(bind, frame);
    return copy_value(bind, frame);
}

/* COPY GRAPH [name] TO target [map]: the named graph, or else the statement's graph, is kept in keep[1]; then comes the
 * target. */
static cn_status graph_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    plan_ref child = 0;
    if (frame->state == 0) {
        uint64_t graph = bind->graph;
        CN_TRY(cy_child(bind, &frame->node, 0, &child));
        if (child != 0) {
            struct lang_ast name;
            CN_TRY(cy_ast(bind, child, &name));
            CN_TRY(cy_graph_resolve(bind, &name, &graph));
        }
        frame->keep[1] = graph;
        frame->keep[2] = 0;
        frame->index = 0;
        CN_TRY(cy_child(bind, &frame->node, 1, &child));
        frame->state = CP_TARGET;
        return cy_push_expr(bind, child, 0);
    }
    if (frame->state == CP_TARGET) return copy_target(bind, frame, COPY_IN_GRAPH);
    if (frame->state == CP_PAIR) return copy_pair(bind, frame);
    return copy_value(bind, frame);
}

/* The next pair of the map being walked: its key is checked and its value is bound. */
static cn_status copy_pair(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct copy_pair pair;
    bool more = false;
    CN_TRY(copy_pair_at(bind, frame, &pair, &more));
    if (!more) {
        if (frame->vflags == COPY_IN_EXPORT) return export_finish(bind, frame, frame->out);
        if (frame->vflags == COPY_IN_GRAPH) return graph_finish(bind, frame, frame->out);
        if (frame->vflags == COPY_IN_OPTIONS) {
            frame->keep[1] = frame->out;
            frame->index++;
            frame->state = CP_NEXT;
            return CN_OK;
        }
        return copy_item_done(bind, frame, frame->out, (uint8_t)frame->vflags);
    }
    if (pair.entry == nullptr)
        return copy_fail(bind, &pair.name, CY_DETAIL_UNEXPECTED_SYNTAX, pair.key.offset, "is not a key of COPY");
    if (!(pair.entry->scope & frame->vflags))
        return copy_fail(bind, &pair.name, CY_DETAIL_UNEXPECTED_SYNTAX, pair.key.offset, "does not apply here");
    frame->state = CP_VALUE;
    return cy_push_expr(bind, pair.value_ref, 0);
}

/* The bound value of the pair at the cursor. It must be constant, have the right type and, when it is a literal, be an
 * allowed value. */
static cn_status copy_value(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    struct copy_pair pair;
    struct cy_val got = bind->value;
    plan_ref name = 0, entry = 0;
    bool more = false;
    CN_TRY(copy_pair_at(bind, frame, &pair, &more));
    if (!(got.flags & CY_V_CONST))
        return copy_fail(bind, &pair.name, CY_DETAIL_INVALID_ARGUMENT_TYPE, pair.key.offset,
                         "must be a constant or a parameter");
    if (!copy_fits(got.type, pair.entry->shape))
        return copy_fail(bind, &pair.name, CY_DETAIL_INVALID_ARGUMENT_TYPE, pair.key.offset,
                         "has a value of another type");
    const bool literal = pair.value.kind == LANG_AST_LITERAL && (uint16_t)(pair.value.token >> 16) == LANG_TOK_STRING;
    // COPY GRAPH's plan depends on its format.
    const bool graph_format = frame->vflags == COPY_IN_GRAPH && copy_is(&pair.name, "format");
    if (graph_format && !literal)
        return copy_fail(bind, &pair.name, CY_DETAIL_INVALID_ARGUMENT_TYPE, pair.key.offset,
                         "of COPY GRAPH must be a string literal");
    if (literal) {
        const char *const *values = graph_format ? copy_graph_formats : pair.entry->values;
        uint8_t text[COPY_NAME_MAX];
        uint64_t len = 0;
        CN_TRY(cy_text(bind, &pair.value, text, (uint32_t)sizeof text, &len));
        if (frame->vflags == COPY_IN_EXPORT && copy_is(&pair.name, "format"))
            frame->index = copy_text_is(text, len, "parquet") || copy_text_is(text, len, "arrow_stream") ||
                                   copy_text_is(text, len, "arrow_file")
                               ? EXPORT_COLUMNAR
                               : 0;
        uint32_t code_point = 0;
        if (pair.entry->one_char && (len == 0 || len > 4 || base_utf8_next(text, (size_t)len, &code_point) != len))
            return copy_fail(bind, &pair.name, CY_DETAIL_INVALID_ARGUMENT_TYPE, pair.key.offset, "takes one character");
        if (values != nullptr) {
            uint32_t at = 0;
            while (values[at] != nullptr &&
                   !(len <= sizeof text && len == strlen(values[at]) && memcmp(text, values[at], len) == 0))
                at++;
            if (values[at] == nullptr) return copy_fail_values(bind, &pair.name, pair.key.offset, values);
            if (graph_format) frame->index = at == 0 ? 0 : at == 1 ? GRAPH_GRAPHML : GRAPH_RDF;
        }
    }
    // The relationships file of a CSV pair is a second target, which may be a host sink. So is the reject target of a
    // load. OPTIONS come after every item, so keep[2] is free.
    if ((frame->vflags == COPY_IN_GRAPH && copy_is(&pair.name, "relationships")) ||
        (frame->vflags == COPY_IN_OPTIONS && copy_is(&pair.name, "reject"))) {
        frame->keep[2] = got.expr;
        frame->extra++;
        frame->state = CP_PAIR;
        return CN_OK;
    }
    CN_TRY(cy_name(bind, &pair.key, FMT_NAME_PROPERTY, &name));
    CN_TRY(cy_expr_new(bind, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, name, &entry));
    CN_TRY(cy_expr_add(bind, entry, got.expr));
    CN_TRY(cy_expr_add(bind, frame->out, entry));
    frame->extra++;
    frame->state = CP_PAIR;
    return CN_OK;
}

/* COPY: the items in order, then the OPTIONS map. */
static cn_status copy_step(struct cy_bind *bind, struct cy_bind_frame *frame)
{
    if (frame->state == 0) {
        plan_ref first = 0;
        struct lang_ast node;
        if ((frame->flags & (CY_QF_TOP | CY_QF_ALONE)) != (CY_QF_TOP | CY_QF_ALONE))
            return cy_fail(bind, CN_ERR_SEMANTIC, CY_DETAIL_INVALID_CLAUSE_COMPOSITION, frame->node.offset,
                           "COPY must be the only clause of its statement");
        if (frame->node.flags & CY_FLAG_COPY_GRAPH) return graph_step(bind, frame);
        CN_TRY(cy_child(bind, &frame->node, 0, &first));
        CN_TRY(cy_ast(bind, first, &node));
        if (node.kind == CY_AST_QUERY) return export_step(bind, frame);
        frame->state = CP_NEXT;
    }
    if (frame->node.flags & CY_FLAG_COPY_GRAPH) return graph_step(bind, frame);
    if (frame->state >= CP_QUERY || frame->vflags == COPY_IN_EXPORT) return export_step(bind, frame);
    if (frame->state == CP_NEXT) {
        if (frame->index >= frame->count) return copy_finish(bind, frame);
        plan_ref child = 0, source = 0, map = 0;
        struct lang_ast node;
        uint8_t scope = 0;
        CN_TRY(cy_child(bind, &frame->node, frame->index, &child));
        CN_TRY(cy_ast(bind, child, &node));
        if (node.kind == CY_AST_COPY_ITEM) {
            CN_TRY(copy_item_check(bind, &node, &scope));
            CN_TRY(cy_child(bind, &node, 1, &source));
            frame->state = CP_SOURCE;
            return cy_push_expr(bind, source, 0);
        }
        CN_TRY(cy_child(bind, &node, 0, &map));
        return copy_map_start(bind, frame, map, COPY_IN_OPTIONS);
    }
    if (frame->state == CP_SOURCE) {
        plan_ref child = 0, map = 0;
        struct lang_ast node;
        uint8_t scope = 0;
        frame->keep[2] = bind->value.expr;
        CN_TRY(cy_child(bind, &frame->node, frame->index, &child));
        CN_TRY(cy_ast(bind, child, &node));
        CN_TRY(copy_item_check(bind, &node, &scope));
        CN_TRY(cy_child(bind, &node, 2, &map));
        if (map == 0) return copy_item_done(bind, frame, 0, scope);
        return copy_map_start(bind, frame, map, scope);
    }
    if (frame->state == CP_PAIR) return copy_pair(bind, frame);
    return copy_value(bind, frame);
}

cn_status cy_clause_step(struct cy_bind *bind)
{
    struct cy_bind_frame *frame = &bind->top;
    switch (frame->kind) {
    case CY_F_UNWIND: return unwind_step(bind, frame);
    case CY_F_FOREACH: return foreach_step(bind, frame);
    case CY_F_LOAD: return load_step(bind, frame);
    case CY_F_COPY: return copy_step(bind, frame);
    default: break;
    }
    plan_ref target = 0;
    struct lang_ast node;
    CN_TRY(cy_child(bind, &frame->node, 0, &target));
    CN_TRY(cy_ast(bind, target, &node));
    if (node.kind == LANG_AST_LIST) {
        if (frame->state == 0) CN_TRY(scope_check(bind, target));
        CN_TRY(cy_child(bind, &frame->node, 1, &target));
        return subquery_step(bind, frame, target);
    }
    if (node.kind == CY_AST_QUERY) return subquery_step(bind, frame, target);
    return procedure_step(bind, frame, target);
}
