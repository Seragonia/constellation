/* GraphQL lowering: turns the chosen operation over the stored schema's model into one ConstructTree plan. Each
 * selection set with object fields is Apply(LEFT, its own plan, its children), where the children are one sub-plan or
 * an ordered Union; columns are numbered in the final row, a child's after its parent's own. Open selection sets and
 * filter objects are explicit stacks in the arena, never C recursion. */
#include "gql_internal.h"

#include "fmt.h"
#include "mem.h"
#include "val.h"

#include <string.h>

enum : uint8_t { ARGS_DONE = 0, ARGS_READ, ARGS_WHERE, ARGS_REST, ARGS_INPUT, ARGS_LINK_WHERE };
/* gql_frame.mode: a query field, the mutation root, or one mutation field. */
enum : uint8_t { MODE_QUERY = 0, MODE_MUTATION, MODE_CREATE, MODE_UPDATE, MODE_DELETE };
enum : uint8_t { LINK_CONNECT = 1, LINK_DISCONNECT };

/* One selection set still being read. Named spreads also link to earlier spreads in this frame. */
struct gql_walk {
    plan_ref below, next, condition, row_type;
    plan_ref fragment, previous;
};

/* The fields of a frame by response key; sets holds the selection sets of every field merged under the key. chain is
 * the next field in the key's hash bucket, in the order in which the fields were added. */
struct gql_cfield {
    struct gql_span key;
    plan_ref field, sets, condition, row_type;
    uint64_t hash;
    plan_ref chain;
    plan_ref twin; /* the field on the next node type, where its selections differ by type */
};

/* An open selection set; type 0 is the query root. Its own plan has width columns from abs_start in the final row, with
 * the element in elem_col; the plans and widths of finished children wait for the Apply. The arguments of its field
 * (field_node) are read in arg_stage once its fields are collected, the where filter one step at a time. */
struct gql_frame {
    plan_ref below, type, sets, walk, fragments, cfields, plan, children, widths, tree_fields, tree_field;
    plan_ref field_node, where_top, where_value, order_value, first_value, after_value;
    plan_ref input_value, input_next, entry_next, write_field, saved_plan, saved_type, projections;
    plan_ref buckets; /* the cfields by the hash of their response key: n_buckets first fields of a chain, 0 for none */
    plan_ref twin;    /* the twin of the last field lowered, lowered next */
    uint64_t n_cfields, next, n_children, n_buckets;
    uint32_t abs_start, width, elem_col, child_width, saved_elem, saved_width;
    uint8_t started, arg_stage, list, by_id, mode, write_kind, intro;
};

static struct plan_arena *arena_of(struct gql_lower *lower)
{
    return lower->query->arena;
}

static struct lang_scanner *scanner_of(struct gql_lower *lower)
{
    return lower->query->syntax->scanner;
}

/* Sets an error that names up to two names in format. */
static cn_status fail(struct gql_lower *lower, cn_status code, uint8_t diag, uint64_t pos, const char *format,
                      const struct gql_source *first, const struct gql_source *second)
{
    return gql_fail(&lower->names, code, diag, pos, format, first, second);
}

static struct gql_source span_src(struct gql_lower *lower, struct gql_span span)
{
    return gql_source_span(scanner_of(lower), span);
}

static cn_status record_src(struct gql_lower *lower, plan_ref record, struct gql_source *out)
{
    return gql_source_of(&lower->names, record, out);
}

/* The name of a frame's type: the record of a model type, or Query or Mutation at the root. */
static cn_status type_name_src(struct gql_lower *lower, plan_ref type, struct gql_source *out)
{
    if (type == 0) {
        struct gql_node op_node;
        CN_TRY(gql_node_get(arena_of(lower), lower->operation, &op_node));
        *out = gql_source_text((op_node.flags & GQL_OP_MASK) == GQL_OP_MUTATION ? "Mutation" : "Query");
        return CN_OK;
    }
    struct gql_mtype record;
    CN_TRY(plan_arena_read(arena_of(lower), type, &record, sizeof record));
    return record_src(lower, record.name, out);
}

static cn_status spans_equal(struct gql_lower *lower, struct gql_span lhs, struct gql_span rhs, bool *equal)
{
    struct gql_source left = span_src(lower, lhs), right = span_src(lower, rhs);
    return gql_same(&lower->names, &left, &right, equal);
}

static cn_status node_new(struct plan_arena *arena, uint16_t oper, plan_ref input, const void *record, uint32_t bytes,
                          plan_ref *out)
{
    CN_TRY(plan_node_new(arena, oper, out));
    if (input != 0) CN_TRY(plan_node_child_add(arena, *out, input));
    if (bytes == 0) return CN_OK;
    plan_ref params = 0;
    struct plan_node *node = nullptr;
    CN_TRY(plan_arena_new(arena, record, bytes, &params));
    CN_TRY(plan_node_pin(arena, *out, &node));
    node->params = params;
    plan_node_unpin(arena, *out);
    return lang_reads(arena, oper, record, *out);
}

static cn_status node_join(struct plan_arena *arena, plan_ref ref, uint8_t join_kind, uint8_t flags)
{
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, ref, &node));
    node->join_kind = join_kind;
    node->flags |= flags;
    plan_node_unpin(arena, ref);
    return CN_OK;
}

static cn_status expr_new(struct plan_arena *arena, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux,
                          plan_ref *out)
{
    struct plan_expr expr = {.kind = kind,
                             .op = oper,
                             .arg = arg,
                             .aux = aux,
                             .type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_NULLABLE}};
    return plan_arena_new(arena, &expr, sizeof expr, out);
}

static cn_status expr_child(struct plan_arena *arena, plan_ref ref, plan_ref child)
{
    struct plan_expr expr;
    CN_TRY(plan_arena_read(arena, ref, &expr, sizeof expr));
    CN_TRY(plan_list_append(arena, &expr.children, child));
    expr.child_count++;
    return plan_arena_write(arena, ref, &expr, sizeof expr);
}

/* An expression of kind over one or two children (second may be 0). */
static cn_status expr_of(struct plan_arena *arena, uint8_t kind, uint8_t oper, plan_ref first, plan_ref second,
                         plan_ref *out)
{
    CN_TRY(expr_new(arena, kind, oper, 0, 0, out));
    CN_TRY(expr_child(arena, *out, first));
    return second != 0 ? expr_child(arena, *out, second) : CN_OK;
}

static cn_status column_expr(struct plan_arena *arena, uint64_t col, plan_ref *out)
{
    return expr_new(arena, PLAN_EXPR_COLUMN, 0, col, 0, out);
}

/* The first child of kind among the children from first, or 0 when there is none. */
static cn_status find_child(struct plan_arena *arena, plan_ref first, uint8_t kind, plan_ref *out)
{
    struct gql_node node;
    *out = 0;
    for (plan_ref ref = first; ref != 0; ref = node.next) {
        CN_TRY(gql_node_get(arena, ref, &node));
        if (node.kind == kind) {
            *out = ref;
            return CN_OK;
        }
    }
    return CN_OK;
}

/* The parameter's index of a variable the operation defines. */
static cn_status variable_index(struct gql_lower *lower, const struct gql_node *variable, uint64_t *index)
{
    plan_ref def = 0;
    uint64_t count = 0;
    struct gql_source name = span_src(lower, variable->name);
    CN_TRY(gql_variable_definition(&lower->names, lower->query, lower->operation, variable->name, &def));
    if (def != 0) {
        CN_TRY(plan_list_count(arena_of(lower), lower->query->variables, &count));
        return gql_parameter_index(&lower->names, lower->query, &name, count, index);
    }
    return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, variable->offset, "Variable \"$%s\" is not defined.",
                &name, nullptr);
}

/* The types of the value the execute binds to a parameter: 0 for no value, every type when not known (a prepare). */
static uint32_t variable_types(const struct gql_lower *lower, uint64_t index)
{
    const struct lang_param_types *params = lower->params;
    if (params == nullptr) return PLAN_TYPE_ANY_TAGS;
    return index >= params->n ? 0 : params->pages[index / params->per_page][index % params->per_page].types;
}

static cn_status integer_value(struct gql_lower *lower, const struct gql_node *node, int64_t *out)
{
    bool negative = false;
    struct lang_token token = {.kind = LANG_TOK_INTEGER, .offset = node->name.offset, .len = node->name.len};
    CN_TRY(gql_span_is(scanner_of(lower), (struct gql_span){node->name.offset, 1}, "-", &negative));
    if (negative) token.offset++, token.len--;
    return bind_integer(scanner_of(lower), &token, negative, out);
}

/* The type that a value position expects: a named type, possibly a list, possibly non-null. */
struct gql_expect {
    struct gql_source name;
    plan_ref shape; /* a list of lists: the schema's node of its item type */
    bool list, non_null, item_non_null, as_id;
    uint8_t pad[4];
};

static struct gql_expect expect_text(const char *name, bool list, bool non_null)
{
    return (struct gql_expect){.name = gql_source_text(name), .list = list, .non_null = non_null};
}

/* The type as which a scalar field's values are written. */
static cn_status expect_field(struct gql_lower *lower, const struct gql_mfield *field, bool list,
                              struct gql_expect *out)
{
    static const char *const builtins[] = {"Int", "Float", "String", "Boolean", "ID"};
    *out = (struct gql_expect){.shape = field->inner,
                               .list = list,
                               .item_non_null = field->item_non_null != 0,
                               .as_id = field->map == GQL_MAP_ID};
    if (field->scalar >= GQL_SC_INT && field->scalar <= GQL_SC_ID) {
        out->name = gql_source_text(builtins[field->scalar - GQL_SC_INT]);
        return CN_OK;
    }
    struct gql_mtype type;
    CN_TRY(plan_arena_read(arena_of(lower), field->target, &type, sizeof type));
    return record_src(lower, type.name, &out->name);
}

/* The type of a variable's definition, and whether it has a default that is not null. */
static cn_status variable_type(struct gql_lower *lower, plan_ref def, struct gql_node *type, bool *has_default)
{
    struct gql_node child;
    *type = (struct gql_node){0};
    *has_default = false;
    CN_TRY(gql_node_get(arena_of(lower), def, &child));
    for (plan_ref ref = child.first; ref != 0; ref = child.next) {
        CN_TRY(gql_node_get(arena_of(lower), ref, &child));
        if (child.kind == GQL_NAMED_TYPE || child.kind == GQL_LIST_TYPE)
            *type = child;
        else if (child.kind >= GQL_VARIABLE && child.kind <= GQL_OBJECT)
            *has_default = child.kind != GQL_NULL;
    }
    return CN_OK;
}

/* A variable that will be used in place of expect: its definition's name is the same type, a list is a list and is
 * non-null or has a default where a non-null value is needed. A non-null variable has a value. */
static cn_status check_variable(struct gql_lower *lower, const struct gql_node *variable,
                                const struct gql_expect *expect)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node type, named;
    plan_ref def_ref = 0;
    bool has_default = false, same = false;
    CN_TRY(gql_variable_definition(&lower->names, lower->query, lower->operation, variable->name, &def_ref));
    if (def_ref == 0) return CN_OK;
    CN_TRY(variable_type(lower, def_ref, &type, &has_default));
    named = type;
    bool shape = true;
    if (type.kind == GQL_LIST_TYPE) {
        CN_TRY(gql_node_get(arena, type.first, &named));
        shape = named.kind != GQL_LIST_TYPE && (!expect->item_non_null || (named.flags & GQL_F_NON_NULL) != 0);
        if (expect->shape != 0) CN_TRY(gql_shape_fits(arena, type.first, expect->shape, &shape));
        while (shape && named.kind == GQL_LIST_TYPE) CN_TRY(gql_node_get(arena, named.first, &named));
    }
    struct gql_source name = span_src(lower, named.name);
    if (named.kind == GQL_NAMED_TYPE) CN_TRY(gql_same(&lower->names, &name, &expect->name, &same));
    bool non_null = (type.flags & GQL_F_NON_NULL) != 0 || has_default;
    struct gql_source variable_name = span_src(lower, variable->name);
    if (same && shape && (type.kind == GQL_LIST_TYPE) == expect->list && (non_null || !expect->non_null)) {
        uint64_t index = 0;
        CN_TRY(variable_index(lower, variable, &index));
        const uint32_t types = variable_types(lower, index);
        if ((type.flags & GQL_F_NON_NULL) == 0 || (types == 0 ? has_default : types != 1u << FMT_TAG_NULL))
            return CN_OK;
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, variable->offset,
                    "Variable \"$%s\" of a non-null type was not provided.", &variable_name, nullptr);
    }
    return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, variable->offset,
                "Variable \"$%s\" is used in a position expecting type \"%s\".", &variable_name, &expect->name);
}

/* The default value of a variable's definition, or 0 when it has none. */
static cn_status variable_default(struct gql_lower *lower, const struct gql_node *variable, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node child;
    plan_ref def = 0;
    *out = 0;
    CN_TRY(gql_variable_definition(&lower->names, lower->query, lower->operation, variable->name, &def));
    if (def == 0) return CN_OK;
    CN_TRY(gql_node_get(arena, def, &child));
    for (plan_ref ref = child.first; ref != 0; ref = child.next) {
        CN_TRY(gql_node_get(arena, ref, &child));
        if (child.kind >= GQL_VARIABLE && child.kind <= GQL_OBJECT) *out = ref;
    }
    return CN_OK;
}

/* Whether ref is a variable without a value or default: the object field it is the value of is left out. One of a
 * non-null type stays, for check_variable to refuse. */
static cn_status omitted(struct gql_lower *lower, plan_ref ref, bool *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node node, child;
    uint64_t index = 0;
    plan_ref def = 0;
    *out = false;
    CN_TRY(gql_node_get(arena, ref, &node));
    if (node.kind != GQL_VARIABLE) return CN_OK;
    CN_TRY(gql_variable_definition(&lower->names, lower->query, lower->operation, node.name, &def));
    if (def == 0) return CN_OK;
    CN_TRY(variable_index(lower, &node, &index));
    if (variable_types(lower, index) != 0) return CN_OK;
    *out = true;
    CN_TRY(gql_node_get(arena, def, &child));
    for (plan_ref part = child.first; part != 0; part = child.next) {
        CN_TRY(gql_node_get(arena, part, &child));
        const bool type = child.kind == GQL_NAMED_TYPE || child.kind == GQL_LIST_TYPE;
        if (type ? (child.flags & GQL_F_NON_NULL) != 0 : child.kind >= GQL_VARIABLE && child.kind <= GQL_OBJECT)
            *out = false;
    }
    return CN_OK;
}

/* What a leaf value is checked against: a built-in scalar, an enum of the model, or anything (a custom scalar, an input
 * object or a type that the model does not hold). */
enum : uint8_t { LEAF_ANY = 0, LEAF_INT, LEAF_FLOAT, LEAF_STRING, LEAF_BOOLEAN, LEAF_ID, LEAF_ENUM };

static cn_status leaf_kind(struct gql_lower *lower, const struct gql_expect *expect, uint8_t *kind, plan_ref *enum_ref)
{
    static const char *const builtins[] = {"Int", "Float", "String", "Boolean", "ID"};
    *enum_ref = 0;
    for (uint8_t which = 0; which < 5; which++) {
        struct gql_source builtin = gql_source_text(builtins[which]);
        bool equal = false;
        CN_TRY(gql_same(&lower->names, &expect->name, &builtin, &equal));
        if (equal) {
            *kind = LEAF_INT + which;
            return CN_OK;
        }
    }
    plan_ref type_ref = 0;
    struct gql_mtype type = {0};
    CN_TRY(gql_model_type(&lower->names, &lower->model, &expect->name, &type_ref));
    if (type_ref != 0) CN_TRY(plan_arena_read(arena_of(lower), type_ref, &type, sizeof type));
    *kind = type.kind == GQL_ENUM_TYPE ? LEAF_ENUM : LEAF_ANY;
    if (*kind == LEAF_ENUM) *enum_ref = type_ref;
    return CN_OK;
}

/* Whether an enum of the model has the value named by src. */
static cn_status enum_has(struct gql_lower *lower, plan_ref enum_ref, const struct gql_source *src, bool *found)
{
    struct gql_mtype type;
    CN_TRY(plan_arena_read(arena_of(lower), enum_ref, &type, sizeof type));
    *found = false;
    for (uint64_t i = 0; i < type.member_count && !*found; i++) {
        plan_ref value = 0;
        CN_TRY(plan_list_get(arena_of(lower), type.members, i, &value));
        CN_TRY(gql_record_is(&lower->names, value, src, found));
    }
    return CN_OK;
}

/* Input coercion of one scalar leaf, a literal or a variable's value: kind is the leaf kind of the value, integer is
 * the value of an Int, and name is the text of a string or enum value. */
static cn_status leaf_check(struct gql_lower *lower, uint64_t pos, uint8_t kind, int64_t integer,
                            const struct gql_source *name, const struct gql_expect *expect, bool variable)
{
    uint8_t want = LEAF_ANY;
    plan_ref enum_ref = 0;
    CN_TRY(leaf_kind(lower, expect, &want, &enum_ref));
    const char *message = nullptr;
    bool found = false;
    bool fits = want == LEAF_ANY || kind == want || (want == LEAF_FLOAT && kind == LEAF_INT) ||
                (want == LEAF_ID && (kind == LEAF_STRING || kind == LEAF_INT));
    if (variable && !fits)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, pos, "A variable's value is not a valid \"%s\".",
                    &expect->name, nullptr);
    switch (want) {
    case LEAF_INT:
        if (kind != LEAF_INT)
            message = "Int cannot represent non-integer value.";
        else if (integer < INT32_MIN || integer > INT32_MAX)
            message = "Int cannot represent non 32-bit signed integer value.";
        break;
    case LEAF_FLOAT:
        if (kind != LEAF_INT && kind != LEAF_FLOAT) message = "Float cannot represent non numeric value.";
        break;
    case LEAF_STRING:
        if (kind != LEAF_STRING) message = "String cannot represent a non string value.";
        break;
    case LEAF_BOOLEAN:
        if (kind != LEAF_BOOLEAN) message = "Boolean cannot represent a non boolean value.";
        break;
    case LEAF_ID:
        if (kind != LEAF_STRING && kind != LEAF_INT) message = "ID cannot represent a non string or integer value.";
        break;
    case LEAF_ENUM:
        if (kind != LEAF_ENUM)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, pos, "Enum \"%s\" cannot represent non-enum value.",
                        &expect->name, nullptr);
        CN_TRY(enum_has(lower, enum_ref, name, &found));
        if (!found)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, pos, "Value \"%s\" does not exist in \"%s\" enum.", name,
                        &expect->name);
        break;
    default: break;
    }
    return message == nullptr ? CN_OK : gql_error(scanner_of(lower)->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, pos, message);
}

/* A variable's value, or a part of it, where expect is wanted: null only where null is allowed, else a value of the
 * type; a string is an enum value, as JSON writes one. text and integer are those of a string and of an integer. */
