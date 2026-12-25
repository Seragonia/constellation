/* Introspection: the stored schema, the types that the mapping generates (T_Where, T_OrderBy, T_Input, T_Link,
 * T_ListFilter and the filters of scalars and enums) and the introspection types themselves, as constant tables. */
#include "gql_internal.h"

#include "fmt.h"

#include <string.h>

/* type: type, id: id, value: the type id the tables use to link types. */
struct intro_entry {
    plan_ref name;
    uint64_t id;
};

/* A type of fixed shape: its kind, and its fields or input fields as "name:Type", or its enum values. */
struct static_type {
    const char *name;
    const char *kind;
    const char *const *members;
};

#define MEMBERS(...) ((const char *const[]){__VA_ARGS__, nullptr})
static const struct static_type static_types[] = {
    {"Int", "SCALAR", nullptr},
    {"Float", "SCALAR", nullptr},
    {"String", "SCALAR", nullptr},
    {"Boolean", "SCALAR", nullptr},
    {"ID", "SCALAR", nullptr},
    {"SortDirection", "ENUM", MEMBERS("ASC", "DESC")},
    {"__TypeKind", "ENUM",
     MEMBERS("SCALAR", "OBJECT", "INTERFACE", "UNION", "ENUM", "INPUT_OBJECT", "LIST", "NON_NULL")},
    {"__DirectiveLocation", "ENUM",
     MEMBERS("QUERY", "MUTATION", "SUBSCRIPTION", "FIELD", "FRAGMENT_DEFINITION", "FRAGMENT_SPREAD", "INLINE_FRAGMENT",
             "VARIABLE_DEFINITION", "SCHEMA", "SCALAR", "OBJECT", "FIELD_DEFINITION", "ARGUMENT_DEFINITION",
             "INTERFACE", "UNION", "ENUM", "ENUM_VALUE", "INPUT_OBJECT", "INPUT_FIELD_DEFINITION")},
    {"__Schema", "OBJECT",
     MEMBERS("description:String", "types:[__Type!]!", "queryType:__Type!", "mutationType:__Type",
             "subscriptionType:__Type", "directives:[__Directive!]!")},
    {"__Type", "OBJECT",
     MEMBERS("kind:__TypeKind!", "name:String", "description:String", "specifiedByURL:String",
             "fields(includeDeprecated:Boolean=false):[__Field!]", "interfaces:[__Type!]", "possibleTypes:[__Type!]",
             "enumValues(includeDeprecated:Boolean=false):[__EnumValue!]",
             "inputFields(includeDeprecated:Boolean=false):[__InputValue!]", "ofType:__Type", "isOneOf:Boolean")},
    {"__Field", "OBJECT",
     MEMBERS("name:String!", "description:String", "args(includeDeprecated:Boolean=false):[__InputValue!]!",
             "type:__Type!", "isDeprecated:Boolean!", "deprecationReason:String")},
    {"__InputValue", "OBJECT",
     MEMBERS("name:String!", "description:String", "type:__Type!", "defaultValue:String", "isDeprecated:Boolean!",
             "deprecationReason:String")},
    {"__EnumValue", "OBJECT",
     MEMBERS("name:String!", "description:String", "isDeprecated:Boolean!", "deprecationReason:String")},
    {"__Directive", "OBJECT",
     MEMBERS("name:String!", "description:String", "locations:[__DirectiveLocation!]!",
             "args(includeDeprecated:Boolean=false):[__InputValue!]!", "isRepeatable:Boolean!")},
    {"IntFilter", "INPUT_OBJECT",
     MEMBERS("eq:Int", "ne:Int", "lt:Int", "lte:Int", "gt:Int", "gte:Int", "in:[Int!]", "isNull:Boolean")},
    {"FloatFilter", "INPUT_OBJECT",
     MEMBERS("eq:Float", "ne:Float", "lt:Float", "lte:Float", "gt:Float", "gte:Float", "in:[Float!]",
             "isNull:Boolean")},
    {"StringFilter", "INPUT_OBJECT",
     MEMBERS("eq:String", "ne:String", "lt:String", "lte:String", "gt:String", "gte:String", "in:[String!]",
             "isNull:Boolean", "contains:String", "startsWith:String", "endsWith:String")},
    {"BooleanFilter", "INPUT_OBJECT", MEMBERS("eq:Boolean", "ne:Boolean", "isNull:Boolean")},
    {"IDFilter", "INPUT_OBJECT", MEMBERS("eq:ID", "ne:ID", "in:[ID!]", "isNull:Boolean")},
    {"IntListFilter", "INPUT_OBJECT", MEMBERS("eq:[Int]", "ne:[Int]", "isNull:Boolean")},
    {"FloatListFilter", "INPUT_OBJECT", MEMBERS("eq:[Float]", "ne:[Float]", "isNull:Boolean")},
    {"StringListFilter", "INPUT_OBJECT", MEMBERS("eq:[String]", "ne:[String]", "isNull:Boolean")},
    {"BooleanListFilter", "INPUT_OBJECT", MEMBERS("eq:[Boolean]", "ne:[Boolean]", "isNull:Boolean")},
    {"IDListFilter", "INPUT_OBJECT", MEMBERS("eq:[ID]", "ne:[ID]", "isNull:Boolean")},
};
enum : uint64_t { STATIC_COUNT = sizeof static_types / sizeof static_types[0] };
/* Indexed by gql_scalar from GQL_SC_INT. */
static const char *const scalar_names[] = {"Int", "Float", "String", "Boolean", "ID"};
static const char *const generated_suffixes[] = {"_Where", "_OrderBy", "_Input", "_Link", "_ListFilter"};
enum : size_t { SUFFIX_COUNT = sizeof generated_suffixes / sizeof generated_suffixes[0] };
enum : size_t { SUFFIX_ORDER = 1, SUFFIX_INPUT = 2 };