static cn_status tag_check(struct gql_lower *lower, uint64_t pos, uint8_t tag, int64_t integer,
                           const struct gql_source *text, const struct gql_expect *expect)
{
    if (tag == FMT_TAG_NULL) {
        if (!expect->non_null) return CN_OK;
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, pos, "A variable's value is not a valid \"%s\".",
                    &expect->name, nullptr);
    }
    uint8_t want = LEAF_ANY, kind = LEAF_ANY;
    plan_ref enum_ref = 0;
    CN_TRY(leaf_kind(lower, expect, &want, &enum_ref));
    if (tag == FMT_TAG_STRING) {
        kind = want == LEAF_ENUM ? LEAF_ENUM : LEAF_STRING;
    } else if (tag == FMT_TAG_INTEGER) {
        kind = LEAF_INT;
    } else if (tag == FMT_TAG_FLOAT) {
        kind = LEAF_FLOAT;
    } else if (tag == FMT_TAG_TRUE || tag == FMT_TAG_FALSE) {
        kind = LEAF_BOOLEAN;
    }
    return leaf_check(lower, pos, kind, integer, text, expect, true);
}

static cn_status bound_check(struct gql_lower *lower, const struct gql_node *node, const struct gql_expect *expect)
{
    const struct gql_source text = span_src(lower, node->name);
    return tag_check(lower, node->offset, (uint8_t)node->mark, (int64_t)node->child_count, &text, expect);
}

/* A leaf of a variable's value, as the parameter indexed by each step of its path. */
static cn_status bound_expr(struct gql_lower *lower, const struct gql_node *node, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    uint64_t count = 0;
    CN_TRY(expr_new(arena, PLAN_EXPR_PARAM, 0, node->aux.len, 0, out));
    CN_TRY(plan_list_count(arena, node->aux.offset, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref step = 0, key = 0;
        CN_TRY(plan_list_get(arena, node->aux.offset, i, &step));
        if (step & GQL_STEP_INDEX) {
            val_ref position = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)(step & ~GQL_STEP_INDEX)};
            CN_TRY(gql_const_expr(arena, &position, &key));
        } else {
            struct gql_source name;
            CN_TRY(record_src(lower, step, &name));
            CN_TRY(gql_string_const(&lower->names, &name, &key));
        }
        CN_TRY(expr_of(arena, PLAN_EXPR_INDEX, 0, *out, key, out));
    }
    return CN_OK;
}

static bool is_null(const struct gql_node *node)
{
    return node->kind == GQL_NULL || (node->kind == GQL_BOUND && node->mark == FMT_TAG_NULL);
}

static uint8_t value_kind(const val_ref *value)
{
    if (value->tag != FMT_TAG_LOB_REF) return value->tag;
    struct fmt_lob lob;
    memcpy(&lob, value->u.raw, sizeof lob);
    return lob.inner_tag;
}

/* The bytes of a string, none for another value or for one longer than an inline value, which no enum value is. */
static struct gql_source value_text(const val_ref *value)
{
    if (value->tag != FMT_TAG_STRING || value->u.s.ptr == nullptr) return gql_source_text("");
    return (struct gql_source){.len = value->u.s.len, .text = (const char *)value->u.s.ptr};
}

static cn_status value_expr(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect, plan_ref *out);
static cn_status func_id(struct gql_lower *lower, uint64_t pos, const char *name, uint32_t argc, uint32_t *id);

/* Writes at ref the node of one value at path: a map becomes an object and a list a list, both of which are read next,
 * and anything else becomes a leaf. */
static cn_status value_node(struct gql_lower *lower, const struct gql_node *variable, uint64_t index,
                            const val_ref *value, plan_ref path, plan_ref ref, struct gql_node *node)
{
    struct plan_arena *arena = arena_of(lower);
    uint8_t kind = value_kind(value);
    node->kind = kind == FMT_TAG_MAP ? GQL_OBJECT : kind == FMT_TAG_LIST || kind == FMT_TAG_SET ? GQL_LIST : GQL_BOUND;
    node->is_const = 1;
    node->offset = variable->offset;
    if (node->kind == GQL_BOUND) {
        node->mark = kind;
        node->aux = (struct gql_span){path, index};
        node->name = (struct gql_span){0, GQL_SPAN_ARENA};
        if (kind == FMT_TAG_INTEGER) node->child_count = (uint64_t)value->u.i;
        if (value->tag == FMT_TAG_STRING && value->u.s.ptr != nullptr && value->u.s.len <= 255) {
            // A short string is kept for what must be known when compiling, such as an orderBy direction.
            CN_TRY(plan_arena_alloc(arena, value->u.s.len == 0 ? 1 : (uint32_t)value->u.s.len, &node->name.offset));
            if (value->u.s.len != 0)
                CN_TRY(plan_arena_write(arena, node->name.offset, value->u.s.ptr, (uint32_t)value->u.s.len));
            node->name.len = value->u.s.len | GQL_SPAN_ARENA;
        }
    }
    return gql_node_put(arena, ref, node);
}

static cn_status list_copy(struct plan_arena *arena, plan_ref list, plan_ref *out)
{
    uint64_t count = 0;
    *out = 0;
    CN_TRY(plan_list_count(arena, list, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(arena, list, i, &item));
        CN_TRY(plan_list_append(arena, out, item));
    }
    return CN_OK;
}

static cn_status path_with(struct plan_arena *arena, plan_ref path, plan_ref step, plan_ref *out)
{
    CN_TRY(list_copy(arena, path, out));
    return plan_list_append(arena, out, step);
}

/* One reader per open container, too large for a frame: a slab holds ten, and another slab is taken as the value nests
 * deeper. */
struct gql_readers {
    struct run_ctx *run;
    plan_ref slabs;
    uint64_t count;
};
enum : uint64_t { READERS_PER_SLAB = MEM_SLAB_BYTES / sizeof(struct val_items) };

static cn_status reader_at(struct plan_arena *arena, struct gql_readers *readers, uint64_t depth,
                           struct val_items **out)
{
    while (readers->count <= depth / READERS_PER_SLAB) {
        mem_slab slab;
        plan_ref record = 0;
        CN_TRY(mem_slab_get(readers->run->runtime, readers->run->account, &slab));
        cn_status status = plan_arena_new(arena, &slab, sizeof slab, &record);
        if (status == CN_OK) status = plan_list_append(arena, &readers->slabs, record);
        if (status != CN_OK) {
            mem_slab_put(readers->run->runtime, readers->run->account, slab);
            return status;
        }
        readers->count++;
    }
    plan_ref record = 0;
    mem_slab slab;
    CN_TRY(plan_list_get(arena, readers->slabs, depth / READERS_PER_SLAB, &record));
    CN_TRY(plan_arena_read(arena, record, &slab, sizeof slab));
    *out = (struct val_items *)slab.ptr + depth % READERS_PER_SLAB;
    return CN_OK;
}

static void readers_close(struct plan_arena *arena, const struct gql_readers *readers)
{
    for (uint64_t i = 0; i < readers->count; i++) {
        plan_ref record = 0;
        mem_slab slab;
        if (plan_list_get(arena, readers->slabs, i, &record) == CN_OK &&
            plan_arena_read(arena, record, &slab, sizeof slab) == CN_OK)
            mem_slab_put(readers->run->runtime, readers->run->account, slab);
    }
}

/* One open container: its node, its path from the parameter and its next position. */
struct gql_level {
    plan_ref below, node, path;
    uint64_t position;
};

/* Reads value into the items of the container node at ref, depth first: the items of a map become object fields named
 * by their keys, and a nested list or map opens the next reader. */
static cn_status unroll_items(struct gql_lower *lower, struct gql_readers *readers, const struct gql_node *variable,
                              uint64_t index, const val_ref *value, plan_ref ref)
{
    struct plan_arena *arena = arena_of(lower);
    struct val_items *items = nullptr;
    struct gql_level level = {.node = ref};
    plan_ref levels = 0;
    uint64_t depth = 0;
    CN_TRY(reader_at(arena, readers, 0, &items));
    CN_TRY(val_items_open(items, value, lower->names.run->pool));
    CN_TRY(plan_arena_new(arena, &level, sizeof level, &levels));
    for (;;) {
        val_ref key, item;
        CN_TRY(plan_arena_read(arena, levels, &level, sizeof level));
        CN_TRY(reader_at(arena, readers, depth, &items));
        cn_status status = val_items_next(items, &key, &item);
        if (status == CN_EOF) {
            if (depth-- == 0) return CN_OK;
            levels = level.below;
            continue;
        }
        CN_TRY(status);
        plan_ref step = level.position++ | GQL_STEP_INDEX, path = 0, child_ref = 0, value_ref = 0;
        CN_TRY(plan_arena_write(arena, levels, &level, sizeof level));
        struct gql_node container, last, child = {.parent = level.node};
        CN_TRY(gql_node_get(arena, level.node, &container));
        CN_TRY(plan_arena_new(arena, &child, sizeof child, &value_ref));
        child_ref = value_ref;
        if (key.tag == FMT_TAG_STRING) {
            // A key longer than an inline value is read in pieces into a large name record.
            struct gql_source name = {.len = key.u.s.len, .text = (const char *)key.u.s.ptr};
            if (key.u.s.ptr == nullptr) name = (struct gql_source){.len = key.u.s.len, .items = items};
            struct plan_name record;
            CN_TRY(gql_name_from(&lower->names, &name, 0, &step));
            CN_TRY(plan_arena_read(arena, step, &record, sizeof record));
            struct gql_node field = {
                .kind = GQL_OBJECT_FIELD,
                .is_const = 1,
                .child_count = 1,
                .offset = variable->offset,
                .name = {record.bytes, record.len | GQL_SPAN_ARENA | (record.is_lob ? GQL_SPAN_LOB : 0)},
                .parent = level.node,
                .first = value_ref,
                .last = value_ref};
            CN_TRY(plan_arena_new(arena, &field, sizeof field, &child_ref));
            child.parent = child_ref;
            container.kind = GQL_OBJECT;
        }
        CN_TRY(path_with(arena, level.path, step, &path));
        CN_TRY(value_node(lower, variable, index, &item, path, value_ref, &child));
        if (container.last == 0) {
            container.first = child_ref;
        } else {
            CN_TRY(gql_node_get(arena, container.last, &last));
            last.next = child_ref;
            CN_TRY(gql_node_put(arena, container.last, &last));
        }
        container.last = child_ref;
        container.child_count++;
        CN_TRY(gql_node_put(arena, level.node, &container));
        if (child.kind == GQL_BOUND) continue;
        struct val_items *inner = nullptr;
        struct gql_level opened = {.below = levels, .node = value_ref, .path = path};
        CN_TRY(reader_at(arena, readers, depth + 1, &inner));
        CN_TRY(val_items_open_item(inner, items));
        CN_TRY(plan_arena_new(arena, &opened, sizeof opened, &levels));
        depth++;
    }
}

/* Variable of input object type where expect is needed becomes in place nodes of value it holds read as if inline to
 * any depth; each scalar leaf reads parameter. One object where list wanted is list of it, and no value takes
 * definition's default. Without values (a prepare) compile waits for them. */
static cn_status unroll(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node variable, child;
    plan_ref def = 0, container = ref;
    uint64_t index = 0;
    CN_TRY(gql_node_get(arena, ref, &variable));
    if (variable.kind != GQL_VARIABLE) return CN_OK;
    CN_TRY(variable_index(lower, &variable, &index));
    CN_TRY(check_variable(lower, &variable, expect));
    if (lower->param == nullptr) {
        lower->deferred = true;
        return CN_PENDING;
    }
    val_ref value = {.tag = FMT_TAG_NULL};
    if (variable_types(lower, index) == 0)
        CN_TRY(variable_default(lower, &variable, &def));
    else
        CN_TRY(lower->param(lower->param_ctx, (uint32_t)index, &value));
    lower->value_keyed = true;
    plan_ref written = 0;
    CN_TRY(plan_arena_new(arena, &variable, sizeof variable, &written));
    struct gql_node node = {.parent = variable.parent, .next = variable.next, .written = written};
    if (def != 0) {
        CN_TRY(gql_node_get(arena, def, &child));
        child.parent = variable.parent;
        child.next = variable.next;
        child.written = written;
        return gql_node_put(arena, ref, &child);
    }
    if (expect->list && value_kind(&value) == FMT_TAG_MAP) {
        struct gql_node inner = {.parent = ref};
        CN_TRY(plan_arena_new(arena, &inner, sizeof inner, &container));
        node = (struct gql_node){.kind = GQL_LIST,
                                 .is_const = 1,
                                 .child_count = 1,
                                 .offset = variable.offset,
                                 .parent = variable.parent,
                                 .first = container,
                                 .last = container,
                                 .next = variable.next,
                                 .written = written};
        CN_TRY(gql_node_put(arena, ref, &node));
        node = inner;
    }
    CN_TRY(value_node(lower, &variable, index, &value, 0, container, &node));
    if (node.kind == GQL_BOUND) return CN_OK;
    struct gql_readers readers = {.run = lower->names.run};
    cn_status status = unroll_items(lower, &readers, &variable, index, &value, container);
    readers_close(arena, &readers);
    return status;
}

static cn_status float_value(struct gql_lower *lower, const struct gql_node *node, double *out)
{
    struct lang_token token = {.offset = node->name.offset, .len = node->name.len};
    struct lang_digits digits;
    struct base_src src;
    CN_TRY(bind_digits(scanner_of(lower), &token, false, &digits, &src));
    return val_float_parse(&src, out);
}

/* The expected type named by a model type and a suffix, such as T_Where or T_Input. */
static cn_status suffix_expect(struct gql_lower *lower, plan_ref type_ref, const char *suffix, bool list, bool non_null,
                               struct gql_expect *out)
{
    struct gql_mtype type;
    struct gql_source name;
    CN_TRY(plan_arena_read(arena_of(lower), type_ref, &type, sizeof type));
    CN_TRY(record_src(lower, type.name, &name));
    *out = (struct gql_expect){
        .name = gql_source_join(&name, suffix, false), .list = list, .non_null = non_null, .item_non_null = list};
    return CN_OK;
}

/* The element id that a string spells; an element id has at most 19 digits, so a longer string is not an id. */
static cn_status id_const(struct gql_lower *lower, uint64_t pos, const uint8_t *text, uint64_t len, plan_ref *out)
{
    bool digits = len != 0 && len < 20;
    val_ref value = {.tag = FMT_TAG_INTEGER};
    for (uint64_t i = 0; digits && i < len; i++) {
        digits = text[i] >= '0' && text[i] <= '9' && value.u.i <= (INT64_MAX - 9) / 10;
        value.u.i = value.u.i * 10 + (text[i] - '0');
    }
    if (!digits)
        return gql_error(scanner_of(lower)->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, pos, "an ID is the decimal element id");
    return gql_const_expr(arena_of(lower), &value, out);
}

static cn_status literal_expr(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect, plan_ref *out);

/* Whether expect names a custom scalar, which takes any value. */
static cn_status custom_scalar(struct gql_lower *lower, const struct gql_expect *expect, bool *any)
{
    plan_ref type_ref = 0;
    struct gql_mtype type = {0};
    CN_TRY(gql_model_type(&lower->names, &lower->model, &expect->name, &type_ref));
    if (type_ref != 0) CN_TRY(plan_arena_read(arena_of(lower), type_ref, &type, sizeof type));
    *any = type.kind == GQL_SCALAR_TYPE;
    return CN_OK;
}

/* One open list or object of a nested value: its expression, the item being read and the type that its items want. */
struct gql_nest {
    plan_ref below, expr, cursor, item_type;
    bool object;
    bool one; /* the cursor is one value that stands for a list of it: no item follows */
    uint8_t pad[6];
};

/* The value that a list item or an object field holds. */
static cn_status nest_value(struct plan_arena *arena, const struct gql_nest *level, plan_ref *out)
{
    struct gql_node field;
    *out = level->cursor;
    if (!level->object) return CN_OK;
    CN_TRY(gql_node_get(arena, level->cursor, &field));
    *out = field.first;
    return CN_OK;
}

/* A list contained in a list, or an object as LIST or MAP expression, read without recursing into any depth: a list
 * containing a list that expects another list, one value for a list of it, anything for a custom scalar value. */
static cn_status nested_expr(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    bool any = false;
    CN_TRY(custom_scalar(lower, expect, &any));
    plan_ref levels = 0, value_ref = ref, wanted = expect->shape;
    uint64_t depth = 0;
    for (;;) {
        struct gql_node node, type = {0}, item = {0};
        plan_ref built = 0;
        CN_TRY(gql_node_get(arena, value_ref, &node));
        if (wanted != 0) CN_TRY(gql_node_get(arena, wanted, &type));
        const bool listed = type.kind == GQL_LIST_TYPE;
        if (listed) CN_TRY(gql_node_get(arena, type.first, &item));
        const bool one = listed && node.kind != GQL_LIST && node.kind != GQL_VARIABLE && !is_null(&node);
        if (one || node.kind == GQL_LIST || node.kind == GQL_OBJECT) {
            if (!any && !listed)
                return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, node.offset, "Expected a value of type \"%s\".",
                            &expect->name, nullptr);
            const bool object = node.kind == GQL_OBJECT && !one;
            CN_TRY(expr_new(arena, object ? PLAN_EXPR_MAP : PLAN_EXPR_LIST, 0, 0, 0, &built));
            if (one || node.first != 0) {
                struct gql_nest level = {.below = levels,
                                         .expr = built,
                                         .cursor = one ? value_ref : node.first,
                                         .item_type = listed ? type.first : 0,
                                         .object = object,
                                         .one = one};
                CN_TRY(plan_arena_new(arena, &level, sizeof level, &levels));
                CN_TRY(nest_value(arena, &level, &value_ref));
                wanted = level.item_type;
                depth++;
                continue;
            }
        } else {
            const struct gql_expect leaf = {.name = expect->name,
                                            .shape = item.kind == GQL_LIST_TYPE ? type.first : 0,
                                            .list = listed,
                                            .non_null = (type.flags & GQL_F_NON_NULL) != 0,
                                            .item_non_null = (item.flags & GQL_F_NON_NULL) != 0};
            CN_TRY(literal_expr(lower, value_ref, &leaf, &built));
        }
        for (;;) {
            if (depth == 0) {
                *out = built;
                return CN_OK;
            }
            struct gql_nest level;
            struct gql_node cursor;
            CN_TRY(plan_arena_read(arena, levels, &level, sizeof level));
            CN_TRY(gql_node_get(arena, level.cursor, &cursor));
            if (level.object) {
                plan_ref key = 0, entry = 0;
                struct gql_source name = span_src(lower, cursor.name);
                CN_TRY(gql_name_from(&lower->names, &name, FMT_NAME_PROPERTY, &key));
                CN_TRY(expr_new(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, key, &entry));
                CN_TRY(expr_child(arena, entry, built));
                built = entry;
            }
            CN_TRY(expr_child(arena, level.expr, built));
            if (cursor.next != 0 && !level.one) {
                level.cursor = cursor.next;
                CN_TRY(plan_arena_write(arena, levels, &level, sizeof level));
                CN_TRY(nest_value(arena, &level, &value_ref));
                wanted = level.item_type;
                break;
            }
            built = level.expr;
            levels = level.below;
            depth--;
        }
    }
}

/* The items of a variable's list value, by the levels of the list type of its definition. */
static cn_status items_walk(struct gql_lower *lower, struct gql_readers *readers, const struct gql_node *variable,
                            const struct gql_node *list, const val_ref *value, const struct gql_expect *expect,
                            bool *whole)
{
    struct plan_arena *arena = arena_of(lower);
    struct val_items *items = nullptr;
    uint64_t depth = 0;
    CN_TRY(reader_at(arena, readers, 0, &items));
    CN_TRY(val_items_open(items, value, lower->names.run->pool));
    for (;;) {
        struct gql_node type = *list;
        val_ref key, item;
        for (uint64_t level = 0; level <= depth; level++) CN_TRY(gql_node_get(arena, type.first, &type));
        CN_TRY(reader_at(arena, readers, depth, &items));
        const cn_status status = val_items_next(items, &key, &item);
        if (status == CN_EOF) {
            if (depth-- == 0) return CN_OK;
            continue;
        }
        CN_TRY(status);
        const uint8_t tag = value_kind(&item);
        if (type.kind == GQL_LIST_TYPE && (tag == FMT_TAG_LIST || tag == FMT_TAG_SET)) {
            struct val_items *inner = nullptr;
            CN_TRY(reader_at(arena, readers, ++depth, &inner));
            CN_TRY(val_items_open_item(inner, items));
            continue;
        }
        *whole = *whole && (type.kind != GQL_LIST_TYPE || tag == FMT_TAG_NULL);
        const struct gql_expect leaf = {.name = expect->name, .non_null = (type.flags & GQL_F_NON_NULL) != 0};
        const struct gql_source text = value_text(&item);
        CN_TRY(tag_check(lower, variable->offset, tag, item.u.i, &text, &leaf));
    }
}

/* Checks a variable's list value against the type of its definition; *whole is false where one value stands for a list
 * of it. */
static cn_status items_check(struct gql_lower *lower, const struct gql_node *variable, const val_ref *value,
                             const struct gql_expect *expect, bool *whole)
{
    struct gql_node list;
    plan_ref def = 0;
    bool has_default = false;
    CN_TRY(gql_variable_definition(&lower->names, lower->query, lower->operation, variable->name, &def));
    CN_TRY(variable_type(lower, def, &list, &has_default));
    struct gql_readers readers = {.run = lower->names.run};
    const cn_status status = items_walk(lower, &readers, variable, &list, value, expect, whole);
    readers_close(arena_of(lower), &readers);
    return status;
}

/* A variable as the parameter it reads; a variable that the execute leaves unbound will have the default value of its
 * definition. An Int, an enum value or a list will be compared against its type here, so a plan with such a value is
 * kept per value; of any other scalar the type is enough, which a plan is kept by anyway. */
static cn_status variable_expr(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node node;
    uint64_t index = 0;
    plan_ref fallback = 0, enum_ref = 0;
    CN_TRY(gql_node_get(arena, ref, &node));
    CN_TRY(variable_index(lower, &node, &index));
    CN_TRY(check_variable(lower, &node, expect));
    const uint32_t types = variable_types(lower, index);
    if (types == 0) {
        CN_TRY(variable_default(lower, &node, &fallback));
        if (fallback != 0) return value_expr(lower, fallback, expect, out);
    }
    const bool given = lower->param != nullptr && types != 0;
    uint8_t want = LEAF_ANY;
    if (given) CN_TRY(leaf_kind(lower, expect, &want, &enum_ref));
    val_ref value = {.tag = FMT_TAG_NULL};
    const bool read = given && (expect->list || want == LEAF_INT || want == LEAF_ENUM);
    if (read) {
        lower->value_keyed = true;
        CN_TRY(lower->param(lower->param_ctx, (uint32_t)index, &value));
    }
    const uint8_t tag = value_kind(&value);
    const bool listed = tag == FMT_TAG_LIST || tag == FMT_TAG_SET;
    bool whole = expect->shape == 0 || listed || tag == FMT_TAG_NULL;
    if (expect->list && listed) {
        CN_TRY(items_check(lower, &node, &value, expect, &whole));
    } else if (read) {
        const struct gql_source text = value_text(&value);
        CN_TRY(tag_check(lower, node.offset, tag, value.u.i, &text, expect));
    } else if (given) {
        const uint32_t booleans = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE;
        const uint8_t bound = types == booleans            ? FMT_TAG_TRUE
                              : (types & (types - 1)) == 0 ? (uint8_t)__builtin_ctz(types)
                                                           : FMT_TAG_LOB_REF;
        const struct gql_source text = gql_source_text("");
        if (bound != FMT_TAG_LOB_REF) CN_TRY(tag_check(lower, node.offset, bound, 0, &text, expect));
    }
    if (!whole) {
        CN_TRY(unroll(lower, ref, expect));
        return value_expr(lower, ref, expect, out);
    }
    CN_TRY(expr_new(arena, PLAN_EXPR_PARAM, 0, index, 0, out));
    if (expect->as_id) {
        plan_ref bare = *out;
        uint32_t id = 0;
        CN_TRY(func_id(lower, node.offset, "id:given", 1, &id));
        CN_TRY(expr_new(arena, PLAN_EXPR_CALL, 0, id, 0, out));
        CN_TRY(expr_child(arena, *out, bare));
    }
    if (!expect->list || listed || tag == FMT_TAG_NULL) return CN_OK;
    // One value where we want a list is a list of it.
    plan_ref item = *out;
    CN_TRY(expr_new(arena, PLAN_EXPR_LIST, 0, 0, 0, out));
    return expr_child(arena, *out, item);
}

/* A literal or a variable as an expression. A string written for an ID becomes the integer that it spells. */
static cn_status literal_expr(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node node;
    CN_TRY(gql_node_get(arena, ref, &node));
    val_ref value = {.tag = FMT_TAG_NULL};
    uint8_t text[64];
    uint64_t len = 0;
    if (node.kind == GQL_NULL && expect->non_null)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, node.offset, "Expected a value of type \"%s\", found null.",
                    &expect->name, nullptr);
    if (node.kind >= GQL_INT && node.kind <= GQL_ENUM && node.kind != GQL_NULL) {
        static const uint8_t kinds[] = {[GQL_INT - GQL_INT] = LEAF_INT,
                                        [GQL_FLOAT - GQL_INT] = LEAF_FLOAT,
                                        [GQL_STRING - GQL_INT] = LEAF_STRING,
                                        [GQL_BOOLEAN - GQL_INT] = LEAF_BOOLEAN,
                                        [GQL_ENUM - GQL_INT] = LEAF_ENUM};
        struct gql_source name = span_src(lower, node.name);
        if (node.kind == GQL_INT) CN_TRY(integer_value(lower, &node, &value.u.i));
        CN_TRY(leaf_check(lower, node.offset, kinds[node.kind - GQL_INT], value.u.i, &name, expect, false));
    }
    switch (node.kind) {
    case GQL_VARIABLE: return variable_expr(lower, ref, expect, out);
    case GQL_BOUND:
        CN_TRY(bound_check(lower, &node, expect));
        if (!expect->as_id || node.mark != FMT_TAG_STRING) return bound_expr(lower, &node, out);
        // The value keys the plan, so an ID's string is known here and becomes the id that it spells.
        CN_TRY(gql_span_text(scanner_of(lower), node.name, text, 20, &len));
        return id_const(lower, node.offset, text, len, out);
    case GQL_LIST:
    case GQL_OBJECT: return nested_expr(lower, ref, expect, out);
    case GQL_INT:
        value.tag = FMT_TAG_INTEGER;
        CN_TRY(integer_value(lower, &node, &value.u.i));
        break;
    case GQL_FLOAT:
        CN_TRY(float_value(lower, &node, &value.u.f));
        value.tag = FMT_TAG_FLOAT;
        break;
    case GQL_STRING: {
        if (!expect->as_id) {
            struct gql_source src;
            CN_TRY(gql_source_string(scanner_of(lower), node.name, &src));
            return gql_string_const(&lower->names, &src, out);
        }
        struct lang_token token = {.kind = LANG_TOK_STRING, .offset = node.name.offset, .len = node.name.len};
        CN_TRY(lang_token_text(scanner_of(lower), &token, text, 20, &len));
        return id_const(lower, node.offset, text, len, out);
    }
    case GQL_BOOLEAN: value.tag = (node.flags & GQL_F_TRUE) ? FMT_TAG_TRUE : FMT_TAG_FALSE; break;
    case GQL_ENUM: {
        struct gql_source src = span_src(lower, node.name);
        return gql_string_const(&lower->names, &src, out);
    }
    default: break;
    }
    return gql_const_expr(arena, &value, out);
}

/* A literal, variable or list thereof, as an expression. One value where a list is wanted is a list of it. */
static cn_status value_expr(struct gql_lower *lower, plan_ref ref, const struct gql_expect *expect, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node node, item;
    CN_TRY(gql_node_get(arena, ref, &node));
    if (!expect->list || node.kind == GQL_VARIABLE || is_null(&node)) return literal_expr(lower, ref, expect, out);
    struct gql_expect item_expect = *expect;
    item_expect.list = false;
    item_expect.non_null = expect->item_non_null;
    CN_TRY(expr_new(arena, PLAN_EXPR_LIST, 0, 0, 0, out));
    const bool listed = node.kind == GQL_LIST;
    for (plan_ref child = listed ? node.first : ref; child != 0; child = listed ? item.next : 0) {
        plan_ref element = 0;
        CN_TRY(gql_node_get(arena, child, &item));
        CN_TRY(expect->shape != 0 ? nested_expr(lower, child, &item_expect, &element)
                                  : literal_expr(lower, child, &item_expect, &element));
        CN_TRY(expr_child(arena, *out, element));
    }
    return CN_OK;
}

/* The registry function name for argc arguments; it is refused by name while the registry lacks it. */
static cn_status func_id(struct gql_lower *lower, uint64_t pos, const char *name, uint32_t argc, uint32_t *id)
{
    struct gql_source text = gql_source_text(name);
    if (lower->binder->funcs != nullptr) {
        plan_ref bytes = 0;
        CN_TRY(plan_arena_alloc(arena_of(lower), (uint32_t)text.len, &bytes));
        CN_TRY(plan_arena_write(arena_of(lower), bytes, name, (uint32_t)text.len));
        struct lang_name lookup = {.len = text.len, .u.inline_bytes = bytes};
        const struct func_entry *entry = nullptr;
        cn_status status = bind_func_lookup(lower->binder, CN_LANG_GRAPHQL, &lookup, argc, &entry, id);
        if (status != CN_ERR_NOT_FOUND) return status;
    }
    return fail(lower, CN_ERR_UNSUPPORTED, CN_DIAG_UNSUPPORTED, pos,
                "the GraphQL front end needs the function %s, which is not built yet", &text, nullptr);
}

/* What a scalar field reads from the element in col: its property, or the element id. */
static cn_status subject_expr(struct gql_lower *lower, uint64_t pos, const struct gql_mfield *field, uint64_t col,
                              plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref column = 0;
    CN_TRY(column_expr(arena, col, &column));
    if (field->map == GQL_MAP_ID) {
        uint32_t id = 0;
        CN_TRY(func_id(lower, pos, "id", 1, &id));
        CN_TRY(expr_new(arena, PLAN_EXPR_CALL, 0, id, 0, out));
    } else {
        CN_TRY(expr_new(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, field->key, out));
    }
    return expr_child(arena, *out, column);
}

/* The field of type named name, or 0 when there is none. */
static cn_status type_field(struct gql_lower *lower, const struct gql_mtype *type, const struct gql_source *name,
                            plan_ref *out, struct gql_mfield *field)
{
    *out = 0;
    for (uint64_t i = 0; i < type->field_count; i++) {
        plan_ref ref = 0;
        bool equal = false;
        CN_TRY(plan_list_get(arena_of(lower), type->fields, i, &ref));
        CN_TRY(plan_arena_read(arena_of(lower), ref, field, sizeof *field));
        CN_TRY(gql_record_is(&lower->names, field->name, name, &equal));
        if (equal) {
            *out = ref;
            return CN_OK;
        }
    }
    return CN_OK;
}

static cn_status label_expr(struct plan_arena *arena, plan_ref name, plan_ref *out)
{
    return expr_new(arena, PLAN_EXPR_LABEL, 0, PLAN_ID_ANY, name, out);
}

/* The label expression of a type's nodes: its label, or the OR of the labels of its member types; *none is set when it
 * has no node types. */
static cn_status type_labels(struct gql_lower *lower, plan_ref type_ref, plan_ref *out, bool *none)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_mtype type, member;
    CN_TRY(plan_arena_read(arena, type_ref, &type, sizeof type));
    *none = false;
    if (type.is_node) return label_expr(arena, type.label, out);
    *none = type.member_count == 0;
    if (type.member_count == 1 || *none) {
        plan_ref member_ref = 0;
        if (*none) return CN_OK;
        CN_TRY(plan_list_get(arena, type.members, 0, &member_ref));
        CN_TRY(plan_arena_read(arena, member_ref, &member, sizeof member));
        return label_expr(arena, member.label, out);
    }
    CN_TRY(expr_new(arena, PLAN_EXPR_OR, 0, 0, 0, out));
    for (uint64_t i = 0; i < type.member_count; i++) {
        plan_ref member_ref = 0, label = 0;
        CN_TRY(plan_list_get(arena, type.members, i, &member_ref));
        CN_TRY(plan_arena_read(arena, member_ref, &member, sizeof member));
        CN_TRY(label_expr(arena, member.label, &label));
        CN_TRY(expr_child(arena, *out, label));
    }
    return CN_OK;
}

/* Whether the element in col is one of the type's nodes. */
static cn_status is_type(struct gql_lower *lower, plan_ref type_ref, uint64_t col, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref column = 0, labels = 0;
    bool none = false;
    CN_TRY(type_labels(lower, type_ref, &labels, &none));
    if (none) {
        val_ref never = {.tag = FMT_TAG_FALSE};
        return gql_const_expr(arena, &never, out);
    }
    CN_TRY(column_expr(arena, col, &column));
    return expr_of(arena, PLAN_EXPR_HAS_LABELS, 0, column, labels, out);
}

/* Argument(element) -> Expand(0 -> 1, relationship 2) -> Filter(target type): the related nodes of one element. */
static cn_status related_plan(struct gql_lower *lower, const struct gql_mfield *field, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref argument = 0, types = 0, test = 0;
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &argument));
    CN_TRY(label_expr(arena, field->key, &types));
    struct plan_expand expand = {
        .from_col = 0, .to_col = 1, .rel_col = 2, .direction = field->direction, .types = types, .graph = lower->graph};
    CN_TRY(node_new(arena, PLAN_OP_EXPAND, argument, &expand, sizeof expand, out));
    CN_TRY(is_type(lower, field->target, 1, &test));
    struct plan_filter filter = {.predicate = test};
    return node_new(arena, PLAN_OP_FILTER, *out, &filter, sizeof filter, out);
}

/* One open object of a where argument: its fields are ANDed, and a list entry ORs or ANDs its objects. An entry with
 * quant is a some, none or every over a relationship, and owns the plan into which its mark column goes, as the root
 * entry owns the plan of the field. */
enum : uint8_t { W_OBJECT = 1, W_AND_LIST, W_OR_LIST };
enum : uint8_t { Q_SOME = 1, Q_NONE, Q_EVERY };
struct gql_went {
    plan_ref below, parent, owner, next, acc, type, plan;
    uint64_t acc_count;
    uint32_t elem, width;
    uint8_t kind, quant, negate, pad[5];
};

static cn_status went_push(struct plan_arena *arena, plan_ref *top, struct gql_went *entry)
{
    plan_ref ref = 0;
    entry->below = *top;
    CN_TRY(plan_arena_new(arena, entry, sizeof *entry, &ref));
    if (entry->owner == 0) {
        entry->owner = ref;
        CN_TRY(plan_arena_write(arena, ref, entry, sizeof *entry));
    }
    *top = ref;
    return CN_OK;
}

/* The AND or OR of an entry's predicates, or 0 when it has none. */
static cn_status combine(struct plan_arena *arena, const struct gql_went *entry, plan_ref *out)
{
    *out = 0;
    if (entry->acc_count == 1) return plan_list_get(arena, entry->acc, 0, out);
    if (entry->acc_count == 0) return CN_OK;
    CN_TRY(expr_new(arena, entry->kind == W_OR_LIST ? PLAN_EXPR_OR : PLAN_EXPR_AND, 0, 0, 0, out));
    for (uint64_t i = 0; i < entry->acc_count; i++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(arena, entry->acc, i, &item));
        CN_TRY(expr_child(arena, *out, item));
    }
    return CN_OK;
}

/* A test of a scalar field: the operators are those of its filter type in introspect.c. */
static cn_status scalar_op(struct gql_lower *lower, const struct gql_mfield *field, uint32_t elem,
                           const struct gql_node *op_node, plan_ref *out)
{
    static const char *const compares[] = {"eq", "ne", "lt", "lte", "gt", "gte"};
    static const char *const calls[] = {"contains", "startsWith", "endsWith"};
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    plan_ref subject = 0, value = 0;
    bool matched = false;
    struct gql_expect expect, many, text = expect_text("String", false, false);
    const bool ordered = !field->list && field->scalar != GQL_SC_BOOLEAN && field->scalar != GQL_SC_ID;
    CN_TRY(expect_field(lower, field, field->list != 0, &expect));
    expect.item_non_null = false;
    many = expect;
    many.list = many.item_non_null = true;
    CN_TRY(subject_expr(lower, op_node->offset, field, elem, &subject));
    for (uint8_t i = 0; i < (ordered ? 6 : 2); i++) {
        CN_TRY(gql_span_is(scanner, op_node->name, compares[i], &matched));
        if (!matched) continue;
        CN_TRY(value_expr(lower, op_node->first, &expect, &value));
        return expr_of(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ + i, subject, value, out);
    }
    CN_TRY(gql_span_is(scanner, op_node->name, "in", &matched));
    if (matched && !field->list && field->scalar != GQL_SC_BOOLEAN) {
        CN_TRY(value_expr(lower, op_node->first, &many, &value));
        return expr_of(arena, PLAN_EXPR_IN, 0, subject, value, out);
    }
    CN_TRY(gql_span_is(scanner, op_node->name, "isNull", &matched));
    if (matched) {
        struct gql_node flag;
        CN_TRY(gql_node_get(arena, op_node->first, &flag));
        if (flag.kind == GQL_VARIABLE || flag.kind == GQL_BOUND || flag.kind == GQL_NULL) {
            // The variable picks the test when the statement runs: IS NULL compared with it, which a null never equals.
            struct gql_expect boolean = expect_text("Boolean", false, false);
            plan_ref test = 0;
            CN_TRY(literal_expr(lower, op_node->first, &boolean, &value));
            CN_TRY(expr_of(arena, PLAN_EXPR_IS_NULL, 0, subject, 0, &test));
            return expr_of(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, test, value, out);
        }
        if (flag.kind != GQL_BOOLEAN)
            return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, flag.offset, "isNull takes true or false");
        return expr_of(arena, PLAN_EXPR_IS_NULL, (flag.flags & GQL_F_TRUE) ? 0 : 1, subject, 0, out);
    }
    for (uint8_t i = 0; i < 3 && !field->list && field->scalar == GQL_SC_STRING; i++) {
        CN_TRY(gql_span_is(scanner, op_node->name, calls[i], &matched));
        if (!matched) continue;
        uint32_t id = 0;
        CN_TRY(func_id(lower, op_node->offset, calls[i], 2, &id));
        CN_TRY(value_expr(lower, op_node->first, &text, &value));
        CN_TRY(expr_new(arena, PLAN_EXPR_CALL, 0, id, 0, out));
        CN_TRY(expr_child(arena, *out, subject));
        return expr_child(arena, *out, value);
    }
    struct gql_source name = span_src(lower, op_node->name);
    return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, op_node->offset, "Unknown filter operator \"%s\".", &name,
                nullptr);
}