static const struct gql_intro_field schema_fields[] = {
    {"description", 0, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"types", 0, GQL_LINK_ALL, GQL_IN_TYPE, 1, 1, {0}},
    {"queryType", 1, GQL_LINK_ID, GQL_IN_TYPE, 0, 1, {0}},
    {"mutationType", 2, GQL_LINK_ID, GQL_IN_TYPE, 0, 0, {0}},
    {"subscriptionType", 3, GQL_LINK_ID, GQL_IN_TYPE, 0, 0, {0}},
    {"directives", 0, GQL_LINK_ALL, GQL_IN_DIRECTIVE, 1, 1, {0}},
    {nullptr, 0, 0, 0, 0, 0, {0}},
};
static const struct gql_intro_field type_fields[] = {
    {"kind", 1, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"name", 2, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"description", 3, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"specifiedByURL", 5, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"isOneOf", 8, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"fields", 0, GQL_LINK_OWNER, GQL_IN_FIELD, 1, 0, {0}},
    {"interfaces", 6, GQL_LINK_IN, GQL_IN_TYPE, 1, 0, {0}},
    {"possibleTypes", 7, GQL_LINK_IN, GQL_IN_TYPE, 1, 0, {0}},
    {"enumValues", 0, GQL_LINK_OWNER, GQL_IN_ENUM, 1, 0, {0}},
    {"inputFields", 0, GQL_LINK_OWNER, GQL_IN_INPUT, 1, 0, {0}},
    {"ofType", 4, GQL_LINK_ID, GQL_IN_TYPE, 0, 0, {0}},
    {nullptr, 0, 0, 0, 0, 0, {0}},
};
static const struct gql_intro_field field_fields[] = {
    {"name", 2, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"description", 3, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"args", 1, GQL_LINK_OWNER, GQL_IN_INPUT, 1, 1, {0}},
    {"type", 4, GQL_LINK_ID, GQL_IN_TYPE, 0, 1, {0}},
    {"isDeprecated", 5, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"deprecationReason", 6, GQL_LINK_NONE, 0, 0, 0, {0}},
    {nullptr, 0, 0, 0, 0, 0, {0}},
};
static const struct gql_intro_field input_fields[] = {
    {"name", 1, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"description", 2, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"type", 3, GQL_LINK_ID, GQL_IN_TYPE, 0, 1, {0}},
    {"defaultValue", 4, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"isDeprecated", 5, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"deprecationReason", 6, GQL_LINK_NONE, 0, 0, 0, {0}},
    {nullptr, 0, 0, 0, 0, 0, {0}},
};
static const struct gql_intro_field enum_fields[] = {
    {"name", 1, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"description", 2, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"isDeprecated", 3, GQL_LINK_NONE, 0, 0, 1, {0}},
    {"deprecationReason", 4, GQL_LINK_NONE, 0, 0, 0, {0}},
    {nullptr, 0, 0, 0, 0, 0, {0}},
};
static const struct gql_intro_field directive_fields[] = {
    {"name", 1, GQL_LINK_NONE, 0, 0, 1, {0}},         {"description", 2, GQL_LINK_NONE, 0, 0, 0, {0}},
    {"locations", 3, GQL_LINK_NONE, 0, 1, 1, {0}},    {"args", 0, GQL_LINK_OWNER, GQL_IN_INPUT, 1, 1, {0}},
    {"isRepeatable", 4, GQL_LINK_NONE, 0, 0, 1, {0}}, {nullptr, 0, 0, 0, 0, 0, {0}},
};
static const struct gql_intro_field *const kind_fields[] = {nullptr,      schema_fields, type_fields,     field_fields,
                                                            input_fields, enum_fields,   directive_fields};
static const uint8_t kind_widths[] = {0, 4, 9, 7, 8, 6, 5};
static const char *const kind_names[] = {"",           "__Schema", "__Type", "__Field", "__InputValue", "__EnumValue",
                                         "__Directive"};

uint32_t gql_intro_width(uint8_t kind)
{
    return kind_widths[kind];
}

uint32_t gql_intro_present(uint8_t kind)
{
    // SCHEMA: queryType; every other kind: its id. The column is the item key of ConstructTree, which takes no string.
    static const uint8_t present[] = {0, 1, 0, 1, 7, 5, 0};
    return present[kind];
}

const char *gql_intro_name(uint8_t kind)
{
    return kind_names[kind];
}

const struct gql_intro_field *gql_intro_field(uint8_t kind, struct gql_names *names, const struct gql_source *name,
                                              cn_status *status)
{
    *status = CN_OK;
    for (const struct gql_intro_field *field = kind_fields[kind]; field->name != nullptr; field++) {
        struct gql_source text = gql_source_text(field->name);
        bool equal = false;
        *status = gql_same(names, name, &text, &equal);
        if (*status != CN_OK) return nullptr;
        if (equal) return field;
    }
    return nullptr;
}

/* Cells: constant expressions appended to a row. */
static cn_status cell_value(struct plan_arena *arena, plan_ref *row, const val_ref *value)
{
    plan_ref expr = 0;
    CN_TRY(gql_const_expr(arena, value, &expr));
    return plan_list_append(arena, row, expr);
}

static cn_status cell_id(struct plan_arena *arena, plan_ref *row, uint64_t id)
{
    val_ref value = {.tag = id != 0 ? FMT_TAG_INTEGER : FMT_TAG_NULL, .u.i = (int64_t)id};
    return cell_value(arena, row, &value);
}

static cn_status cell_nulls(struct plan_arena *arena, plan_ref *row, uint32_t count)
{
    val_ref value = {.tag = FMT_TAG_NULL};
    for (uint32_t i = 0; i < count; i++) CN_TRY(cell_value(arena, row, &value));
    return CN_OK;
}

static cn_status cell_false(struct plan_arena *arena, plan_ref *row)
{
    val_ref value = {.tag = FMT_TAG_FALSE};
    return cell_value(arena, row, &value);
}

static cn_status cell_text(struct gql_names *names, plan_ref *row, const struct gql_source *text)
{
    plan_ref expr = 0;
    CN_TRY(gql_string_const(names, text, &expr));
    return plan_list_append(names->arena, row, expr);
}

static cn_status cell_cstr(struct gql_names *names, plan_ref *row, const char *text)
{
    struct gql_source src = gql_source_text(text);
    return cell_text(names, row, &src);
}

static cn_status list_new(struct plan_arena *arena, plan_ref *out)
{
    struct plan_expr expr = {.kind = PLAN_EXPR_LIST, .type = {.tags = PLAN_TYPE_ANY_TAGS}};
    return plan_arena_new(arena, &expr, sizeof expr, out);
}