/* The type of filter of a field. IntFilter, an enum's TFilter, or a scalar's TFilter; IntListFilter and so on for a
 * list of them. Relationship's T_ListFilter. */
static cn_status filter_expect(struct gql_lower *lower, const struct gql_mfield *field, struct gql_expect *out)
{
    if (field->scalar >= GQL_SC_OBJECT) return suffix_expect(lower, field->target, "_ListFilter", false, false, out);
    CN_TRY(expect_field(lower, field, false, out));
    out->name = gql_source_join(&out->name, field->list ? "ListFilter" : "Filter", false);
    out->as_id = false;
    return CN_OK;
}

/* Whether a part of a filter is left out because its variable has no value. The filter of a mutation refuses it: with
 * a condition less it would write nodes the request does not name. */
static cn_status filter_omitted(struct gql_lower *lower, const struct gql_frame *frame, plan_ref ref, bool *out)
{
    struct gql_node variable;
    CN_TRY(omitted(lower, ref, out));
    if (!*out || frame->mode == MODE_QUERY) return CN_OK;
    CN_TRY(gql_node_get(arena_of(lower), ref, &variable));
    struct gql_source name = span_src(lower, variable.name);
    return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, variable.offset,
                "Variable \"$%s\" in the filter of a mutation was not provided.", &name, nullptr);
}

/* Reads one field of a filter object: a nested and, or or not becomes an entry; the operators of a scalar field become
 * predicates; the some, none and every of a relationship become entries over its related nodes. */
static cn_status where_field(struct gql_lower *lower, struct gql_frame *frame, plan_ref self,
                             const struct gql_went *entry, const struct gql_node *item)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    struct gql_node value, op_node;
    struct gql_source name = span_src(lower, item->name), type_name;
    struct gql_mtype type;
    struct gql_mfield field;
    struct gql_expect expect;
    plan_ref field_ref = 0;
    bool is_and = false, is_or = false, is_not = false, left_out = false;
    CN_TRY(filter_omitted(lower, frame, item->first, &left_out));
    if (left_out) return CN_OK;
    CN_TRY(gql_span_is(scanner, item->name, "and", &is_and));
    CN_TRY(gql_span_is(scanner, item->name, "or", &is_or));
    CN_TRY(gql_span_is(scanner, item->name, "not", &is_not));
    if (is_and || is_or || is_not) {
        CN_TRY(suffix_expect(lower, entry->type, "_Where", !is_not, false, &expect));
    } else {
        CN_TRY(plan_arena_read(arena, entry->type, &type, sizeof type));
        CN_TRY(type_field(lower, &type, &name, &field_ref, &field));
        CN_TRY(record_src(lower, type.name, &type_name));
        if (field_ref == 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, item->offset,
                        "Field \"%s\" is not defined by the filter of type \"%s\".", &name, &type_name);
        CN_TRY(filter_expect(lower, &field, &expect));
    }
    CN_TRY(unroll(lower, item->first, &expect));
    CN_TRY(gql_node_get(arena, item->first, &value));
    struct gql_went child = {.parent = self, .owner = entry->owner, .type = entry->type, .elem = entry->elem};
    if (is_and || is_or) {
        child.kind = value.kind == GQL_LIST ? (is_or ? W_OR_LIST : W_AND_LIST) : W_OBJECT;
        child.next = value.first;
    } else if (is_not) {
        child = (struct gql_went){.parent = self,
                                  .owner = entry->owner,
                                  .type = entry->type,
                                  .elem = entry->elem,
                                  .kind = W_OBJECT,
                                  .negate = 1,
                                  .next = value.first};
    }
    if (is_and || is_or || is_not) {
        if (value.kind != GQL_OBJECT && value.kind != GQL_LIST)
            return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, value.offset, "expected a filter object");
        return went_push(arena, &frame->where_top, &child);
    }
    if (value.kind != GQL_OBJECT)
        return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, value.offset, "expected a filter object");
    for (plan_ref ref = value.first; ref != 0; ref = op_node.next) {
        CN_TRY(gql_node_get(arena, ref, &op_node));
        CN_TRY(filter_omitted(lower, frame, op_node.first, &left_out));
        if (left_out) continue;
        if (field.scalar < GQL_SC_OBJECT) {
            plan_ref predicate = 0, self_acc = 0;
            CN_TRY(scalar_op(lower, &field, entry->elem, &op_node, &predicate));
            struct gql_went current;
            CN_TRY(plan_arena_read(arena, self, &current, sizeof current));
            self_acc = current.acc;
            CN_TRY(plan_list_append(arena, &self_acc, predicate));
            current.acc = self_acc;
            current.acc_count++;
            CN_TRY(plan_arena_write(arena, self, &current, sizeof current));
            continue;
        }
        static const char *const quants[] = {"some", "none", "every"};
        uint8_t quant = 0;
        for (uint8_t i = 0; i < 3 && quant == 0; i++) {
            bool matched = false;
            CN_TRY(gql_span_is(scanner, op_node.name, quants[i], &matched));
            if (matched) quant = Q_SOME + i;
        }
        if (quant == 0) {
            name = span_src(lower, op_node.name);
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, op_node.offset,
                        "Unknown relationship filter \"%s\": use some, none or every.", &name, nullptr);
        }
        struct gql_node inner;
        CN_TRY(suffix_expect(lower, field.target, "_Where", false, false, &expect));
        CN_TRY(unroll(lower, op_node.first, &expect));
        CN_TRY(gql_node_get(arena, op_node.first, &inner));
        if (inner.kind != GQL_OBJECT)
            return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, inner.offset, "expected a filter object");
        struct gql_went related = {.parent = self,
                                   .type = field.target,
                                   .elem = 1,
                                   .width = 3,
                                   .kind = W_OBJECT,
                                   .quant = quant,
                                   .next = inner.first};
        CN_TRY(related_plan(lower, &field, &related.plan));
        CN_TRY(went_push(arena, &frame->where_top, &related));
    }
    return CN_OK;
}

static cn_status bool_const(struct plan_arena *arena, bool yes, plan_ref *out)
{
    const val_ref value = {.tag = yes ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return gql_const_expr(arena, &value, out);
}

/* A closed relationship entry: it's filtered related nodes form a MARK column of the owner's plan. every looks for a
 * related node that does not pass its filter: false or null. */
static cn_status where_mark(struct plan_arena *arena, const struct gql_went *entry, plan_ref predicate, plan_ref *out)
{
    plan_ref inner = entry->plan, mark = 0, owner_ref = 0;
    struct gql_went parent, owner;
    if (predicate != 0) {
        if (entry->quant == Q_EVERY) {
            plan_ref passes = 0, fails = 0;
            CN_TRY(bool_const(arena, false, &passes));
            CN_TRY(bool_const(arena, true, &fails));
            CN_TRY(expr_of(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, predicate, passes, &predicate));
            CN_TRY(expr_child(arena, predicate, fails));
        }
        struct plan_filter filter = {.predicate = predicate};
        CN_TRY(node_new(arena, PLAN_OP_FILTER, inner, &filter, sizeof filter, &inner));
    }
    CN_TRY(plan_arena_read(arena, entry->parent, &parent, sizeof parent));
    owner_ref = parent.owner;
    CN_TRY(plan_arena_read(arena, owner_ref, &owner, sizeof owner));
    struct plan_apply apply = {.mark_col = owner.width};
    CN_TRY(plan_list_append(arena, &apply.arguments, owner.elem));
    plan_ref joined = 0;
    CN_TRY(node_new(arena, PLAN_OP_APPLY, owner.plan, &apply, sizeof apply, &joined));
    CN_TRY(plan_node_child_add(arena, joined, inner));
    CN_TRY(node_join(arena, joined, PLAN_JOIN_MARK, 0));
    owner.plan = joined;
    const struct plan_expr has_row = {
        .kind = PLAN_EXPR_COLUMN, .arg = owner.width++, .type = {.tags = 1u << FMT_TAG_TRUE | 1u << FMT_TAG_FALSE}};
    CN_TRY(plan_arena_new(arena, &has_row, sizeof has_row, &mark));
    CN_TRY(plan_arena_write(arena, owner_ref, &owner, sizeof owner));
    if (entry->quant == Q_SOME) {
        *out = mark;
        return CN_OK;
    }
    return expr_of(arena, PLAN_EXPR_NOT, 0, mark, 0, out);
}

/* Opens the where argument of a frame over its element: the root entry owns the frame's plan, which grows by the MARK
 * columns of relationship filters. */
static cn_status where_open(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node value;
    struct gql_expect expect;
    bool left_out = false;
    CN_TRY(filter_omitted(lower, frame, frame->where_value, &left_out));
    CN_TRY(suffix_expect(lower, frame->type, "_Where", false, false, &expect));
    CN_TRY(unroll(lower, frame->where_value, &expect));
    CN_TRY(gql_node_get(arena, frame->where_value, &value));
    if (value.kind != GQL_OBJECT)
        return gql_error(scanner_of(lower)->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, value.offset,
                         "expected a filter object");
    struct gql_went root = {.type = frame->type,
                            .plan = frame->plan,
                            .elem = frame->elem_col,
                            .width = frame->width,
                            .kind = W_OBJECT,
                            .next = value.first};
    frame->where_top = 0;
    return went_push(arena, &frame->where_top, &root);
}

/* One step of the open where argument: reads one item or closes one object. When the root closes, the frame's plan
 * takes its Filter and *finished is set. */
static cn_status where_step(struct gql_lower *lower, struct gql_frame *frame, bool *finished)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref self = frame->where_top;
    struct gql_went entry;
    struct gql_node item;
    *finished = false;
    CN_TRY(plan_arena_read(arena, self, &entry, sizeof entry));
    if (entry.next != 0) {
        if (entry.kind != W_OBJECT) {
            struct gql_expect expect;
            bool left_out = false;
            CN_TRY(filter_omitted(lower, frame, entry.next, &left_out));
            CN_TRY(suffix_expect(lower, entry.type, "_Where", false, false, &expect));
            CN_TRY(unroll(lower, entry.next, &expect));
        }
        CN_TRY(gql_node_get(arena, entry.next, &item));
        entry.next = item.next;
        CN_TRY(plan_arena_write(arena, self, &entry, sizeof entry));
        if (entry.kind == W_OBJECT) return where_field(lower, frame, self, &entry, &item);
        if (item.kind != GQL_OBJECT)
            return gql_error(scanner_of(lower)->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, item.offset,
                             "expected a filter object");
        struct gql_went child = {.parent = self,
                                 .owner = entry.owner,
                                 .type = entry.type,
                                 .elem = entry.elem,
                                 .kind = W_OBJECT,
                                 .next = item.first};
        return went_push(arena, &frame->where_top, &child);
    }
    // No predicate is a filter every node passes.
    plan_ref result = 0;
    CN_TRY(combine(arena, &entry, &result));
    if (entry.negate)
        CN_TRY(result == 0 ? bool_const(arena, false, &result) : expr_of(arena, PLAN_EXPR_NOT, 0, result, 0, &result));
    frame->where_top = entry.below;
    if (entry.quant != 0 && (entry.quant != Q_EVERY || result != 0)) CN_TRY(where_mark(arena, &entry, result, &result));
    if (entry.parent == 0) {
        // The root's record holds the plan as its MARK columns left it.
        CN_TRY(plan_arena_read(arena, self, &entry, sizeof entry));
        frame->plan = entry.plan;
        frame->width = entry.width;
        *finished = true;
        struct plan_filter filter = {.predicate = result};
        return result != 0 ? node_new(arena, PLAN_OP_FILTER, frame->plan, &filter, sizeof filter, &frame->plan) : CN_OK;
    }
    struct gql_went parent;
    CN_TRY(plan_arena_read(arena, entry.parent, &parent, sizeof parent));
    if (result == 0 && parent.kind != W_OR_LIST) return CN_OK;
    if (result == 0) CN_TRY(bool_const(arena, true, &result));
    CN_TRY(plan_list_append(arena, &parent.acc, result));
    parent.acc_count++;
    return plan_arena_write(arena, entry.parent, &parent, sizeof parent);
}

/* orderBy: one object or a list of objects of field: ASC or DESC, as Sort keys. */
static cn_status order_by(struct gql_lower *lower, plan_ref value_ref, plan_ref type_ref, uint32_t elem, plan_ref *keys)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    struct gql_node value, object, item, direction;
    struct gql_expect expect;
    struct gql_mtype type_record;
    const struct gql_mtype *type = &type_record;
    CN_TRY(plan_arena_read(arena, type_ref, &type_record, sizeof type_record));
    CN_TRY(suffix_expect(lower, type_ref, "_OrderBy", true, false, &expect));
    CN_TRY(unroll(lower, value_ref, &expect));
    CN_TRY(gql_node_get(arena, value_ref, &value));
    expect.list = false;
    plan_ref objects = value.kind == GQL_LIST ? value.first : value_ref;
    for (plan_ref ref = objects; ref != 0; ref = value.kind == GQL_LIST ? object.next : 0) {
        CN_TRY(unroll(lower, ref, &expect));
        CN_TRY(gql_node_get(arena, ref, &object));
        if (object.kind != GQL_OBJECT)
            return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, object.offset, "expected an orderBy object");
        for (plan_ref field_ref = object.first; field_ref != 0; field_ref = item.next) {
            struct gql_mfield field;
            plan_ref found = 0;
            bool asc = false, desc = false;
            const struct gql_expect sort_direction = expect_text("SortDirection", false, false);
            CN_TRY(gql_node_get(arena, field_ref, &item));
            CN_TRY(unroll(lower, item.first, &sort_direction));
            CN_TRY(gql_node_get(arena, item.first, &direction));
            struct gql_source name = span_src(lower, item.name), type_name;
            CN_TRY(type_field(lower, type, &name, &found, &field));
            CN_TRY(record_src(lower, type->name, &type_name));
            if (found == 0 || field.scalar >= GQL_SC_OBJECT)
                return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, item.offset,
                            "\"%s\" is not a scalar field of type \"%s\".", &name, &type_name);
            if (is_null(&direction)) continue;
            bool named =
                direction.kind == GQL_ENUM || (direction.kind == GQL_BOUND && direction.mark == FMT_TAG_STRING);
            if (named) {
                CN_TRY(gql_span_is(scanner, direction.name, "ASC", &asc));
                CN_TRY(gql_span_is(scanner, direction.name, "DESC", &desc));
            }
            struct gql_source value_name = span_src(lower, direction.name);
            if (named && !asc && !desc)
                return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, direction.offset,
                            "Value \"%s\" does not exist in \"SortDirection\" enum.", &value_name, nullptr);
            if (!asc && !desc)
                return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, direction.offset,
                                 "Enum \"SortDirection\" cannot represent non-enum value.");
            struct plan_sort_key key = {.descending = desc};
            plan_ref key_ref = 0;
            CN_TRY(subject_expr(lower, item.offset, &field, elem, &key.expr));
            CN_TRY(plan_arena_new(arena, &key, sizeof key, &key_ref));
            CN_TRY(plan_list_append(arena, keys, key_ref));
        }
    }
    return CN_OK;
}

/* A list field's arguments (each at most once): where, orderBy, first, after. A null one is as one not given (a null
 * after is every row's own test: graphql_after). */
static cn_status read_list_arguments(struct gql_lower *lower, const struct gql_node *field_node,
                                     struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    static const char *const names[] = {"where", "orderBy", "first", "after"};
    plan_ref values[4] = {0};
    struct gql_node arg;
    struct gql_source field_name = span_src(lower, field_node->name);
    for (plan_ref ref = field_node->first; ref != 0; ref = arg.next) {
        CN_TRY(gql_node_get(arena, ref, &arg));
        if (arg.kind != GQL_ARGUMENT) continue;
        bool matched = false;
        uint8_t i = 0;
        for (; i < 4 && !matched; i++) CN_TRY(gql_span_is(scanner, arg.name, names[i], &matched));
        struct gql_source name = span_src(lower, arg.name);
        if (!matched)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "Unknown argument \"%s\" on field \"%s\".", &name, &field_name);
        if (values[i - 1] != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "There can be only one argument named \"%s\".", &name, nullptr);
        values[i - 1] = arg.first;
    }
    for (uint8_t i = 0; i < 3; i++) {
        if (values[i] == 0) continue;
        struct gql_expect expect = expect_text("Int", false, false);
        if (i < 2) {
            CN_TRY(suffix_expect(lower, frame->type, i == 0 ? "_Where" : "_OrderBy", i == 1, false, &expect));
            CN_TRY(unroll(lower, values[i], &expect));
        }
        CN_TRY(gql_node_get(arena, values[i], &arg));
        if (arg.kind == GQL_VARIABLE) {
            uint64_t index = 0;
            CN_TRY(variable_index(lower, &arg, &index));
            CN_TRY(check_variable(lower, &arg, &expect));
            const uint32_t types = variable_types(lower, index);
            if (types == 1u << FMT_TAG_NULL) values[i] = 0;
            if (types == 0) CN_TRY(variable_default(lower, &arg, &values[i]));
            if (values[i] != 0) CN_TRY(gql_node_get(arena, values[i], &arg));
        }
        if (is_null(&arg)) values[i] = 0;
    }
    frame->where_value = values[0];
    frame->order_value = values[1];
    frame->first_value = values[2];
    frame->after_value = values[3];
    return CN_OK;
}

/* Whether the frame selects _cursor, so that its order needs the element id as the last key. */
static cn_status selects_cursor(struct gql_lower *lower, const struct gql_frame *frame, bool *found)
{
    struct plan_arena *arena = arena_of(lower);
    *found = false;
    for (uint64_t i = 0; i < frame->n_cfields && !*found; i++) {
        plan_ref ref = 0;
        struct gql_cfield cfield;
        struct gql_node node;
        CN_TRY(plan_list_get(arena, frame->cfields, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &cfield, sizeof cfield));
        CN_TRY(gql_node_get(arena, cfield.field, &node));
        CN_TRY(gql_span_is(scanner_of(lower), node.name, "_cursor", found));
    }
    return CN_OK;
}

/* The sort keys of a list frame over the element in col: its orderBy, then the element id when it pages. */
static cn_status page_keys(struct gql_lower *lower, const struct gql_frame *frame, bool paged, uint64_t col,
                           plan_ref *keys, uint64_t *count)
{
    struct plan_arena *arena = arena_of(lower);
    *keys = 0;
    if (frame->order_value != 0) CN_TRY(order_by(lower, frame->order_value, frame->type, (uint32_t)col, keys));
    if (paged) {
        struct gql_mfield id_field = {.map = GQL_MAP_ID};
        struct plan_sort_key key = {0};
        plan_ref key_ref = 0;
        CN_TRY(subject_expr(lower, 0, &id_field, col, &key.expr));
        CN_TRY(plan_arena_new(arena, &key, sizeof key, &key_ref));
        CN_TRY(plan_list_append(arena, keys, key_ref));
    }
    return plan_list_count(arena, *keys, count);
}

/* A cursor call over the sort keys: graphql_cursor(key...) for _cursor, graphql_after(cursor, key, descending...) for
 * after. */
static cn_status cursor_call(struct gql_lower *lower, const char *name, plan_ref cursor, plan_ref keys, uint64_t count,
                             plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    uint32_t id = 0, argc = (uint32_t)(cursor != 0 ? 1 + 2 * count : count);
    CN_TRY(func_id(lower, 0, name, argc, &id));
    CN_TRY(expr_new(arena, PLAN_EXPR_CALL, 0, id, 0, out));
    if (cursor != 0) CN_TRY(expr_child(arena, *out, cursor));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref key_ref = 0;
        struct plan_sort_key key;
        CN_TRY(plan_list_get(arena, keys, i, &key_ref));
        CN_TRY(plan_arena_read(arena, key_ref, &key, sizeof key));
        CN_TRY(expr_child(arena, *out, key.expr));
        if (cursor == 0) continue;
        val_ref descending = {.tag = key.descending ? FMT_TAG_TRUE : FMT_TAG_FALSE};
        plan_ref flag = 0;
        CN_TRY(gql_const_expr(arena, &descending, &flag));
        CN_TRY(expr_child(arena, *out, flag));
    }
    return CN_OK;
}

/* After the where filter: after (strictly past the cursor in the same order), orderBy (Sort) and first (Limit). */
static cn_status finish_list_arguments(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    bool cursor = false;
    CN_TRY(selects_cursor(lower, frame, &cursor));
    bool paged = cursor || frame->after_value != 0;
    plan_ref keys = 0;
    uint64_t count = 0;
    CN_TRY(page_keys(lower, frame, paged, frame->elem_col, &keys, &count));
    if (frame->after_value != 0) {
        struct gql_expect text = expect_text("String", false, false);
        plan_ref after = 0, test = 0;
        CN_TRY(value_expr(lower, frame->after_value, &text, &after));
        CN_TRY(cursor_call(lower, "graphql_after", after, keys, count, &test));
        struct plan_filter filter = {.predicate = test};
        CN_TRY(node_new(arena, PLAN_OP_FILTER, frame->plan, &filter, sizeof filter, &frame->plan));
    }
    if (count != 0) {
        struct plan_sort sort = {.keys = keys};
        CN_TRY(node_new(arena, PLAN_OP_SORT, frame->plan, &sort, sizeof sort, &frame->plan));
    }
    if (frame->first_value != 0) {
        struct gql_node first;
        struct plan_limit limit = {0};
        CN_TRY(gql_node_get(arena, frame->first_value, &first));
        int64_t number = 0;
        if (first.kind == GQL_INT) CN_TRY(integer_value(lower, &first, &number));
        if ((first.kind != GQL_INT && first.kind != GQL_VARIABLE) || number < 0 || number > INT32_MAX)
            return gql_error(scanner_of(lower)->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, first.offset,
                             "first is an Int of 0 or more");
        struct gql_expect integer = expect_text("Int", false, false);
        CN_TRY(value_expr(lower, frame->first_value, &integer, &limit.limit));
        CN_TRY(node_new(arena, PLAN_OP_LIMIT, frame->plan, &limit, sizeof limit, &frame->plan));
    }
    return CN_OK;
}

/* The AND of two conditions, where 0 stands for always. */
static cn_status both(struct plan_arena *arena, plan_ref lhs, plan_ref rhs, plan_ref *out)
{
    if (lhs == 0 || rhs == 0) {
        *out = lhs != 0 ? lhs : rhs;
        return CN_OK;
    }
    return expr_of(arena, PLAN_EXPR_AND, 0, lhs, rhs, out);
}

/* Whether a field or fragment stays after @skip and @include: a literal argument decides now (*keep), and a variable
 * gives the condition under which the response field is kept, evaluated once when the statement runs. */
static cn_status included(struct gql_lower *lower, plan_ref first, bool *keep, plan_ref *condition)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    struct gql_node directive, arg, value;
    *keep = true;
    *condition = 0;
    for (plan_ref ref = first; ref != 0; ref = directive.next) {
        CN_TRY(gql_node_get(arena, ref, &directive));
        if (directive.kind != GQL_DIRECTIVE) continue;
        bool skip = false, include = false;
        CN_TRY(gql_span_is(scanner, directive.name, "skip", &skip));
        CN_TRY(gql_span_is(scanner, directive.name, "include", &include));
        struct gql_source name = span_src(lower, directive.name);
        if (!skip && !include)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, directive.offset, "Unknown directive \"@%s\".",
                        &name, nullptr);
        bool is_if = false;
        if (directive.first != 0) {
            CN_TRY(gql_node_get(arena, directive.first, &arg));
            CN_TRY(gql_span_is(scanner, arg.name, "if", &is_if));
        }
        if (!is_if || directive.child_count != 1)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, directive.offset,
                        "Directive \"@%s\" takes one argument if.", &name, nullptr);
        CN_TRY(gql_node_get(arena, arg.first, &value));
        if (value.kind == GQL_VARIABLE) {
            struct gql_expect boolean = expect_text("Boolean", false, true);
            plan_ref test = 0;
            CN_TRY(variable_expr(lower, arg.first, &boolean, &test));
            if (skip) CN_TRY(expr_of(arena, PLAN_EXPR_NOT, 0, test, 0, &test));
            CN_TRY(both(arena, *condition, test, condition));
            continue;
        }
        if (value.kind != GQL_BOOLEAN)
            return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, value.offset, "if takes a Boolean");
        if (((value.flags & GQL_F_TRUE) != 0) == skip) *keep = false;
    }
    return CN_OK;
}

/* The node types that a type stands for: itself when it is a node type, otherwise its members. */
static cn_status possible_types(struct gql_lower *lower, plan_ref type_ref, plan_ref *list, uint64_t *count)
{
    struct gql_mtype type;
    CN_TRY(plan_arena_read(arena_of(lower), type_ref, &type, sizeof type));
    if (type.is_node) {
        *list = 0;
        *count = 1;
        return plan_list_append(arena_of(lower), list, type_ref);
    }
    *list = type.members;
    *count = type.member_count;
    return CN_OK;
}

/* The number of node types two types share. */
static cn_status overlap(struct gql_lower *lower, plan_ref lhs, plan_ref rhs, uint64_t *shared)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref left = 0, right = 0;
    uint64_t left_count = 0, right_count = 0;
    CN_TRY(possible_types(lower, lhs, &left, &left_count));
    CN_TRY(possible_types(lower, rhs, &right, &right_count));
    *shared = 0;
    for (uint64_t i = 0; i < left_count; i++) {
        plan_ref one = 0;
        CN_TRY(plan_list_get(arena, left, i, &one));
        for (uint64_t j = 0; j < right_count; j++) {
            plan_ref other = 0;
            CN_TRY(plan_list_get(arena, right, j, &other));
            if (one == other) ++*shared;
        }
    }
    return CN_OK;
}

/* Whether every node type of lhs is one of rhs. */
static cn_status within(struct gql_lower *lower, plan_ref lhs, plan_ref rhs, bool *inside)
{
    plan_ref types = 0;
    uint64_t count = 0, shared = 0;
    CN_TRY(possible_types(lower, lhs, &types, &count));
    CN_TRY(overlap(lower, lhs, rhs, &shared));
    *inside = shared == count;
    return CN_OK;
}

/* Fragment's type condition against the type around it, *row_type or else the frame's: holds outright if that is a node
 * type, and holds per row (*row_type) if it is an interface or union whose elements may or may not be. *each: a row is
 * of a node type of *row_type that is also one of the type around. */
static cn_status condition_holds(struct gql_lower *lower, const struct gql_frame *frame, plan_ref condition,
                                 plan_ref *row_type, bool *each)
{
    *each = false;
    if (condition == 0) return CN_OK;
    const plan_ref around = *row_type != 0 ? *row_type : frame->type;
    struct plan_arena *arena = arena_of(lower);
    struct gql_node node;
    struct gql_source here;
    bool same = false, inside = false;
    uint64_t shared = 0;
    CN_TRY(gql_node_get(arena, condition, &node));
    struct gql_source name = span_src(lower, node.name);
    if (frame->intro != 0)
        here = gql_source_text(gql_intro_name(frame->intro));
    else
        CN_TRY(type_name_src(lower, around, &here));
    CN_TRY(gql_same(&lower->names, &name, &here, &same));
    if (same) return CN_OK;
    plan_ref named = 0;
    CN_TRY(gql_model_type(&lower->names, &lower->model, &name, &named));
    struct gql_mtype type = {0}, own = {0};
    if (named != 0) CN_TRY(plan_arena_read(arena, named, &type, sizeof type));
    if (named == 0 || (type.kind != GQL_OBJECT_TYPE && type.kind != GQL_INTERFACE_TYPE && type.kind != GQL_UNION_TYPE))
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node.offset, "Unknown type \"%s\".", &name, nullptr);
    if (around != 0) {
        CN_TRY(plan_arena_read(arena, around, &own, sizeof own));
        CN_TRY(overlap(lower, around, named, &shared));
    }
    if (shared == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_TYPE, node.offset,
                    "Fragment cannot be spread here as objects of type \"%s\" can never be of type \"%s\".", &here,
                    &name);
    if (own.is_node) return CN_OK;
    if (*row_type != 0) CN_TRY(within(lower, named, *row_type, &inside));
    *each = *row_type != 0 && !inside;
    *row_type = named;
    return CN_OK;
}

/* The model field a selection reads on type_ref, *found false for none (such as __typename). */
static cn_status selected_field(struct gql_lower *lower, plan_ref type_ref, const struct gql_node *field,
                                struct gql_mfield *out, bool *found)
{
    struct gql_mtype type;
    plan_ref ref = 0;
    *found = false;
    if (type_ref == 0) return CN_OK;
    CN_TRY(plan_arena_read(arena_of(lower), type_ref, &type, sizeof type));
    struct gql_source name = span_src(lower, field->name);
    CN_TRY(type_field(lower, &type, &name, &ref, out));
    *found = ref != 0;
    return CN_OK;
}

/* A field's return type as written, such as [Int!]!. */
static cn_status return_type_src(struct gql_lower *lower, const struct gql_mfield *field, struct gql_source *out)
{
    static const char *const builtins[] = {"Int", "Float", "String", "Boolean", "ID"};
    static const char *const tails[] = {"", "!", "]", "!]", "]!", "!]!"};
    struct gql_source named;
    if (field->scalar >= GQL_SC_INT && field->scalar <= GQL_SC_ID) {
        named = gql_source_text(builtins[field->scalar - GQL_SC_INT]);
    } else {
        struct gql_mtype type;
        CN_TRY(plan_arena_read(arena_of(lower), field->target, &type, sizeof type));
        CN_TRY(record_src(lower, type.name, &named));
    }
    uint32_t tail = field->list ? 2 + (field->item_non_null ? 1 : 0) + (field->non_null ? 2 : 0) : field->non_null;
    *out = gql_source_join(&named, tails[tail], false);
    if (field->list) *out = gql_source_after("[", out);
    return CN_OK;
}

/* Fields of one response key that are read on two object types must return the same shape: leaves of one type and the
 * same wrappers. Composite results are compared by their own selections. */
static cn_status same_shape(struct gql_lower *lower, const struct gql_frame *frame, const struct gql_cfield *seen,
                            const struct gql_node *field, plan_ref row_type, const struct gql_source *key)
{
    struct gql_mfield own, other;
    bool own_found = false, other_found = false;
    struct gql_node seen_node;
    CN_TRY(gql_node_get(arena_of(lower), seen->field, &seen_node));
    CN_TRY(selected_field(lower, row_type != 0 ? row_type : frame->type, field, &own, &own_found));
    CN_TRY(selected_field(lower, seen->row_type, &seen_node, &other, &other_found));
    if (!own_found || !other_found) return CN_OK;
    bool own_leaf = own.scalar < GQL_SC_OBJECT, other_leaf = other.scalar < GQL_SC_OBJECT;
    bool same = own.list == other.list && own.non_null == other.non_null && own_leaf == other_leaf &&
                (!own.list || own.item_non_null == other.item_non_null);
    if (same && own_leaf)
        same = own.scalar == other.scalar && (own.scalar < GQL_SC_CUSTOM || own.target == other.target);
    if (same) return CN_OK;
    struct gql_source first, second;
    char format[480];
    CN_TRY(return_type_src(lower, &other, &first));
    CN_TRY(return_type_src(lower, &own, &second));
    CN_TRY(gql_message(&lower->names, format, sizeof format,
                       "Fields \"%s\" conflict because they return conflicting types \"%s\" and \"%s\".", key, &first));
    return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, field->offset, format, &second, nullptr);
}

/* FNV-1a of response key, read in pieces. */
static cn_status key_hash(struct gql_lower *lower, const struct gql_source *key, uint64_t *hash)
{
    uint8_t piece[64];
    *hash = 0xcbf29ce484222325ull;
    for (uint64_t off = 0; off < key->len;) {
        uint32_t n = 0;
        CN_TRY(gql_source_read(&lower->names, key, off, piece, sizeof piece, &n));
        if (n == 0) return CN_ERR_INTERNAL;
        for (uint32_t i = 0; i < n; i++) *hash = (*hash ^ piece[i]) * 0x100000001b3ull;
        off += n;
    }
    return CN_OK;
}

/* Rebuilds the frame's buckets, four for each field and at least 16, with each chain in the order in which the fields
 * were added. */
static cn_status buckets_grow(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    uint64_t count = 16;
    while (count < 4 * (frame->n_cfields + 1)) count *= 2;
    frame->buckets = 0;
    frame->n_buckets = count;
    for (uint64_t i = 0; i < count; i++) CN_TRY(plan_list_append(arena, &frame->buckets, 0));
    for (uint64_t i = frame->n_cfields; i-- > 0;) {
        plan_ref ref = 0;
        struct gql_cfield cfield;
        CN_TRY(plan_list_get(arena, frame->cfields, i, &ref));
        for (; ref != 0; ref = cfield.twin) {
            CN_TRY(plan_arena_read(arena, ref, &cfield, sizeof cfield));
            CN_TRY(plan_list_get(arena, frame->buckets, cfield.hash & (count - 1), &cfield.chain));
            CN_TRY(plan_arena_write(arena, ref, &cfield, sizeof cfield));
            CN_TRY(plan_list_set(arena, frame->buckets, cfield.hash & (count - 1), ref));
        }
    }
    return CN_OK;
}

/* Makes the field at ref, read on an interface or union, one twin per node type. */
static cn_status field_split(struct gql_lower *lower, const struct gql_frame *frame, plan_ref ref,
                             struct gql_cfield *field)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref types = 0;
    uint64_t count = 0;
    CN_TRY(possible_types(lower, field->row_type != 0 ? field->row_type : frame->type, &types, &count));
    for (uint64_t i = count; i-- > 1;) {
        struct gql_cfield twin = *field;
        plan_ref twin_ref = 0;
        CN_TRY(plan_list_get(arena, types, i, &twin.row_type));
        CN_TRY(list_copy(arena, field->sets, &twin.sets));
        CN_TRY(plan_arena_new(arena, &twin, sizeof twin, &twin_ref));
        field->twin = field->chain = twin_ref;
    }
    CN_TRY(plan_list_get(arena, types, 0, &field->row_type));
    return plan_arena_write(arena, ref, field, sizeof *field);
}

/* Adds a field to a response key, merging the selection sets of a key that was selected again. The fields of the key
 * are located via its hash bucket, so one can read in linear time a selection of any number of fields of the key.
 * *split: nothing was added, as the key has a field on some of the node types only; it has one field per node type now,
 * and the caller adds this one type by type. */