static cn_status list_add(struct plan_arena *arena, plan_ref list, plan_ref item)
{
    struct plan_expr expr;
    CN_TRY(plan_arena_read(arena, list, &expr, sizeof expr));
    CN_TRY(plan_list_append(arena, &expr.children, item));
    expr.child_count++;
    return plan_arena_write(arena, list, &expr, sizeof expr);
}

/* A list of type ids, or null for a type that has none of them. */
static cn_status cell_ids(struct plan_arena *arena, plan_ref *row, plan_ref ids, uint64_t count, bool listed)
{
    if (!listed) return cell_nulls(arena, row, 1);
    plan_ref list = 0;
    CN_TRY(list_new(arena, &list));
    for (uint64_t i = 0; i < count; i++) {
        plan_ref id = 0, item = 0;
        CN_TRY(plan_list_get(arena, ids, i, &id));
        val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)id};
        CN_TRY(gql_const_expr(arena, &value, &item));
        CN_TRY(list_add(arena, list, item));
    }
    return plan_list_append(arena, row, list);
}

static cn_status row_add(struct gql_lower *lower, uint8_t kind, plan_ref row)
{
    return plan_list_append(lower->names.arena, &lower->intro.rows[kind], row);
}

static cn_status name_add(struct gql_lower *lower, const struct gql_source *name, uint64_t *id)
{
    struct intro_entry entry = {.id = ++lower->intro.next_id};
    plan_ref ref = 0;
    CN_TRY(gql_name_from(&lower->names, name, 0, &entry.name));
    CN_TRY(plan_arena_new(lower->names.arena, &entry, sizeof entry, &ref));
    *id = entry.id;
    return plan_list_append(lower->names.arena, &lower->intro.names, ref);
}