static cn_status merge_field(struct gql_lower *lower, struct gql_frame *frame, plan_ref field_ref, plan_ref condition,
                             plan_ref row_type, bool *split)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node field;
    CN_TRY(gql_node_get(arena, field_ref, &field));
    struct gql_span key_span = field.aux.len != 0 ? field.aux : field.name;
    struct gql_source key = span_src(lower, key_span);
    plan_ref set = 0, last = 0, first = 0;
    uint64_t hash = 0;
    CN_TRY(find_child(arena, field.first, GQL_SELECTION_SET, &set));
    CN_TRY(key_hash(lower, &key, &hash));
    if (4 * (frame->n_cfields + 1) > frame->n_buckets) CN_TRY(buckets_grow(lower, frame));
    CN_TRY(plan_list_get(arena, frame->buckets, hash & (frame->n_buckets - 1), &first));
    for (plan_ref ref = first, next = 0; ref != 0; ref = next) {
        struct gql_cfield seen;
        struct gql_node other;
        bool same = false;
        CN_TRY(plan_arena_read(arena, ref, &seen, sizeof seen));
        last = ref;
        next = seen.chain;
        if (seen.hash == hash) CN_TRY(spans_equal(lower, seen.key, key_span, &same));
        if (!same) continue;
        CN_TRY(gql_node_get(arena, seen.field, &other));
        CN_TRY(spans_equal(lower, field.name, other.name, &same));
        if (seen.row_type != row_type) {
            const plan_ref here = row_type != 0 ? row_type : frame->type;
            const plan_ref there = seen.row_type != 0 ? seen.row_type : frame->type;
            struct gql_mtype type;
            uint64_t shared = 0;
            bool inside = false;
            CN_TRY(overlap(lower, here, there, &shared));
            if (shared == 0) {
                CN_TRY(same_shape(lower, frame, &seen, &field, row_type, &key));
                continue;
            }
            // A leaf that is always read on every element of there is read on these.
            CN_TRY(within(lower, here, there, &inside));
            if (same && inside && set == 0 && seen.sets == 0 && seen.condition == 0) return CN_OK;
            *split = true;
            CN_TRY(plan_arena_read(arena, there, &type, sizeof type));
            if (!type.is_node) CN_TRY(field_split(lower, frame, ref, &seen));
            continue;
        }
        if (!same)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, field.offset,
                        "Fields \"%s\" conflict because they select different fields.", &key, nullptr);
        CN_TRY(gql_same_arguments(&lower->names, lower->query, seen.field, field_ref, &same));
        if (!same)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, field.offset,
                        "Fields \"%s\" conflict because they have differing arguments.", &key, nullptr);
        // Selected again: kept when either selection is kept, and always when either is unconditional.
        if (seen.condition != 0 && condition != 0)
            CN_TRY(expr_of(arena, PLAN_EXPR_OR, 0, seen.condition, condition, &seen.condition));
        else
            seen.condition = 0;
        if (set != 0) CN_TRY(plan_list_append(arena, &seen.sets, set));
        return plan_arena_write(arena, ref, &seen, sizeof seen);
    }
    if (*split) return CN_OK;
    struct gql_cfield added = {
        .key = key_span, .field = field_ref, .condition = condition, .row_type = row_type, .hash = hash};
    plan_ref ref = 0;
    if (set != 0) CN_TRY(plan_list_append(arena, &added.sets, set));
    CN_TRY(plan_arena_new(arena, &added, sizeof added, &ref));
    CN_TRY(plan_list_append(arena, &frame->cfields, ref));
    frame->n_cfields++;
    if (last == 0) return plan_list_set(arena, frame->buckets, hash & (frame->n_buckets - 1), ref);
    struct gql_cfield tail;
    CN_TRY(plan_arena_read(arena, last, &tail, sizeof tail));
    tail.chain = ref;
    return plan_arena_write(arena, last, &tail, sizeof tail);
}

static cn_status add_field(struct gql_lower *lower, struct gql_frame *frame, plan_ref field_ref, plan_ref condition,
                           plan_ref row_type)
{
    plan_ref types = 0;
    uint64_t count = 0;
    bool split = false;
    CN_TRY(merge_field(lower, frame, field_ref, condition, row_type, &split));
    if (!split) return CN_OK;
    CN_TRY(possible_types(lower, row_type != 0 ? row_type : frame->type, &types, &count));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref type = 0;
        split = false;
        CN_TRY(plan_list_get(arena_of(lower), types, i, &type));
        CN_TRY(merge_field(lower, frame, field_ref, condition, type, &split));
    }
    return CN_OK;
}

static cn_status walk_push(struct plan_arena *arena, struct gql_frame *frame, plan_ref set, plan_ref fragment,
                           plan_ref condition, plan_ref row_type)
{
    for (plan_ref at = fragment ? frame->fragments : 0; at != 0;) {
        struct gql_walk seen;
        CN_TRY(plan_arena_read(arena, at, &seen, sizeof seen));
        if (seen.fragment == fragment && seen.row_type == row_type && (!seen.condition || seen.condition == condition))
            return CN_OK;
        at = seen.previous;
    }
    struct gql_node node;
    CN_TRY(gql_node_get(arena, set, &node));
    struct gql_walk walk = {.below = frame->walk,
                            .next = node.first,
                            .condition = condition,
                            .row_type = row_type,
                            .fragment = fragment,
                            .previous = frame->fragments};
    CN_TRY(plan_arena_new(arena, &walk, sizeof walk, &frame->walk));
    if (fragment) frame->fragments = frame->walk;
    return CN_OK;
}

/* Reads one selection of the frame's selection sets, following fragments. */
static cn_status collect_step(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_walk walk;
    struct gql_node node;
    plan_ref walk_ref = frame->walk, selection = 0;
    CN_TRY(plan_arena_read(arena, walk_ref, &walk, sizeof walk));
    if (walk.next == 0) {
        frame->walk = walk.below;
        return CN_OK;
    }
    selection = walk.next;
    CN_TRY(gql_node_get(arena, selection, &node));
    walk.next = node.next;
    CN_TRY(plan_arena_write(arena, walk_ref, &walk, sizeof walk));
    bool keep = true;
    plan_ref condition = 0;
    CN_TRY(included(lower, node.first, &keep, &condition));
    if (!keep) return CN_OK;
    CN_TRY(both(arena, walk.condition, condition, &condition));
    if (node.kind == GQL_FIELD) return add_field(lower, frame, selection, condition, walk.row_type);
    plan_ref type_condition = 0, set = 0, def = 0;
    if (node.kind == GQL_FRAGMENT_SPREAD) {
        struct gql_source name = span_src(lower, node.name);
        CN_TRY(gql_fragment_named(&lower->names, lower->query, node.name, &def));
        if (def == 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node.offset, "Unknown fragment \"%s\".", &name,
                        nullptr);
        CN_TRY(gql_node_get(arena, def, &node));
    }
    CN_TRY(find_child(arena, node.first, GQL_NAMED_TYPE, &type_condition));
    CN_TRY(find_child(arena, node.first, GQL_SELECTION_SET, &set));
    plan_ref row_type = walk.row_type, types = 0;
    uint64_t count = 0;
    bool each = false;
    CN_TRY(condition_holds(lower, frame, type_condition, &row_type, &each));
    if (!each) return walk_push(arena, frame, set, def, condition, row_type);
    CN_TRY(possible_types(lower, row_type, &types, &count));
    for (uint64_t i = 0; i < count; i++) {
        uint64_t shared = 0;
        CN_TRY(plan_list_get(arena, types, i, &row_type));
        CN_TRY(overlap(lower, row_type, walk.row_type, &shared));
        if (shared != 0) CN_TRY(walk_push(arena, frame, set, def, condition, row_type));
    }
    return CN_OK;
}

/* The root field named name: a node type's list field or its by-id field. */
static cn_status root_field(struct gql_lower *lower, const struct gql_source *name, plan_ref *type, bool *by_id)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_mtype candidate;
    *type = 0;
    for (uint64_t i = 0; i < lower->model.type_count; i++) {
        plan_ref ref = 0;
        struct gql_source label;
        bool list = false;
        CN_TRY(plan_list_get(arena, lower->model.types, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &candidate, sizeof candidate));
        if (!candidate.is_node) continue;
        CN_TRY(record_src(lower, candidate.label, &label));
        CN_TRY(gql_names_match(&lower->names, name, false, &label, true, nullptr, &list));
        CN_TRY(gql_names_match(&lower->names, name, false, &label, true, "ById", by_id));
        if (list || *by_id) {
            *type = ref;
            return CN_OK;
        }
    }
    return CN_OK;
}

/* A by-id field: its one argument, id, becomes a filter on the element id. */
static cn_status by_id_filter(struct gql_lower *lower, const struct gql_node *field_node, const struct gql_source *name,
                              struct gql_frame *child)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node arg = {0};
    plan_ref value = 0;
    for (plan_ref ref = field_node->first; ref != 0; ref = arg.next) {
        CN_TRY(gql_node_get(arena, ref, &arg));
        if (arg.kind != GQL_ARGUMENT) continue;
        bool matched = false;
        CN_TRY(gql_span_is(scanner_of(lower), arg.name, "id", &matched));
        struct gql_source arg_name = span_src(lower, arg.name);
        if (!matched || value != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "Unknown argument \"%s\" on field \"%s\".", &arg_name, name);
        value = arg.first;
    }
    if (value == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, field_node->offset,
                    "Field \"%s\" argument \"id\" of type \"ID!\" is required, but it was not provided.", name,
                    nullptr);
    struct gql_mfield id_field = {.map = GQL_MAP_ID};
    plan_ref subject = 0, test = 0;
    CN_TRY(subject_expr(lower, field_node->offset, &id_field, child->elem_col, &subject));
    struct gql_expect id = expect_text("ID", false, true);
    id.as_id = true;
    CN_TRY(value_expr(lower, value, &id, &value));
    CN_TRY(expr_of(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, subject, value, &test));
    struct plan_filter filter = {.predicate = test};
    return node_new(arena, PLAN_OP_FILTER, child->plan, &filter, sizeof filter, &child->plan);
}

static cn_status tree_field_new(struct gql_lower *lower, const struct gql_cfield *cfield, plan_ref value,
                                uint32_t flags, struct gql_frame *frame, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_span key = cfield->key;
    struct plan_tree_field field = {.value = value, .flags = flags, .condition = cfield->condition};
    CN_TRY(gql_name_span(&lower->names, scanner_of(lower), key, 0, &field.name));
    CN_TRY(plan_arena_new(arena, &field, sizeof field, out));
    return plan_list_append(arena, &frame->tree_fields, *out);
}

/* Sets the item key of an object or list tree field: the input columns that tell its items apart, first and second. */
static cn_status tree_item_key(struct gql_lower *lower, plan_ref field_ref, uint64_t first, uint64_t second, bool two)
{
    struct plan_arena *arena = arena_of(lower);
    struct plan_tree_field field;
    plan_ref key = 0;
    CN_TRY(plan_arena_read(arena, field_ref, &field, sizeof field));
    CN_TRY(plan_list_append(arena, &key, first));
    if (two) CN_TRY(plan_list_append(arena, &key, second));
    field.item_key = key;
    return plan_arena_write(arena, field_ref, &field, sizeof field);
}

static cn_status has_arguments(struct gql_lower *lower, const struct gql_node *field_node,
                               const struct gql_source *name)
{
    plan_ref arg = 0;
    CN_TRY(find_child(arena_of(lower), field_node->first, GQL_ARGUMENT, &arg));
    if (arg == 0) return CN_OK;
    struct gql_node node;
    CN_TRY(gql_node_get(arena_of(lower), arg, &node));
    struct gql_source arg_name = span_src(lower, node.name);
    return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, node.offset, "Unknown argument \"%s\" on field \"%s\".",
                &arg_name, name);
}

/* Lowers one collected field of the frame: a leaf becomes a tree field reading the element; an object field opens a
 * child frame with its own plan, pushed on the stack. */
/* The mutation field named name: create, update or delete, followed by the name of a node type. */
static cn_status mutation_field(struct gql_lower *lower, struct gql_span name, plan_ref *type, uint8_t *mode)
{
    static const char *const verbs[] = {"create", "update", "delete"};
    *type = 0;
    for (uint8_t i = 0; i < 3 && *type == 0 && name.len > 6; i++) {
        bool verb = false;
        CN_TRY(gql_span_is(scanner_of(lower), (struct gql_span){name.offset, 6}, verbs[i], &verb));
        if (!verb) continue;
        struct gql_source rest = span_src(lower, (struct gql_span){name.offset + 6, name.len - 6});
        struct gql_mtype candidate = {0};
        plan_ref found = 0;
        CN_TRY(gql_model_type(&lower->names, &lower->model, &rest, &found));
        if (found != 0) CN_TRY(plan_arena_read(arena_of(lower), found, &candidate, sizeof candidate));
        if (!candidate.is_node) continue;
        *type = found;
        *mode = MODE_CREATE + i;
    }
    return CN_OK;
}

/* A write operator: it may create or remove any node, relationship, label or property. */
static cn_status write_node(struct plan_arena *arena, uint16_t oper, plan_ref input, const void *record, uint32_t bytes,
                            plan_ref *out)
{
    static const uint8_t kinds[] = {PLAN_EFFECT_NODE_EXISTENCE, PLAN_EFFECT_REL_EXISTENCE, PLAN_EFFECT_LABEL,
                                    PLAN_EFFECT_TYPE, PLAN_EFFECT_PROP_KEY};
    CN_TRY(node_new(arena, oper, input, record, bytes, out));
    for (size_t i = 0; i < sizeof kinds; i++) CN_TRY(plan_effect_add(arena, *out, true, kinds[i], PLAN_ID_ANY));
    return CN_OK;
}

/* One written property: a MAP entry for create, a SetProperty item for update. */
static cn_status property_write(struct gql_lower *lower, const struct gql_frame *frame, const struct gql_mfield *field,
                                plan_ref value, const plan_ref *map, plan_ref *items)
{
    struct plan_arena *arena = arena_of(lower);
    if (map != nullptr) {
        plan_ref prop = 0;
        CN_TRY(expr_new(arena, PLAN_EXPR_PROP, 0, PLAN_ID_ANY, field->key, &prop));
        CN_TRY(expr_child(arena, prop, value));
        return expr_child(arena, *map, prop);
    }
    struct plan_write_item write = {.op = PLAN_WRITE_PROPERTY,
                                    .target_col = frame->elem_col,
                                    .key = PLAN_ID_ANY,
                                    .name = field->key,
                                    .value = value};
    plan_ref write_ref = 0;
    CN_TRY(plan_arena_new(arena, &write, sizeof write, &write_ref));
    return plan_list_append(arena, items, write_ref);
}

/* The written properties of an input object: a MAP for create, SetProperty items for update. Relationship fields are
 * left to the link steps. */
static cn_status input_properties(struct gql_lower *lower, const struct gql_frame *frame, plan_ref object_ref,
                                  plan_ref *map, plan_ref *items)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node object, item;
    struct gql_mtype type;
    struct gql_source type_name;
    CN_TRY(gql_node_get(arena, object_ref, &object));
    CN_TRY(plan_arena_read(arena, frame->type, &type, sizeof type));
    CN_TRY(record_src(lower, type.name, &type_name));
    if (map != nullptr) CN_TRY(expr_new(arena, PLAN_EXPR_MAP, 0, 0, 0, map));
    if (object.kind != GQL_OBJECT)
        return gql_error(scanner_of(lower)->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, object.offset,
                         "expected an input object");
    for (plan_ref ref = object.first; ref != 0; ref = item.next) {
        struct gql_mfield field;
        plan_ref found = 0, value = 0;
        CN_TRY(gql_node_get(arena, ref, &item));
        struct gql_source name = span_src(lower, item.name);
        CN_TRY(type_field(lower, &type, &name, &found, &field));
        if (found == 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, item.offset,
                        "Field \"%s\" is not defined by the input of type \"%s\".", &name, &type_name);
        if (field.map == GQL_MAP_ID)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_NOT_ALLOWED, item.offset,
                        "Field \"%s\" is the element id, which cannot be written.", &name, nullptr);
        bool left_out = false;
        CN_TRY(omitted(lower, item.first, &left_out));
        if (field.map == GQL_MAP_RELATIONSHIP || left_out) continue;
        struct gql_expect expect;
        CN_TRY(expect_field(lower, &field, field.list != 0, &expect));
        CN_TRY(value_expr(lower, item.first, &expect, &value));
        CN_TRY(property_write(lower, frame, &field, value, map, items));
    }
    return CN_OK;
}

/* The arguments of a mutation field: create(input), update(where, set), delete(where). create makes its node here. */
static cn_status read_mutation_arguments(struct gql_lower *lower, const struct gql_node *field_node,
                                         struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    struct gql_source field_name = span_src(lower, field_node->name);
    struct gql_node arg;
    for (plan_ref ref = field_node->first; ref != 0; ref = arg.next) {
        CN_TRY(gql_node_get(arena, ref, &arg));
        if (arg.kind != GQL_ARGUMENT) continue;
        bool is_where = false, is_input = false, is_set = false;
        CN_TRY(gql_span_is(scanner, arg.name, "where", &is_where));
        CN_TRY(gql_span_is(scanner, arg.name, "input", &is_input));
        CN_TRY(gql_span_is(scanner, arg.name, "set", &is_set));
        plan_ref *slot = is_where && frame->mode != MODE_CREATE   ? &frame->where_value
                         : is_input && frame->mode == MODE_CREATE ? &frame->input_value
                         : is_set && frame->mode == MODE_UPDATE   ? &frame->input_value
                                                                  : nullptr;
        struct gql_source name = span_src(lower, arg.name);
        if (slot == nullptr)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "Unknown argument \"%s\" on field \"%s\".", &name, &field_name);
        if (*slot != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "There can be only one argument named \"%s\".", &name, nullptr);
        *slot = arg.first;
    }
    if (frame->input_value != 0) {
        struct gql_expect expect;
        CN_TRY(suffix_expect(lower, frame->type, "_Input", false, true, &expect));
        CN_TRY(unroll(lower, frame->input_value, &expect));
    }
    if (frame->mode != MODE_DELETE && frame->input_value == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, field_node->offset,
                    frame->mode == MODE_CREATE ? "Field \"%s\" argument \"input\" is required, but it was not provided."
                                               : "Field \"%s\" argument \"set\" is required, but it was not provided.",
                    &field_name, nullptr);
    if (frame->mode != MODE_CREATE) return CN_OK;
    struct gql_mtype type;
    plan_ref values_node = 0, row = 0, labels = 0;
    CN_TRY(plan_arena_read(arena, frame->type, &type, sizeof type));
    struct plan_values values = {.n_rows = 1};
    CN_TRY(plan_list_append(arena, &values.rows, row));
    CN_TRY(node_new(arena, PLAN_OP_VALUES, 0, &values, sizeof values, &values_node));
    struct plan_create_item item = {.element = PLAN_ELEMENT_NODE};
    CN_TRY(label_expr(arena, type.label, &labels));
    CN_TRY(plan_list_append(arena, &item.labels, labels));
    CN_TRY(input_properties(lower, frame, frame->input_value, &item.properties, nullptr));
    struct plan_writes writes = {.graph = lower->graph};
    plan_ref item_ref = 0;
    CN_TRY(plan_arena_new(arena, &item, sizeof item, &item_ref));
    CN_TRY(plan_list_append(arena, &writes.items, item_ref));
    return write_node(arena, PLAN_OP_CREATE, values_node, &writes, sizeof writes, &frame->plan);
}

/* update's set: one SetProperty over the matched nodes. */
static cn_status update_properties(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_writes writes = {.graph = lower->graph};
    CN_TRY(input_properties(lower, frame, frame->input_value, nullptr, &writes.items));
    if (writes.items == 0) return CN_OK;
    return write_node(arena_of(lower), PLAN_OP_SET_PROPERTY, frame->plan, &writes, sizeof writes, &frame->plan);
}

/* One step over the relationship fields of the input: opens the next connect or disconnect. Its where filter then runs
 * over the frame's plan, swapped for the target nodes (connect) or the related ones (disconnect). */
static cn_status link_open(struct gql_lower *lower, struct gql_frame *frame, const struct gql_mfield *field,
                           bool connect);

static cn_status input_step(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    struct gql_node item, value;
    struct gql_mfield field;
    bool left_out = false;
    if (frame->entry_next == 0) {
        if (frame->input_next == 0) {
            frame->arg_stage = ARGS_DONE;
            return CN_OK;
        }
        struct gql_mtype type;
        plan_ref found = 0;
        CN_TRY(gql_node_get(arena, frame->input_next, &item));
        frame->input_next = item.next;
        CN_TRY(plan_arena_read(arena, frame->type, &type, sizeof type));
        struct gql_source name = span_src(lower, item.name);
        CN_TRY(type_field(lower, &type, &name, &found, &field));
        CN_TRY(omitted(lower, item.first, &left_out));
        if (found == 0 || field.map != GQL_MAP_RELATIONSHIP || left_out) return CN_OK;
        struct gql_expect expect;
        CN_TRY(suffix_expect(lower, field.target, "_Link", false, false, &expect));
        CN_TRY(unroll(lower, item.first, &expect));
        CN_TRY(gql_node_get(arena, item.first, &value));
        if (value.kind != GQL_OBJECT)
            return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_TYPE, value.offset,
                             "a relationship input is an object of connect and disconnect");
        frame->entry_next = value.first;
        frame->write_field = found;
        return CN_OK;
    }
    CN_TRY(gql_node_get(arena, frame->entry_next, &item));
    frame->entry_next = item.next;
    CN_TRY(plan_arena_read(arena, frame->write_field, &field, sizeof field));
    bool connect = false, disconnect = false;
    CN_TRY(gql_span_is(scanner, item.name, "connect", &connect));
    CN_TRY(gql_span_is(scanner, item.name, "disconnect", &disconnect));
    struct gql_source name = span_src(lower, item.name);
    if (!connect && !disconnect)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, item.offset,
                    "Unknown field \"%s\": use connect or disconnect.", &name, nullptr);
    if (disconnect && frame->mode == MODE_CREATE)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_NOT_ALLOWED, item.offset, "A node being created has nothing to %s.",
                    &name, nullptr);
    CN_TRY(omitted(lower, item.first, &left_out));
    if (left_out) return CN_OK;
    CN_TRY(link_open(lower, frame, &field, connect));
    frame->where_value = item.first;
    return where_open(lower, frame);
}

/* Swaps the frame's plan for the target nodes of a connect or the related nodes of a disconnect; link_finish joins it
 * back. */
static cn_status link_open(struct gql_lower *lower, struct gql_frame *frame, const struct gql_mfield *field,
                           bool connect)
{
    struct plan_arena *arena = arena_of(lower);
    frame->saved_plan = frame->plan;
    frame->saved_type = frame->type;
    frame->saved_elem = frame->elem_col;
    frame->saved_width = frame->width;
    frame->write_kind = connect ? LINK_CONNECT : LINK_DISCONNECT;
    frame->type = field->target;
    if (connect) {
        plan_ref labels = 0;
        bool none = false;
        CN_TRY(type_labels(lower, field->target, &labels, &none));
        struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = 0, .labels = labels, .graph = lower->graph};
        CN_TRY(node_new(arena, PLAN_OP_SCAN, 0, &scan, sizeof scan, &frame->plan));
        frame->elem_col = 0;
        frame->width = 1;
    } else {
        CN_TRY(related_plan(lower, field, &frame->plan));
        frame->elem_col = 1;
        frame->width = 3;
    }
    frame->arg_stage = ARGS_LINK_WHERE;
    return CN_OK;
}

/* Joins back a filtered connect or disconnect: for each written node, it Creates the relationship to every target or
 * Deletes every matching one, then gives one row per node again. */
static cn_status link_finish(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_mfield field;
    CN_TRY(plan_arena_read(arena, frame->write_field, &field, sizeof field));
    plan_ref link = 0, distinct_key = 0;
    uint32_t link_width = 0;
    if (frame->write_kind == LINK_CONNECT) {
        plan_ref argument = 0, cross = 0, rel_types = 0;
        CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &argument));
        struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
        CN_TRY(node_new(arena, PLAN_OP_APPLY, argument, &apply, sizeof apply, &cross));
        CN_TRY(plan_node_child_add(arena, cross, frame->plan));
        CN_TRY(node_join(arena, cross, PLAN_JOIN_CROSS, 0));
        link_width = 1 + frame->width + 1;
        struct plan_create_item item = {.element = PLAN_ELEMENT_RELATIONSHIP,
                                        .direction = field.direction,
                                        .out_col = link_width - 1,
                                        .from_col = 0,
                                        .to_col = 1 + frame->elem_col};
        CN_TRY(label_expr(arena, field.key, &rel_types));
        CN_TRY(plan_list_append(arena, &item.labels, rel_types));
        struct plan_writes writes = {.graph = lower->graph};
        plan_ref item_ref = 0;
        CN_TRY(plan_arena_new(arena, &item, sizeof item, &item_ref));
        CN_TRY(plan_list_append(arena, &writes.items, item_ref));
        CN_TRY(write_node(arena, PLAN_OP_CREATE, cross, &writes, sizeof writes, &link));
    } else {
        plan_ref target = 0;
        struct plan_delete removal = {.graph = lower->graph};
        CN_TRY(column_expr(arena, 2, &target));
        CN_TRY(plan_list_append(arena, &removal.targets, target));
        CN_TRY(write_node(arena, PLAN_OP_DELETE, frame->plan, &removal, sizeof removal, &link));
        link_width = frame->width;
    }
    struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
    CN_TRY(plan_list_append(arena, &apply.arguments, frame->saved_elem));
    CN_TRY(node_new(arena, PLAN_OP_APPLY, frame->saved_plan, &apply, sizeof apply, &frame->plan));
    CN_TRY(plan_node_child_add(arena, frame->plan, link));
    CN_TRY(node_join(arena, frame->plan, PLAN_JOIN_LEFT, 0));
    struct plan_distinct distinct = {0};
    CN_TRY(column_expr(arena, frame->saved_elem, &distinct_key));
    CN_TRY(plan_list_append(arena, &distinct.keys, distinct_key));
    CN_TRY(node_new(arena, PLAN_OP_DISTINCT, frame->plan, &distinct, sizeof distinct, &frame->plan));
    frame->type = frame->saved_type;
    frame->elem_col = frame->saved_elem;
    frame->width = frame->saved_width + link_width;
    frame->arg_stage = ARGS_INPUT;
    return CN_OK;
}

/* __typename: the type's name or, on an interface or union, the name of the member type of each element. */
static cn_status typename_value(struct gql_lower *lower, const struct gql_frame *frame, plan_ref *out)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_source name;
    struct gql_mtype type = {.is_node = 1};
    if (frame->intro != 0) {
        name = gql_source_text(gql_intro_name(frame->intro));
        return gql_string_const(&lower->names, &name, out);
    }
    if (frame->type != 0) CN_TRY(plan_arena_read(arena, frame->type, &type, sizeof type));
    if (type.is_node) {
        CN_TRY(type_name_src(lower, frame->type, &name));
        return gql_string_const(&lower->names, &name, out);
    }
    CN_TRY(expr_new(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, out));
    for (uint64_t i = 0; i < type.member_count; i++) {
        plan_ref member = 0, test = 0, text = 0;
        CN_TRY(plan_list_get(arena, type.members, i, &member));
        CN_TRY(is_type(lower, member, frame->abs_start + frame->elem_col, &test));
        CN_TRY(type_name_src(lower, member, &name));
        CN_TRY(gql_string_const(&lower->names, &name, &text));
        CN_TRY(expr_child(arena, *out, test));
        CN_TRY(expr_child(arena, *out, text));
    }
    return CN_OK;
}

/* value where test holds, else unbound. */
static cn_status unbound_unless(struct plan_arena *arena, plan_ref test, plan_ref *value)
{
    struct plan_expr expr;
    CN_TRY(expr_of(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, test, *value, value));
    CN_TRY(plan_arena_read(arena, *value, &expr, sizeof expr));
    expr.flags = PLAN_CASE_UNBOUND_ON_MISS;
    return plan_arena_write(arena, *value, &expr, sizeof expr);
}

/* A field read only on elements of row_type: unbound on the others, so the response leaves its key out there. An
 * element is of the first member type that holds, the one of its __typename. */
static cn_status per_row(struct gql_lower *lower, const struct gql_frame *frame, plan_ref row_type, plan_ref *value,
                         uint32_t *flags)
{
    if (row_type == 0) return CN_OK;
    struct plan_arena *arena = arena_of(lower);
    struct gql_mtype type;
    plan_ref test = 0;
    CN_TRY(plan_arena_read(arena, frame->type, &type, sizeof type));
    CN_TRY(expr_new(arena, PLAN_EXPR_CASE, PLAN_CASE_SEARCHED, 0, 0, &test));
    for (uint64_t i = 0; i < type.member_count; i++) {
        plan_ref member = 0, is_member = 0, kept = 0;
        uint64_t shared = 0;
        CN_TRY(plan_list_get(arena, type.members, i, &member));
        CN_TRY(is_type(lower, member, frame->abs_start + frame->elem_col, &is_member));
        CN_TRY(overlap(lower, member, row_type, &shared));
        CN_TRY(bool_const(arena, shared != 0, &kept));
        CN_TRY(expr_child(arena, test, is_member));
        CN_TRY(expr_child(arena, test, kept));
    }
    *flags |= PLAN_TREE_FIELD_PER_ROW;
    return unbound_unless(arena_of(lower), test, value);
}

/* _cursor: the item's position in the order of its list, opaque to the client. */
static cn_status cursor_value(struct gql_lower *lower, const struct gql_frame *frame, plan_ref *out)
{
    plan_ref keys = 0;
    uint64_t count = 0;
    CN_TRY(page_keys(lower, frame, true, frame->abs_start + frame->elem_col, &keys, &count));
    return cursor_call(lower, "graphql_cursor", 0, keys, count, out);
}

/* Introspection: __schema and __type read the schema's constant tables; a field of their objects reads a column of the
 * row, or the rows of another table to which that column links. */
static cn_status intro_argument(struct gql_lower *lower, const struct gql_node *field_node,
                                const struct gql_source *name, const char *allowed, plan_ref *value)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_node arg = {0};
    *value = 0;
    for (plan_ref ref = field_node->first; ref != 0; ref = arg.next) {
        CN_TRY(gql_node_get(arena, ref, &arg));
        if (arg.kind != GQL_ARGUMENT) continue;
        bool matched = false;
        struct gql_source arg_name = span_src(lower, arg.name);
        if (allowed != nullptr) CN_TRY(gql_span_is(scanner_of(lower), arg.name, allowed, &matched));
        if (!matched)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "Unknown argument \"%s\" on field \"%s\".", &arg_name, name);
        if (*value != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, arg.offset,
                        "There can be only one argument named \"%s\".", &arg_name, nullptr);
        *value = arg.first;
    }
    return CN_OK;
}

/* Pushes the frame of an introspection object field whose plan is set. */
static cn_status intro_open(struct gql_lower *lower, plan_ref frame_ref, struct gql_frame *frame,
                            const struct gql_cfield *cfield, struct gql_frame *child, uint32_t flags, plan_ref applies)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref value = 0, pushed = 0;
    child->below = frame_ref;
    child->sets = cfield->sets;
    child->field_node = cfield->field;
    child->abs_start = frame->abs_start + frame->width + frame->child_width;
    child->width = child->elem_col + gql_intro_width(child->intro);
    child->list = (flags & PLAN_TREE_FIELD_LIST) != 0;
    CN_TRY(column_expr(arena, child->abs_start + child->elem_col + gql_intro_present(child->intro), &value));
    if (applies != 0) {
        // A list that a kind of type does not have is null there, not empty. The parent's id is never null.
        CN_TRY(column_expr(arena, frame->abs_start + frame->elem_col, &value));
        CN_TRY(unbound_unless(arena, applies, &value));
        flags |= PLAN_TREE_FIELD_NULL_ON_UNBOUND;
    }
    CN_TRY(tree_field_new(lower, cfield, value, flags, frame, &child->tree_field));
    CN_TRY(tree_item_key(lower, child->tree_field, child->abs_start + child->elem_col + gql_intro_present(child->intro),
                         0, false));
    CN_TRY(plan_arena_write(arena, frame_ref, frame, sizeof *frame));
    CN_TRY(plan_arena_new(arena, child, sizeof *child, &pushed));
    lower->frames = pushed;
    return CN_OK;
}

static cn_status intro_root(struct gql_lower *lower, plan_ref frame_ref, struct gql_frame *frame,
                            const struct gql_cfield *cfield, const struct gql_node *node, const struct gql_source *name)
{
    struct plan_arena *arena = arena_of(lower);
    bool schema = false, type = false;
    CN_TRY(gql_span_is(scanner_of(lower), node->name, "__schema", &schema));
    CN_TRY(gql_span_is(scanner_of(lower), node->name, "__type", &type));
    if ((!schema && !type) || frame->mode != MODE_QUERY) {
        struct gql_source root = gql_source_text(frame->mode == MODE_QUERY ? "Query" : "Mutation");
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node->offset,
                    "Cannot query field \"%s\" on type \"%s\".", name, &root);
    }
    if (cfield->sets == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node->offset,
                    "Field \"%s\" of an object type must have a selection of subfields.", name, nullptr);
    if (!lower->intro.built) {
        // The tables are built one step at a time; the field is lowered again once they are whole.
        frame->next--;
        return gql_intro_step(lower);
    }
    struct gql_frame child = {.intro = schema ? GQL_IN_SCHEMA : GQL_IN_TYPE};
    plan_ref value = 0;
    CN_TRY(intro_argument(lower, node, name, schema ? nullptr : "name", &value));
    CN_TRY(gql_intro_values(lower, child.intro, &child.plan));
    if (type) {
        plan_ref subject = 0, test = 0;
        struct gql_expect text = expect_text("String", false, true);
        if (value == 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, node->offset,
                        "Field \"%s\" argument \"name\" of type \"String!\" is required, but it was not provided.",
                        name, nullptr);
        CN_TRY(value_expr(lower, value, &text, &value));
        CN_TRY(column_expr(arena, GQL_INTRO_TYPE_NAME, &subject));
        CN_TRY(expr_of(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, subject, value, &test));
        struct plan_filter filter = {.predicate = test};
        CN_TRY(node_new(arena, PLAN_OP_FILTER, child.plan, &filter, sizeof filter, &child.plan));
    }
    return intro_open(lower, frame_ref, frame, cfield, &child, schema ? PLAN_TREE_FIELD_NON_NULL : 0, 0);
}

/* Whether the __Type in the frame's row is of a kind that has the list field name; 0 means every kind has it. */
static cn_status kinds_with(struct gql_lower *lower, const struct gql_frame *frame, const char *name, plan_ref *out)
{
    static const struct {
        const char *field;
        const char *kinds[2];
    } kinded[] = {{"fields", {"OBJECT", "INTERFACE"}},
                  {"interfaces", {"OBJECT", "INTERFACE"}},
                  {"possibleTypes", {"INTERFACE", "UNION"}},
                  {"enumValues", {"ENUM", nullptr}},
                  {"inputFields", {"INPUT_OBJECT", nullptr}}};
    struct plan_arena *arena = arena_of(lower);
    *out = 0;
    for (size_t i = 0; i < sizeof kinded / sizeof kinded[0]; i++) {
        if (strcmp(kinded[i].field, name) != 0) continue;
        plan_ref kind = 0, kinds = 0;
        CN_TRY(column_expr(arena, frame->abs_start + frame->elem_col + GQL_INTRO_TYPE_KIND, &kind));
        CN_TRY(expr_new(arena, PLAN_EXPR_LIST, 0, 0, 0, &kinds));
        for (size_t k = 0; k < 2 && kinded[i].kinds[k] != nullptr; k++) {
            struct gql_source text = gql_source_text(kinded[i].kinds[k]);
            plan_ref item = 0;
            CN_TRY(gql_string_const(&lower->names, &text, &item));
            CN_TRY(expr_child(arena, kinds, item));
        }
        return expr_of(arena, PLAN_EXPR_IN, 0, kind, kinds, out);
    }
    return CN_OK;
}

/* A field of an introspection object. Linked rows match on their first column, an owner or a type's id; the parent's
 * row comes first through the Argument, so a parent column keeps its index. */
static cn_status intro_field(struct gql_lower *lower, plan_ref frame_ref, struct gql_frame *frame,
                             const struct gql_cfield *cfield, const struct gql_node *node,
                             const struct gql_source *name)
{
    struct plan_arena *arena = arena_of(lower);
    struct gql_source owner = gql_source_text(gql_intro_name(frame->intro));
    cn_status status = CN_OK;
    const struct gql_intro_field *field = gql_intro_field(frame->intro, &lower->names, name, &status);
    CN_TRY(status);
    if (field == nullptr)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node->offset,
                    "Cannot query field \"%s\" on type \"%s\".", name, &owner);
    uint32_t flags = (field->list ? PLAN_TREE_FIELD_LIST : 0) | (field->non_null ? PLAN_TREE_FIELD_NON_NULL : 0);
    plan_ref value = 0, tree = 0;
    bool listed = field->list && field->link == GQL_LINK_OWNER;
    CN_TRY(intro_argument(lower, node, name, listed ? "includeDeprecated" : nullptr, &value));
    if (value != 0) {
        struct gql_expect flag = expect_text("Boolean", false, false);
        CN_TRY(value_expr(lower, value, &flag, &value));
    }
    if (field->link == GQL_LINK_NONE) {
        if (cfield->sets != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node->offset,
                        "Field \"%s\" must not have a selection since its type has no subfields.", name, nullptr);
        CN_TRY(column_expr(arena, frame->abs_start + frame->elem_col + field->col, &value));
        return tree_field_new(lower, cfield, value, flags, frame, &tree);
    }
    if (cfield->sets == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node->offset,
                    "Field \"%s\" of an object type must have a selection of subfields.", name, nullptr);
    uint32_t parent_width = gql_intro_width(frame->intro);
    struct gql_frame child = {.intro = field->target, .elem_col = parent_width};
    plan_ref argument = 0, table = 0, own = 0, linked = 0, test = 0;
    struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
    CN_TRY(plan_node_new(arena, PLAN_OP_ARGUMENT, &argument));
    CN_TRY(gql_intro_values(lower, field->target, &table));
    CN_TRY(node_new(arena, PLAN_OP_APPLY, argument, &apply, sizeof apply, &child.plan));
    CN_TRY(plan_node_child_add(arena, child.plan, table));
    CN_TRY(node_join(arena, child.plan, PLAN_JOIN_CROSS, 0));
    if (field->link == GQL_LINK_ALL && field->target == GQL_IN_TYPE) {
        // types lists the named types, not the LIST and NON_NULL wrappers.
        CN_TRY(column_expr(arena, parent_width + GQL_INTRO_TYPE_NAME, &own));
        CN_TRY(expr_of(arena, PLAN_EXPR_IS_NULL, 1, own, 0, &test));
    } else if (field->link != GQL_LINK_ALL) {
        CN_TRY(column_expr(arena, parent_width, &own));
        CN_TRY(column_expr(arena, field->col, &linked));
        CN_TRY(field->link == GQL_LINK_IN ? expr_of(arena, PLAN_EXPR_IN, 0, own, linked, &test)
                                          : expr_of(arena, PLAN_EXPR_COMPARE, PLAN_CMP_EQ, own, linked, &test));
    }
    struct gql_source deprecated_name = gql_source_text("isDeprecated");
    const struct gql_intro_field *deprecated =
        listed ? gql_intro_field(field->target, &lower->names, &deprecated_name, &status) : nullptr;
    CN_TRY(status);
    if (deprecated != nullptr) {
        // A deprecated row is listed only when includeDeprecated is true; it is false when not given.
        plan_ref column = 0, kept = 0;
        CN_TRY(column_expr(arena, parent_width + deprecated->col, &column));
        CN_TRY(expr_of(arena, PLAN_EXPR_NOT, 0, column, 0, &kept));
        if (value != 0) CN_TRY(expr_of(arena, PLAN_EXPR_OR, 0, value, kept, &kept));
        if (test != 0) CN_TRY(expr_of(arena, PLAN_EXPR_AND, 0, test, kept, &kept));
        test = kept;
    }
    if (test != 0) {
        struct plan_filter filter = {.predicate = test};
        CN_TRY(node_new(arena, PLAN_OP_FILTER, child.plan, &filter, sizeof filter, &child.plan));
    }
    plan_ref applies = 0;
    if (frame->intro == GQL_IN_TYPE) CN_TRY(kinds_with(lower, frame, field->name, &applies));
    return intro_open(lower, frame_ref, frame, cfield, &child, flags, applies);
}