static cn_status name_id(struct gql_lower *lower, const struct gql_source *name, uint64_t *id)
{
    struct plan_arena *arena = lower->names.arena;
    uint64_t count = 0;
    *id = 0;
    CN_TRY(plan_list_count(arena, lower->intro.names, &count));
    for (uint64_t i = 0; i < count && *id == 0; i++) {
        plan_ref ref = 0;
        struct intro_entry entry;
        bool equal = false;
        CN_TRY(plan_list_get(arena, lower->intro.names, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &entry, sizeof entry));
        CN_TRY(gql_record_is(&lower->names, entry.name, name, &equal));
        if (equal) *id = entry.id;
    }
    return *id != 0 ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status name_id_text(struct gql_lower *lower, const char *text, uint64_t *id)
{
    struct gql_source name = gql_source_text(text);
    return name_id(lower, &name, id);
}

static cn_status suffix_id(struct gql_lower *lower, plan_ref type_name, const char *suffix, uint64_t *id)
{
    struct gql_source name;
    CN_TRY(gql_source_of(&lower->names, type_name, &name));
    struct gql_source joined = gql_source_join(&name, suffix, false);
    return name_id(lower, &joined, id);
}

/* A TYPE row. interfaces and possible are lists of type ids; a wrapper has no name, but has the type that it wraps. */
struct type_row {
    const char *kind;
    const struct gql_source *name;
    uint64_t id, of_type;
    plan_ref interfaces, possible, description, specified_by;
    uint64_t interface_count, possible_count;
    bool one_of;
    uint8_t pad[7];
};

/* A description: the model's text, or null when it has none. */
static cn_status cell_description(struct gql_lower *lower, plan_ref *row, plan_ref record)
{
    struct gql_source text;
    if (record == 0) return cell_nulls(lower->names.arena, row, 1);
    CN_TRY(gql_source_of(&lower->names, record, &text));
    return cell_text(&lower->names, row, &text);
}

static cn_status type_row(struct gql_lower *lower, const struct type_row *type)
{
    struct plan_arena *arena = lower->names.arena;
    plan_ref row = 0;
    bool object = strcmp(type->kind, "OBJECT") == 0, interface = strcmp(type->kind, "INTERFACE") == 0;
    bool abstract = interface || strcmp(type->kind, "UNION") == 0;
    CN_TRY(cell_id(arena, &row, type->id));
    CN_TRY(cell_cstr(&lower->names, &row, type->kind));
    CN_TRY(type->name != nullptr ? cell_text(&lower->names, &row, type->name) : cell_nulls(arena, &row, 1));
    CN_TRY(cell_description(lower, &row, type->description));
    CN_TRY(cell_id(arena, &row, type->of_type));
    CN_TRY(cell_description(lower, &row, type->specified_by));
    CN_TRY(cell_ids(arena, &row, type->interfaces, type->interface_count, object || interface));
    CN_TRY(cell_ids(arena, &row, type->possible, type->possible_count, abstract));
    const val_ref one_of = {.tag = type->one_of ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    CN_TRY(strcmp(type->kind, "INPUT_OBJECT") == 0 ? cell_value(arena, &row, &one_of) : cell_nulls(arena, &row, 1));
    return row_add(lower, GQL_IN_TYPE, row);
}

static cn_status named_row(struct gql_lower *lower, const char *kind, const struct gql_source *name, uint64_t id)
{
    struct type_row row = {.kind = kind, .name = name, .id = id};
    return type_row(lower, &row);
}

/* A type reference: the named type wrapped in LIST and NON_NULL as written, with each wrapper a row of its own. */
static cn_status wrap(struct gql_lower *lower, const char *kind, uint64_t *id)
{
    struct type_row row = {.kind = kind, .id = ++lower->intro.next_id, .of_type = *id};
    *id = row.id;
    return type_row(lower, &row);
}

static cn_status type_ref(struct gql_lower *lower, uint64_t named, bool list, bool item_non_null, bool non_null,
                          uint64_t *id)
{
    *id = named;
    if (list && item_non_null) CN_TRY(wrap(lower, "NON_NULL", id));
    if (list) CN_TRY(wrap(lower, "LIST", id));
    if (non_null) CN_TRY(wrap(lower, "NON_NULL", id));
    return CN_OK;
}

/* A schema field's type: inside its outer list, the levels of a list of lists as the schema writes them. */
static cn_status field_ref(struct gql_lower *lower, uint64_t named, const struct gql_mfield *field, bool non_null,
                           uint64_t *id)
{
    if (field->inner == 0) return type_ref(lower, named, field->list, field->item_non_null, non_null, id);
    struct plan_arena *arena = lower->names.arena;
    struct gql_node node;
    plan_ref ref = field->inner, levels = 0;
    uint64_t depth = 0;
    CN_TRY(gql_node_get(arena, ref, &node));
    while (node.kind == GQL_LIST_TYPE) {
        CN_TRY(plan_list_append(arena, &levels, ref));
        depth++;
        ref = node.first;
        CN_TRY(gql_node_get(arena, ref, &node));
    }
    *id = named;
    if (node.flags & GQL_F_NON_NULL) CN_TRY(wrap(lower, "NON_NULL", id));
    while (depth-- > 0) {
        CN_TRY(plan_list_get(arena, levels, depth, &ref));
        CN_TRY(gql_node_get(arena, ref, &node));
        CN_TRY(wrap(lower, "LIST", id));
        if (node.flags & GQL_F_NON_NULL) CN_TRY(wrap(lower, "NON_NULL", id));
    }
    CN_TRY(wrap(lower, "LIST", id));
    if (non_null) CN_TRY(wrap(lower, "NON_NULL", id));
    return CN_OK;
}

/* A type written as text: Name, Name!, [Name], [Name!] or [Name!]!, where Name is a type of the tables above. */
static cn_status type_text(struct gql_lower *lower, const char *text, uint64_t *id)
{
    size_t len = strlen(text);
    bool non_null = text[len - 1] == '!', list = text[0] == '[';
    size_t end = len - (non_null ? 1 : 0) - (list ? 1 : 0);
    bool item_non_null = list && text[end - 1] == '!';
    size_t start = list ? 1 : 0, name_len = end - start - (item_non_null ? 1 : 0);
    char name[32] = {0};
    if (name_len >= sizeof name) return CN_ERR_INTERNAL;
    memcpy(name, text + start, name_len);
    uint64_t named = 0;
    CN_TRY(name_id_text(lower, name, &named));
    return type_ref(lower, named, list, item_non_null, non_null, id);
}

/* isDeprecated and deprecationReason: the model's @deprecated reason, or false and null when there is none. */
static cn_status cell_deprecation(struct gql_lower *lower, plan_ref *row, plan_ref reason)
{
    if (reason == 0) {
        CN_TRY(cell_false(lower->names.arena, row));
        return cell_nulls(lower->names.arena, row, 1);
    }
    val_ref deprecated = {.tag = FMT_TAG_TRUE};
    CN_TRY(cell_value(lower->names.arena, row, &deprecated));
    return cell_description(lower, row, reason);
}

static cn_status field_row(struct gql_lower *lower, uint64_t owner, const struct gql_source *name, uint64_t type,
                           plan_ref description, plan_ref deprecation, uint64_t *id)
{
    struct plan_arena *arena = lower->names.arena;
    plan_ref row = 0;
    *id = ++lower->intro.next_id;
    CN_TRY(cell_id(arena, &row, owner));
    CN_TRY(cell_id(arena, &row, *id));
    CN_TRY(cell_text(&lower->names, &row, name));
    CN_TRY(cell_description(lower, &row, description));
    CN_TRY(cell_id(arena, &row, type));
    CN_TRY(cell_deprecation(lower, &row, deprecation));
    return row_add(lower, GQL_IN_FIELD, row);
}

/* An argument or input field; default_value is its default written as GraphQL, or null. */
static cn_status input_row(struct gql_lower *lower, uint64_t owner, const struct gql_source *name, uint64_t type,
                           plan_ref description, const struct gql_source *default_value, plan_ref deprecation)
{
    struct plan_arena *arena = lower->names.arena;
    plan_ref row = 0;
    CN_TRY(cell_id(arena, &row, owner));
    CN_TRY(cell_text(&lower->names, &row, name));
    CN_TRY(cell_description(lower, &row, description));
    CN_TRY(cell_id(arena, &row, type));
    CN_TRY(default_value != nullptr ? cell_text(&lower->names, &row, default_value) : cell_nulls(arena, &row, 1));
    CN_TRY(cell_deprecation(lower, &row, deprecation));
    CN_TRY(cell_id(arena, &row, ++lower->intro.next_id));
    return row_add(lower, GQL_IN_INPUT, row);
}

static cn_status input_text(struct gql_lower *lower, uint64_t owner, const char *name, uint64_t type)
{
    struct gql_source src = gql_source_text(name);
    return input_row(lower, owner, &src, type, 0, nullptr, 0);
}

static cn_status enum_row(struct gql_lower *lower, uint64_t owner, const struct gql_source *name, plan_ref description,
                          plan_ref deprecation)
{
    struct plan_arena *arena = lower->names.arena;
    plan_ref row = 0;
    CN_TRY(cell_id(arena, &row, owner));
    CN_TRY(cell_text(&lower->names, &row, name));
    CN_TRY(cell_description(lower, &row, description));
    CN_TRY(cell_deprecation(lower, &row, deprecation));
    CN_TRY(cell_id(arena, &row, ++lower->intro.next_id));
    return row_add(lower, GQL_IN_ENUM, row);
}

/* Arguments written "name:Type" or "name:Type=default", separated by commas, become INPUT rows of owner. */
static cn_status static_arguments(struct gql_lower *lower, uint64_t owner, const char *text, size_t len)
{
    while (len > 0) {
        const char *comma = memchr(text, ',', len), *colon = memchr(text, ':', len);
        size_t item = comma != nullptr ? (size_t)(comma - text) : len;
        const char *equals = memchr(text, '=', item);
        char name[32] = {0}, type[32] = {0}, value[32] = {0};
        if (colon == nullptr) return CN_ERR_INTERNAL;
        size_t type_len = (equals != nullptr ? (size_t)(equals - text) : item) - (size_t)(colon + 1 - text);
        if ((size_t)(colon - text) >= sizeof name || type_len >= sizeof type) return CN_ERR_INTERNAL;
        memcpy(name, text, (size_t)(colon - text));
        memcpy(type, colon + 1, type_len);
        if (equals != nullptr) memcpy(value, equals + 1, item - (size_t)(equals + 1 - text));
        struct gql_source src = gql_source_text(name), written = gql_source_text(value);
        uint64_t type_id = 0;
        CN_TRY(type_text(lower, type, &type_id));
        CN_TRY(input_row(lower, owner, &src, type_id, 0, equals != nullptr ? &written : nullptr, 0));
        text += item + (comma != nullptr ? 1 : 0);
        len -= item + (comma != nullptr ? 1 : 0);
    }
    return CN_OK;
}

/* Members of a static type: enum values or "name(arguments):Type" for input fields. */
static cn_status emit_static(struct gql_lower *lower, const struct static_type *type)
{
    struct gql_source name = gql_source_text(type->name);
    uint64_t id = 0;
    bool input = strcmp(type->kind, "INPUT_OBJECT") == 0;
    CN_TRY(name_id(lower, &name, &id));
    CN_TRY(named_row(lower, type->kind, &name, id));
    for (const char *const *member = type->members; member != nullptr && *member != nullptr; member++) {
        const char *open = strchr(*member, '('), *close = strchr(*member, ')');
        const char *colon = strchr(close != nullptr ? close : *member, ':');
        char member_name[32] = {0};
        uint64_t member_type = 0, field = 0;
        if (colon == nullptr) {
            struct gql_source value = gql_source_text(*member);
            CN_TRY(enum_row(lower, id, &value, 0, 0));
            continue;
        }
        memcpy(member_name, *member, (size_t)((open != nullptr ? open : colon) - *member));
        struct gql_source src = gql_source_text(member_name);
        CN_TRY(type_text(lower, colon + 1, &member_type));
        if (input) {
            CN_TRY(input_row(lower, id, &src, member_type, 0, nullptr, 0));
            continue;
        }
        CN_TRY(field_row(lower, id, &src, member_type, 0, 0, &field));
        if (open != nullptr) CN_TRY(static_arguments(lower, field, open + 1, (size_t)(close - open - 1)));
    }
    return CN_OK;
}

/* The directives of the spec: their arguments in the form that static_arguments reads, and where they may appear. */
struct static_directive {
    const char *name;
    const char *arguments;
    const char *const *locations;
};
static const struct static_directive static_directives[] = {
    {"skip", "if:Boolean!", MEMBERS("FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT")},
    {"include", "if:Boolean!", MEMBERS("FIELD", "FRAGMENT_SPREAD", "INLINE_FRAGMENT")},
    {"deprecated", "reason:String=\"No longer supported\"",
     MEMBERS("FIELD_DEFINITION", "ARGUMENT_DEFINITION", "INPUT_FIELD_DEFINITION", "ENUM_VALUE")},
    {"specifiedBy", "url:String!", MEMBERS("SCALAR")},
    {"oneOf", "", MEMBERS("INPUT_OBJECT")},
};

static cn_status emit_directives(struct gql_lower *lower)
{
    struct plan_arena *arena = lower->names.arena;
    for (size_t i = 0; i < sizeof static_directives / sizeof static_directives[0]; i++) {
        const struct static_directive *directive = &static_directives[i];
        plan_ref row = 0, list = 0;
        uint64_t id = ++lower->intro.next_id;
        CN_TRY(cell_id(arena, &row, id));
        CN_TRY(cell_cstr(&lower->names, &row, directive->name));
        CN_TRY(cell_nulls(arena, &row, 1));
        CN_TRY(list_new(arena, &list));
        for (const char *const *location = directive->locations; *location != nullptr; location++) {
            plan_ref item = 0;
            struct gql_source text = gql_source_text(*location);
            CN_TRY(gql_string_const(&lower->names, &text, &item));
            CN_TRY(list_add(arena, list, item));
        }
        CN_TRY(plan_list_append(arena, &row, list));
        CN_TRY(cell_false(arena, &row));
        CN_TRY(row_add(lower, GQL_IN_DIRECTIVE, row));
        CN_TRY(static_arguments(lower, id, directive->arguments, strlen(directive->arguments)));
    }
    return CN_OK;
}

/* The roots: Query, Mutation when there is a node type, the schema row and the directives. */
static cn_status emit_roots(struct gql_lower *lower)
{
    struct plan_arena *arena = lower->names.arena;
    struct gql_source query = gql_source_text("Query"), mutation = gql_source_text("Mutation");
    plan_ref row = 0;
    CN_TRY(named_row(lower, "OBJECT", &query, lower->intro.query_id));
    if (lower->intro.mutation_id != 0) CN_TRY(named_row(lower, "OBJECT", &mutation, lower->intro.mutation_id));
    CN_TRY(cell_description(lower, &row, lower->model.description));
    CN_TRY(cell_id(arena, &row, lower->intro.query_id));
    CN_TRY(cell_id(arena, &row, lower->intro.mutation_id));
    CN_TRY(cell_nulls(arena, &row, 1));
    CN_TRY(row_add(lower, GQL_IN_SCHEMA, row));
    return emit_directives(lower);
}

/* The generated types that type has: no T_OrderBy without a field to order by, T_Input only for a node type, since an
 * input type without fields is not valid. */
static cn_status generates(struct gql_lower *lower, const struct gql_mtype *type, bool has[SUFFIX_COUNT])
{
    for (size_t i = 0; i < SUFFIX_COUNT; i++) has[i] = true;
    has[SUFFIX_ORDER] = false;
    has[SUFFIX_INPUT] = type->is_node != 0;
    for (uint64_t i = 0; i < type->field_count && !has[SUFFIX_ORDER]; i++) {
        plan_ref ref = 0;
        struct gql_mfield field;
        CN_TRY(plan_list_get(lower->names.arena, type->fields, i, &ref));
        CN_TRY(plan_arena_read(lower->names.arena, ref, &field, sizeof field));
        has[SUFFIX_ORDER] = field.scalar < GQL_SC_OBJECT;
    }
    return CN_OK;
}

/* A type name of the model, for an object, interface or union, the input type it generated; for an enum or custom
 * scalar the filters of a value and of a list. */
static cn_status register_type(struct gql_lower *lower, const struct gql_mtype *type)
{
    struct gql_source name;
    uint64_t id = 0;
    CN_TRY(gql_source_of(&lower->names, type->name, &name));
    CN_TRY(name_add(lower, &name, &id));
    if (type->is_node && lower->intro.mutation_id == 0) {
        struct gql_source mutation = gql_source_text("Mutation");
        CN_TRY(name_add(lower, &mutation, &lower->intro.mutation_id));
    }
    if (type->kind == GQL_ENUM_TYPE || type->kind == GQL_SCALAR_TYPE) {
        struct gql_source filter = gql_source_join(&name, "Filter", false);
        CN_TRY(name_add(lower, &filter, &id));
        filter = gql_source_join(&name, "ListFilter", false);
        return name_add(lower, &filter, &id);
    }
    bool has[SUFFIX_COUNT];
    CN_TRY(generates(lower, type, has));
    for (size_t i = 0; i < SUFFIX_COUNT && type->kind != GQL_INPUT_TYPE; i++) {
        if (!has[i]) continue;
        struct gql_source generated = gql_source_join(&name, generated_suffixes[i], false);
        CN_TRY(name_add(lower, &generated, &id));
    }
    return CN_OK;
}

/* The type that a model's field names, and the one that filters its values. */
static cn_status field_named(struct gql_lower *lower, const struct gql_mfield *field, uint64_t *named, uint64_t *filter)
{
    const char *suffix = field->list ? "ListFilter" : "Filter";
    if (field->scalar >= GQL_SC_INT && field->scalar <= GQL_SC_ID) {
        struct gql_source name = gql_source_text(scalar_names[field->scalar - GQL_SC_INT]);
        struct gql_source filter_name = gql_source_join(&name, suffix, false);
        CN_TRY(name_id(lower, &name, named));
        return name_id(lower, &filter_name, filter);
    }
    struct gql_mtype target;
    struct gql_source name;
    CN_TRY(plan_arena_read(lower->names.arena, field->target, &target, sizeof target));
    CN_TRY(gql_source_of(&lower->names, target.name, &name));
    CN_TRY(name_id(lower, &name, named));
    return suffix_id(lower, target.name, field->scalar >= GQL_SC_OBJECT ? "_ListFilter" : suffix, filter);
}

/* where orderBy, first, after of list field over type. */
static cn_status list_arguments(struct gql_lower *lower, uint64_t field, const struct gql_mtype *type)
{
    uint64_t where = 0, order = 0, number = 0, text = 0;
    bool has[SUFFIX_COUNT];
    CN_TRY(generates(lower, type, has));
    CN_TRY(suffix_id(lower, type->name, "_Where", &where));
    CN_TRY(type_text(lower, "Int", &number));
    CN_TRY(type_text(lower, "String", &text));
    CN_TRY(input_text(lower, field, "where", where));
    if (has[SUFFIX_ORDER]) {
        CN_TRY(suffix_id(lower, type->name, "_OrderBy", &order));
        CN_TRY(type_ref(lower, order, true, true, false, &order));
        CN_TRY(input_text(lower, field, "orderBy", order));
    }
    CN_TRY(input_text(lower, field, "first", number));
    return input_text(lower, field, "after", text);
}

static cn_status member_ids(struct gql_lower *lower, plan_ref members, uint64_t count, plan_ref *ids)
{
    struct plan_arena *arena = lower->names.arena;
    *ids = 0;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct gql_mtype member;
        struct gql_source name;
        uint64_t id = 0;
        CN_TRY(plan_list_get(arena, members, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &member, sizeof member));
        CN_TRY(gql_source_of(&lower->names, member.name, &name));
        CN_TRY(name_id(lower, &name, &id));
        CN_TRY(plan_list_append(arena, ids, id));
    }
    return CN_OK;
}

/* T_Where (and, or, not, a filter per field), T_OrderBy (a direction per scalar field), T_Input (a value per property,
 * a T_Link per relationship), T_Link (connect, disconnect) and T_ListFilter (some, none, every). */
static cn_status emit_generated(struct gql_lower *lower, const struct gql_mtype *type)
{
    struct plan_arena *arena = lower->names.arena;
    uint64_t ids[SUFFIX_COUNT] = {0}, where_list = 0, direction = 0;
    struct gql_source name;
    bool has[SUFFIX_COUNT];
    CN_TRY(generates(lower, type, has));
    CN_TRY(gql_source_of(&lower->names, type->name, &name));
    for (size_t i = 0; i < SUFFIX_COUNT; i++) {
        if (!has[i]) continue;
        struct gql_source generated = gql_source_join(&name, generated_suffixes[i], false);
        CN_TRY(name_id(lower, &generated, &ids[i]));
        CN_TRY(named_row(lower, "INPUT_OBJECT", &generated, ids[i]));
    }
    uint64_t where = ids[0], order = ids[SUFFIX_ORDER], input = ids[SUFFIX_INPUT], link = ids[3], list_filter = ids[4];
    CN_TRY(type_ref(lower, where, true, true, false, &where_list));
    CN_TRY(input_text(lower, where, "and", where_list));
    CN_TRY(input_text(lower, where, "or", where_list));
    CN_TRY(input_text(lower, where, "not", where));
    CN_TRY(input_text(lower, list_filter, "some", where));
    CN_TRY(input_text(lower, list_filter, "none", where));
    CN_TRY(input_text(lower, list_filter, "every", where));
    CN_TRY(input_text(lower, link, "connect", where));
    CN_TRY(input_text(lower, link, "disconnect", where));
    CN_TRY(name_id_text(lower, "SortDirection", &direction));
    for (uint64_t i = 0; i < type->field_count; i++) {
        plan_ref ref = 0;
        struct gql_mfield field;
        struct gql_source field_name;
        uint64_t named = 0, filter = 0, value = 0;
        CN_TRY(plan_list_get(arena, type->fields, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &field, sizeof field));
        CN_TRY(gql_source_of(&lower->names, field.name, &field_name));
        CN_TRY(field_named(lower, &field, &named, &filter));
        // The filter of a list of lists has no type: its items would need one for each depth.
        if (field.inner == 0) CN_TRY(input_row(lower, where, &field_name, filter, 0, nullptr, 0));
        if (field.scalar < GQL_SC_OBJECT) CN_TRY(input_row(lower, order, &field_name, direction, 0, nullptr, 0));
        if (field.map == GQL_MAP_ID || !has[SUFFIX_INPUT]) continue;
        if (field.scalar >= GQL_SC_OBJECT) {
            struct gql_mtype target;
            CN_TRY(plan_arena_read(arena, field.target, &target, sizeof target));
            CN_TRY(suffix_id(lower, target.name, "_Link", &value));
        } else {
            CN_TRY(field_ref(lower, named, &field, false, &value));
        }
        CN_TRY(input_row(lower, input, &field_name, value, field.description, nullptr, 0));
    }
    return CN_OK;
}

/* The values of an enum or custom scalar, and its filters. */
static cn_status emit_leaf(struct gql_lower *lower, const struct gql_mtype *type, const struct gql_source *name,
                           uint64_t id)
{
    static const char *const operators[] = {"eq", "ne", "lt", "lte", "gt", "gte"};
    struct plan_arena *arena = lower->names.arena;
    uint64_t filter = 0, list = 0, boolean = 0;
    struct gql_source filter_name = gql_source_join(name, "Filter", false);
    struct gql_source list_name = gql_source_join(name, "ListFilter", false);
    struct type_row row = {.kind = type->kind == GQL_ENUM_TYPE ? "ENUM" : "SCALAR",
                           .name = name,
                           .id = id,
                           .description = type->description,
                           .specified_by = type->specified_by};
    CN_TRY(type_row(lower, &row));
    CN_TRY(name_id(lower, &filter_name, &filter));
    CN_TRY(named_row(lower, "INPUT_OBJECT", &filter_name, filter));
    for (size_t i = 0; i < 6; i++) CN_TRY(input_text(lower, filter, operators[i], id));
    CN_TRY(type_ref(lower, id, true, true, false, &list));
    CN_TRY(input_text(lower, filter, "in", list));
    CN_TRY(type_text(lower, "Boolean", &boolean));
    CN_TRY(input_text(lower, filter, "isNull", boolean));
    CN_TRY(name_id(lower, &list_name, &filter));
    CN_TRY(named_row(lower, "INPUT_OBJECT", &list_name, filter));
    CN_TRY(type_ref(lower, id, true, false, false, &list));
    for (size_t i = 0; i < 2; i++) CN_TRY(input_text(lower, filter, operators[i], list));
    CN_TRY(input_text(lower, filter, "isNull", boolean));
    for (uint64_t i = 0; type->kind == GQL_ENUM_TYPE && i < type->member_count; i++) {
        plan_ref value = 0, description = 0, deprecation = 0;
        struct gql_source value_name;
        CN_TRY(plan_list_get(arena, type->members, i, &value));
        CN_TRY(plan_list_get(arena, type->value_descriptions, i, &description));
        CN_TRY(plan_list_get(arena, type->value_deprecations, i, &deprecation));
        CN_TRY(gql_source_of(&lower->names, value, &value_name));
        CN_TRY(enum_row(lower, id, &value_name, description, deprecation));
    }
    return CN_OK;
}

/* The root fields of a node type (its list and its by-id field) and its mutations. */
static cn_status emit_node_roots(struct gql_lower *lower, const struct gql_mtype *type, const struct gql_source *name,
                                 uint64_t id)
{
    static const char *const verbs[] = {"create", "update", "delete"};
    struct gql_source label;
    uint64_t list = 0, field = 0, id_type = 0, input = 0, where = 0;
    CN_TRY(gql_source_of(&lower->names, type->label, &label));
    struct gql_source root = gql_source_join(&label, "", true), by_id = gql_source_join(&label, "ById", true);
    CN_TRY(type_ref(lower, id, true, true, true, &list));
    CN_TRY(field_row(lower, lower->intro.query_id, &root, list, 0, 0, &field));
    CN_TRY(list_arguments(lower, field, type));
    CN_TRY(field_row(lower, lower->intro.query_id, &by_id, id, 0, 0, &field));
    CN_TRY(type_text(lower, "ID!", &id_type));
    CN_TRY(input_text(lower, field, "id", id_type));
    CN_TRY(suffix_id(lower, type->name, "_Input", &input));
    CN_TRY(suffix_id(lower, type->name, "_Where", &where));
    CN_TRY(type_ref(lower, input, false, false, true, &input));
    for (size_t i = 0; i < 3; i++) {
        struct gql_source mutation = gql_source_after(verbs[i], name);
        CN_TRY(type_ref(lower, id, true, true, true, &list));
        CN_TRY(field_row(lower, lower->intro.mutation_id, &mutation, list, 0, 0, &field));
        if (i != 0) CN_TRY(input_text(lower, field, "where", where));
        if (i != 2) CN_TRY(input_text(lower, field, i == 0 ? "input" : "set", input));
    }
    return CN_OK;
}

/* An input object type of the stored schema and its fields. */
static cn_status emit_input_type(struct gql_lower *lower, const struct gql_mtype *type, const struct type_row *row)
{
    struct plan_arena *arena = lower->names.arena;
    CN_TRY(type_row(lower, row));
    for (uint64_t i = 0; i < type->field_count; i++) {
        plan_ref ref = 0;
        struct gql_mfield field;
        struct gql_source field_name, type_name;
        uint64_t value = 0;
        CN_TRY(plan_list_get(arena, type->fields, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &field, sizeof field));
        CN_TRY(gql_source_of(&lower->names, field.name, &field_name));
        if (field.target != 0) {
            struct gql_mtype target;
            CN_TRY(plan_arena_read(arena, field.target, &target, sizeof target));
            CN_TRY(gql_source_of(&lower->names, target.name, &type_name));
        } else {
            type_name = gql_source_text(scalar_names[field.scalar - GQL_SC_INT]);
        }
        CN_TRY(name_id(lower, &type_name, &value));
        struct gql_source written;
        if (field.default_value != 0) CN_TRY(gql_source_of(&lower->names, field.default_value, &written));
        CN_TRY(field_ref(lower, value, &field, field.non_null, &value));
        CN_TRY(input_row(lower, row->id, &field_name, value, field.description,
                         field.default_value != 0 ? &written : nullptr, field.deprecation));
    }
    return CN_OK;
}

/* The row of a model type with its fields, the types generated for it and, for a node type, its root fields. */
static cn_status emit_type(struct gql_lower *lower, const struct gql_mtype *type)
{
    static const char *const kinds[] = {"SCALAR", "OBJECT", "INTERFACE", "UNION", "ENUM", "INPUT_OBJECT"};
    struct plan_arena *arena = lower->names.arena;
    struct gql_source name;
    uint64_t id = 0;
    CN_TRY(gql_source_of(&lower->names, type->name, &name));
    CN_TRY(name_id(lower, &name, &id));
    if (type->kind == GQL_ENUM_TYPE || type->kind == GQL_SCALAR_TYPE) return emit_leaf(lower, type, &name, id);
    struct type_row row = {.kind = kinds[type->kind - GQL_SCALAR_TYPE],
                           .name = &name,
                           .id = id,
                           .description = type->description,
                           .one_of = type->one_of != 0};
    if (type->kind == GQL_INPUT_TYPE) return emit_input_type(lower, type, &row);
    CN_TRY(member_ids(lower, type->interfaces, type->interface_count, &row.interfaces));
    row.interface_count = type->interface_count;
    if (type->kind != GQL_OBJECT_TYPE) {
        CN_TRY(member_ids(lower, type->members, type->member_count, &row.possible));
        row.possible_count = type->member_count;
    }
    CN_TRY(type_row(lower, &row));
    CN_TRY(emit_generated(lower, type));
    for (uint64_t i = 0; i < type->field_count; i++) {
        plan_ref ref = 0;
        struct gql_mfield field;
        struct gql_source field_name;
        uint64_t named = 0, filter = 0, value = 0, field_id = 0;
        CN_TRY(plan_list_get(arena, type->fields, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &field, sizeof field));
        CN_TRY(gql_source_of(&lower->names, field.name, &field_name));
        CN_TRY(field_named(lower, &field, &named, &filter));
        CN_TRY(field_ref(lower, named, &field, field.non_null, &value));
        CN_TRY(field_row(lower, id, &field_name, value, field.description, field.deprecation, &field_id));
        if (field.scalar >= GQL_SC_OBJECT && field.list) {
            struct gql_mtype target;
            CN_TRY(plan_arena_read(arena, field.target, &target, sizeof target));
            CN_TRY(list_arguments(lower, field_id, &target));
        }
    }
    if (!type->is_node) return CN_OK;
    uint64_t text = 0, cursor = 0;
    struct gql_source cursor_name = gql_source_text("_cursor");
    CN_TRY(type_text(lower, "String", &text));
    CN_TRY(field_row(lower, id, &cursor_name, text, 0, 0, &cursor));
    return emit_node_roots(lower, type, &name, id);
}

static cn_status model_type(struct gql_lower *lower, uint64_t index, struct gql_mtype *out)
{
    plan_ref ref = 0;
    CN_TRY(plan_list_get(lower->names.arena, lower->model.types, index, &ref));
    return plan_arena_read(lower->names.arena, ref, out, sizeof *out);
}

/* Names first, so that a row can link any type; then the rows, one type per step. */
cn_status gql_intro_step(struct gql_lower *lower)
{
    struct gql_intro *intro = &lower->intro;
    uint64_t types = lower->model.type_count, step = intro->step++;
    struct gql_mtype type;
    if (step == 0) {
        uint64_t id = 0;
        struct gql_source query = gql_source_text("Query");
        for (uint64_t i = 0; i < STATIC_COUNT; i++) {
            struct gql_source name = gql_source_text(static_types[i].name);
            CN_TRY(name_add(lower, &name, &id));
        }
        return name_add(lower, &query, &intro->query_id);
    }
    step--;
    if (step < types) {
        CN_TRY(model_type(lower, step, &type));
        return register_type(lower, &type);
    }
    step -= types;
    if (step < STATIC_COUNT) return emit_static(lower, &static_types[step]);
    step -= STATIC_COUNT;
    if (step == 0) {
        CN_TRY(emit_roots(lower));
        intro->built = types == 0;
        return CN_OK;
    }
    CN_TRY(model_type(lower, step - 1, &type));
    CN_TRY(emit_type(lower, &type));
    intro->built = step >= types;
    return CN_OK;
}

cn_status gql_intro_check(struct gql_names *names, const struct gql_model *model)
{
    struct plan_arena *arena = names->arena;
    struct gql_lower lower = {.names = *names, .model = *model};
    uint64_t count = 0;
    while (lower.intro.step <= model->type_count) CN_TRY(gql_intro_step(&lower));
    CN_TRY(plan_list_count(arena, lower.intro.names, &count));
    for (uint64_t i = 0; i < model->type_count; i++) {
        struct gql_mtype type;
        struct gql_source name;
        uint64_t named = 0;
        CN_TRY(model_type(&lower, i, &type));
        CN_TRY(gql_source_of(names, type.name, &name));
        for (uint64_t j = 0; j < count; j++) {
            plan_ref ref = 0;
            struct intro_entry entry;
            bool equal = false;
            CN_TRY(plan_list_get(arena, lower.intro.names, j, &ref));
            CN_TRY(plan_arena_read(arena, ref, &entry, sizeof entry));
            CN_TRY(gql_record_is(names, entry.name, &name, &equal));
            named += equal;
        }
        if (named != 1)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, 0,
                            "The type \"%s\" has the name of a type that every schema has or that is generated.", &name,
                            nullptr);
    }
    return CN_OK;
}

cn_status gql_intro_values(struct gql_lower *lower, uint8_t kind, plan_ref *out)
{
    struct plan_arena *arena = lower->names.arena;
    uint64_t count = 0;
    CN_TRY(plan_list_count(arena, lower->intro.rows[kind], &count));
    struct plan_values values = {
        .n_rows = (uint32_t)count, .n_cols = kind_widths[kind], .rows = lower->intro.rows[kind]};
    plan_ref params = 0;
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_new(arena, PLAN_OP_VALUES, out));
    CN_TRY(plan_arena_new(arena, &values, sizeof values, &params));
    CN_TRY(plan_node_pin(arena, *out, &node));
    node->params = params;
    plan_node_unpin(arena, *out);
    return CN_OK;
}