/* Lowers one collected field of the frame: a leaf becomes a tree field that reads the element, and an object field
 * opens a child frame with its own plan, which is pushed on the stack. */
static cn_status lower_field(struct gql_lower *lower, plan_ref frame_ref, struct gql_frame *frame, plan_ref cfield_ref)
{
    struct plan_arena *arena = arena_of(lower);
    struct lang_scanner *scanner = scanner_of(lower);
    struct gql_cfield cfield;
    struct gql_node node;
    struct gql_mtype type = {0};
    struct gql_source type_name;
    CN_TRY(plan_arena_read(arena, cfield_ref, &cfield, sizeof cfield));
    CN_TRY(gql_node_get(arena, cfield.field, &node));
    struct gql_source name = span_src(lower, node.name);
    plan_ref owner = cfield.row_type != 0 ? cfield.row_type : frame->type;
    if (owner != 0) CN_TRY(plan_arena_read(arena, owner, &type, sizeof type));
    CN_TRY(type_name_src(lower, owner, &type_name));
    plan_ref tree = 0, value = 0;
    bool typename_field = false, cursor_field = false;
    CN_TRY(gql_span_is(scanner, node.name, "__typename", &typename_field));
    CN_TRY(gql_span_is(scanner, node.name, "_cursor", &cursor_field));
    if (typename_field || (cursor_field && frame->list && frame->intro == 0)) {
        if (cfield.sets != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node.offset,
                        "Field \"%s\" must not have a selection since type \"String\" has no subfields.", &name,
                        nullptr);
        CN_TRY(has_arguments(lower, &node, &name));
        if (typename_field) CN_TRY(typename_value(lower, frame, &value));
        if (cursor_field) CN_TRY(cursor_value(lower, frame, &value));
        uint32_t flags = typename_field ? PLAN_TREE_FIELD_NON_NULL : 0;
        CN_TRY(per_row(lower, frame, cfield.row_type, &value, &flags));
        return tree_field_new(lower, &cfield, value, flags, frame, &tree);
    }
    if (frame->intro != 0) return intro_field(lower, frame_ref, frame, &cfield, &node, &name);
    uint8_t prefix[2] = {0};
    uint32_t got = 0;
    CN_TRY(gql_source_read(&lower->names, &name, 0, prefix, 2, &got));
    if (got == 2 && prefix[0] == '_' && prefix[1] == '_' && frame->type == 0)
        return intro_root(lower, frame_ref, frame, &cfield, &node, &name);

    struct gql_mfield field = {0};
    struct gql_frame child = {.below = frame_ref, .sets = cfield.sets, .field_node = cfield.field};
    child.abs_start = frame->abs_start + frame->width + frame->child_width;
    plan_ref found = 0;
    bool by_id = false;
    if (frame->mode == MODE_MUTATION) {
        CN_TRY(mutation_field(lower, node.name, &found, &child.mode));
        field = (struct gql_mfield){.scalar = GQL_SC_OBJECT, .list = 1, .target = found};
    } else if (frame->type == 0) {
        CN_TRY(root_field(lower, &name, &found, &by_id));
        field = (struct gql_mfield){.scalar = GQL_SC_OBJECT, .list = !by_id, .target = found};
    } else {
        CN_TRY(type_field(lower, &type, &name, &found, &field));
    }
    if (found == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node.offset,
                    "Cannot query field \"%s\" on type \"%s\".", &name, &type_name);
    uint32_t flags = (field.list ? PLAN_TREE_FIELD_LIST : 0) | (field.non_null ? PLAN_TREE_FIELD_NON_NULL : 0) |
                     (field.list && field.item_non_null ? PLAN_TREE_FIELD_ITEM_NON_NULL : 0);
    if (field.scalar < GQL_SC_OBJECT) {
        if (cfield.sets != 0)
            return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node.offset,
                        "Field \"%s\" must not have a selection since its type has no subfields.", &name, nullptr);
        CN_TRY(has_arguments(lower, &node, &name));
        if (frame->mode == MODE_DELETE) {
            // Read before the Delete: a projected column of the frame's own plan.
            plan_ref read = 0;
            CN_TRY(subject_expr(lower, node.offset, &field, frame->elem_col, &read));
            CN_TRY(plan_list_append(arena, &frame->projections, read));
            CN_TRY(column_expr(arena, frame->abs_start + frame->width++, &value));
            return tree_field_new(lower, &cfield, value, flags, frame, &tree);
        }
        CN_TRY(subject_expr(lower, node.offset, &field, frame->abs_start + frame->elem_col, &value));
        CN_TRY(per_row(lower, frame, cfield.row_type, &value, &flags));
        if (field.map == GQL_MAP_ID) flags |= PLAN_TREE_FIELD_ID;
        return tree_field_new(lower, &cfield, value, flags, frame, &tree);
    }
    if (frame->mode == MODE_DELETE)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_NOT_ALLOWED, node.offset,
                    "Field \"%s\" reads related nodes of a deleted node; select its own fields only.", &name, nullptr);
    if (cfield.sets == 0)
        return fail(lower, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node.offset,
                    "Field \"%s\" of an object type must have a selection of subfields.", &name, nullptr);
    child.type = field.target;
    child.list = field.list;
    child.by_id = by_id;
    child.arg_stage = ARGS_READ;
    if (child.mode == MODE_CREATE) {
        child.width = 1;
    } else if (frame->type == 0) {
        struct gql_mtype target;
        plan_ref labels = 0;
        CN_TRY(plan_arena_read(arena, field.target, &target, sizeof target));
        CN_TRY(label_expr(arena, target.label, &labels));
        struct plan_scan scan = {.element = PLAN_ELEMENT_NODE, .out_col = 0, .labels = labels, .graph = lower->graph};
        CN_TRY(node_new(arena, PLAN_OP_SCAN, 0, &scan, sizeof scan, &child.plan));
        child.width = 1;
    } else {
        CN_TRY(related_plan(lower, &field, &child.plan));
        child.width = 3;
        child.elem_col = 1;
    }
    CN_TRY(column_expr(arena, child.abs_start + child.elem_col, &value));
    CN_TRY(per_row(lower, frame, cfield.row_type, &value, &flags));
    CN_TRY(tree_field_new(lower, &cfield, value, flags, frame, &child.tree_field));
    // Parallel relationships share their node, so a related item is told apart by its relationship too.
    CN_TRY(tree_item_key(lower, child.tree_field, child.abs_start + child.elem_col, child.abs_start + 2,
                         child.width == 3));
    CN_TRY(plan_arena_write(arena, frame_ref, frame, sizeof *frame));
    plan_ref pushed = 0;
    CN_TRY(plan_arena_new(arena, &child, sizeof child, &pushed));
    lower->frames = pushed;
    return CN_OK;
}

/* The children of a frame side by side: the one child, or an ordered Union whose branches fill their own columns from
 * their start and leave the others unbound. */
static cn_status children_plan(struct plan_arena *arena, const struct gql_frame *frame, plan_ref *out, uint32_t *width)
{
    *width = frame->child_width;
    if (frame->n_children == 1) return plan_list_get(arena, frame->children, 0, out);
    struct plan_set_op set_op = {0};
    uint32_t start = 0;
    for (uint64_t i = 0; i < frame->n_children; i++) {
        plan_ref branch = 0, child_width = 0, columns = 0;
        CN_TRY(plan_list_get(arena, frame->widths, i, &child_width));
        for (uint32_t col = 0; col < child_width; col++) CN_TRY(plan_list_append(arena, &columns, col));
        CN_TRY(plan_list_append(arena, &set_op.columns, columns));
        CN_TRY(plan_list_append(arena, &set_op.keys, start));
        start += (uint32_t)child_width;
        CN_TRY(plan_list_get(arena, frame->children, i, &branch));
        if (i == 0) {
            CN_TRY(node_new(arena, PLAN_OP_UNION, branch, &set_op, sizeof set_op, out));
            CN_TRY(node_join(arena, *out, 0, PLAN_NODE_ORDERED_BRANCHES));
        } else {
            CN_TRY(plan_node_child_add(arena, *out, branch));
        }
    }
    // The column lists were completed after the record was copied in.
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, *out, &node));
    plan_ref params = node->params;
    plan_node_unpin(arena, *out);
    return plan_arena_write(arena, params, &set_op, sizeof set_op);
}

/* A frame whose fields are all lowered: its own plan is joined with its children and handed to its parent or, at the
 * root, the ConstructTree is put over the whole. */
static cn_status finish_frame(struct gql_lower *lower, struct gql_frame *frame)
{
    struct plan_arena *arena = arena_of(lower);
    plan_ref plan = frame->plan;
    uint32_t width = 0;
    if (frame->mode == MODE_DELETE) {
        plan_ref target = 0;
        struct plan_delete removal = {.detach = 1, .graph = lower->graph};
        if (frame->projections != 0) {
            struct plan_project project = {.items = frame->projections, .keep_input = 1};
            CN_TRY(node_new(arena, PLAN_OP_PROJECT, plan, &project, sizeof project, &plan));
        }
        CN_TRY(column_expr(arena, frame->elem_col, &target));
        CN_TRY(plan_list_append(arena, &removal.targets, target));
        CN_TRY(write_node(arena, PLAN_OP_DELETE, plan, &removal, sizeof removal, &plan));
    }
    if (frame->n_children != 0) {
        plan_ref inner = 0;
        CN_TRY(children_plan(arena, frame, &inner, &width));
        struct plan_apply apply = {.mark_col = PLAN_COL_NONE};
        if (frame->type != 0) CN_TRY(plan_list_append(arena, &apply.arguments, frame->elem_col));
        for (uint32_t col = 0; frame->intro != 0 && col < gql_intro_width(frame->intro); col++)
            CN_TRY(plan_list_append(arena, &apply.arguments, frame->elem_col + col));
        CN_TRY(node_new(arena, PLAN_OP_APPLY, plan, &apply, sizeof apply, &plan));
        CN_TRY(plan_node_child_add(arena, plan, inner));
        CN_TRY(node_join(arena, plan, PLAN_JOIN_LEFT, 0));
    }
    lower->frames = frame->below;
    if (frame->tree_field != 0) {
        struct plan_tree_field field;
        CN_TRY(plan_arena_read(arena, frame->tree_field, &field, sizeof field));
        field.children = frame->tree_fields;
        CN_TRY(plan_arena_write(arena, frame->tree_field, &field, sizeof field));
    }
    if (frame->below == 0) {
        // The response is the only column of the result, named response.
        struct plan_construct_tree tree = {.fields = frame->tree_fields};
        struct plan_result result = {0};
        struct gql_source text = {.len = 8, .text = "response"};
        plan_ref response = 0, name = 0;
        CN_TRY(node_new(arena, PLAN_OP_CONSTRUCT_TREE, plan, &tree, sizeof tree, &response));
        CN_TRY(gql_name_from(&lower->names, &text, 0, &name));
        CN_TRY(plan_list_append(arena, &result.columns, 0));
        CN_TRY(plan_list_append(arena, &result.names, name));
        return node_new(arena, PLAN_OP_RESULT, response, &result, sizeof result, &lower->root);
    }
    struct gql_frame parent;
    CN_TRY(plan_arena_read(arena, frame->below, &parent, sizeof parent));
    CN_TRY(plan_list_append(arena, &parent.children, plan));
    CN_TRY(plan_list_append(arena, &parent.widths, frame->width + width));
    parent.child_width += frame->width + width;
    parent.n_children++;
    return plan_arena_write(arena, frame->below, &parent, sizeof parent);
}

/* One step of a frame's arguments: they are read, then the where filter runs one step at a time, then the rest is
 * done. */
static cn_status argument_step(struct gql_lower *lower, struct gql_frame *frame)
{
    struct gql_node node;
    CN_TRY(gql_node_get(arena_of(lower), frame->field_node, &node));
    struct gql_source name = span_src(lower, node.name);
    if (frame->mode >= MODE_CREATE) {
        bool finished = false;
        switch (frame->arg_stage) {
        case ARGS_READ: {
            CN_TRY(read_mutation_arguments(lower, &node, frame));
            struct gql_node input = {0};
            if (frame->input_value != 0) CN_TRY(gql_node_get(arena_of(lower), frame->input_value, &input));
            frame->input_next = input.first;
            frame->arg_stage = frame->where_value != 0      ? ARGS_WHERE
                               : frame->mode == MODE_CREATE ? ARGS_INPUT
                                                            : ARGS_REST;
            return frame->where_value != 0 ? where_open(lower, frame) : CN_OK;
        }
        case ARGS_WHERE:
            CN_TRY(where_step(lower, frame, &finished));
            if (finished) frame->arg_stage = ARGS_REST;
            return CN_OK;
        case ARGS_REST:
            frame->arg_stage = frame->mode == MODE_UPDATE ? ARGS_INPUT : ARGS_DONE;
            return frame->mode == MODE_UPDATE ? update_properties(lower, frame) : CN_OK;
        case ARGS_INPUT: return input_step(lower, frame);
        default: CN_TRY(where_step(lower, frame, &finished)); return finished ? link_finish(lower, frame) : CN_OK;
        }
    }
    if (frame->arg_stage == ARGS_READ) {
        frame->arg_stage = ARGS_DONE;
        if (frame->by_id) return by_id_filter(lower, &node, &name, frame);
        if (!frame->list) return has_arguments(lower, &node, &name);
        CN_TRY(read_list_arguments(lower, &node, frame));
        frame->arg_stage = frame->where_value != 0 ? ARGS_WHERE : ARGS_REST;
        return frame->where_value != 0 ? where_open(lower, frame) : CN_OK;
    }
    if (frame->arg_stage == ARGS_WHERE) {
        bool finished = false;
        CN_TRY(where_step(lower, frame, &finished));
        if (finished) frame->arg_stage = ARGS_REST;
        return CN_OK;
    }
    frame->arg_stage = ARGS_DONE;
    return finish_list_arguments(lower, frame);
}

cn_status gql_lower_open(struct gql_lower *lower, const struct gql_names *names, struct gql_parser *query,
                         struct binder *binder, const struct gql_model *model, plan_ref operation, uint64_t graph)
{
    *lower = (struct gql_lower){
        .names = *names, .model = *model, .query = query, .binder = binder, .operation = operation, .graph = graph};
    struct plan_arena *arena = query->arena;
    struct gql_node op_node;
    CN_TRY(gql_node_get(arena, operation, &op_node));
    struct gql_frame root = {.mode = (op_node.flags & GQL_OP_MASK) == GQL_OP_MUTATION ? MODE_MUTATION : MODE_QUERY};
    plan_ref set = 0, row = 0;
    CN_TRY(find_child(arena, op_node.first, GQL_SELECTION_SET, &set));
    CN_TRY(plan_list_append(arena, &root.sets, set));
    struct plan_values values = {.n_rows = 1};
    CN_TRY(plan_list_append(arena, &values.rows, row));
    CN_TRY(node_new(arena, PLAN_OP_VALUES, 0, &values, sizeof values, &root.plan));
    return plan_arena_new(arena, &root, sizeof root, &lower->frames);
}

cn_status gql_lower_turn(struct gql_lower *lower, uint32_t budget, bool *done)
{
    struct plan_arena *arena = arena_of(lower);
    *done = false;
    for (uint32_t step = 0; step < budget; step++) {
        if (!lower->checked) {
            CN_TRY(gql_check_step(&lower->names, lower->query, &lower->check, &lower->checked));
            continue;
        }
        if (lower->frames == 0) {
            *done = true;
            return CN_OK;
        }
        plan_ref frame_ref = lower->frames;
        struct gql_frame frame;
        CN_TRY(plan_arena_read(arena, frame_ref, &frame, sizeof frame));
        if (!frame.started) {
            // The walk is a stack: the first selection set goes on last, so that it is read first.
            uint64_t count = 0;
            frame.started = 1;
            CN_TRY(plan_list_count(arena, frame.sets, &count));
            while (count-- > 0) {
                plan_ref set = 0;
                CN_TRY(plan_list_get(arena, frame.sets, count, &set));
                CN_TRY(walk_push(arena, &frame, set, 0, 0, 0));
            }
        } else if (frame.walk != 0) {
            CN_TRY(collect_step(lower, &frame));
        } else if (frame.arg_stage != 0) {
            cn_status status = argument_step(lower, &frame);
            if (lower->deferred) {
                *done = true;
                return CN_OK;
            }
            CN_TRY(status);
        } else if (frame.twin != 0 || frame.next < frame.n_cfields) {
            plan_ref cfield = frame.twin;
            struct gql_cfield field;
            if (cfield == 0) CN_TRY(plan_list_get(arena, frame.cfields, frame.next++, &cfield));
            CN_TRY(plan_arena_read(arena, cfield, &field, sizeof field));
            frame.twin = field.twin;
            CN_TRY(lower_field(lower, frame_ref, &frame, cfield));
            if (lower->frames != frame_ref) continue;
        } else {
            CN_TRY(finish_frame(lower, &frame));
            continue;
        }
        CN_TRY(plan_arena_write(arena, frame_ref, &frame, sizeof frame));
    }
    *done = lower->frames == 0;
    return *done ? CN_OK : LANG_YIELD;
}
