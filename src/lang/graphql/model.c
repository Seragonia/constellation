/* The model of the stored schema: types, fields, interfaces, union members and mapping directives, read from a parsed
 * type system document. */
#include "gql_internal.h"

#include "fmt.h"

#include <string.h>

cn_status gql_model_type(struct gql_names *names, const struct gql_model *model, const struct gql_source *src,
                         plan_ref *out)
{
    *out = 0;
    for (uint64_t i = 0; i < model->type_count; i++) {
        plan_ref ref = 0;
        struct gql_mtype type;
        bool equal = false;
        CN_TRY(plan_list_get(names->arena, model->types, i, &ref));
        CN_TRY(plan_arena_read(names->arena, ref, &type, sizeof type));
        CN_TRY(gql_record_is(names, type.name, src, &equal));
        if (equal) {
            *out = ref;
            return CN_OK;
        }
    }
    return CN_OK;
}

static cn_status builtin_scalar(struct gql_names *names, const struct gql_source *src, uint8_t *scalar)
{
    static const char *const builtins[] = {"Int", "Float", "String", "Boolean", "ID"};
    *scalar = 0;
    for (uint8_t i = 0; i < 5 && *scalar == 0; i++) {
        struct gql_source text = gql_source_text(builtins[i]);
        bool equal = false;
        CN_TRY(gql_same(names, src, &text, &equal));
        if (equal) *scalar = GQL_SC_INT + i;
    }
    return CN_OK;
}

/* A schema error that names two name records in format. */
static cn_status schema_error(struct gql_names *names, uint64_t pos, const char *format, plan_ref first,
                              plan_ref second)
{
    struct gql_source lhs, rhs;
    CN_TRY(gql_source_of(names, first, &lhs));
    CN_TRY(gql_source_of(names, second, &rhs));
    return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, pos, format, &lhs, &rhs);
}

static cn_status string_value(struct gql_names *names, struct lang_scanner *scanner, const struct gql_node *value,
                              struct gql_source *out)
{
    if (value->kind != GQL_STRING)
        return gql_error(names->run, CN_ERR_SEMANTIC, CN_DIAG_TYPE, value->offset, "expected a string");
    return gql_source_string(scanner, value->name, out);
}

/* The directive named name among the children from first; *found is false when it is absent. */
static cn_status find_directive(struct gql_parser *sdl, plan_ref first, const char *name, struct gql_node *out,
                                bool *found)
{
    *found = false;
    for (plan_ref ref = first; ref != 0 && !*found; ref = out->next) {
        CN_TRY(gql_node_get(sdl->arena, ref, out));
        if (out->kind == GQL_DIRECTIVE) CN_TRY(gql_span_is(sdl->syntax->scanner, out->name, name, found));
    }
    return CN_OK;
}

/* The value of a directive's argument; *found is false when it is absent. */
static cn_status find_argument(struct gql_parser *sdl, const struct gql_node *directive, const char *name,
                               struct gql_node *value, bool *found)
{
    struct gql_node arg;
    *found = false;
    for (plan_ref ref = directive->first; ref != 0; ref = arg.next) {
        CN_TRY(gql_node_get(sdl->arena, ref, &arg));
        CN_TRY(gql_span_is(sdl->syntax->scanner, arg.name, name, found));
        if (*found) return gql_node_get(sdl->arena, arg.first, value);
    }
    return CN_OK;
}

/* @node directive of an object type definition or one of its extensions. Two are an error. */
static cn_status node_directive(struct gql_names *names, struct gql_parser *sdl, plan_ref doc_first,
                                const struct gql_node *def, struct gql_mtype *type, struct gql_node *out, bool *found)
{
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node ext, directive;
    CN_TRY(find_directive(sdl, def->first, "node", out, found));
    for (plan_ref ref = doc_first; ref != 0; ref = ext.next) {
        bool same = false, has = false;
        CN_TRY(gql_node_get(sdl->arena, ref, &ext));
        if (ext.kind != GQL_OBJECT_TYPE || (ext.flags & GQL_F_EXTENSION) == 0) continue;
        struct gql_source ext_name = gql_source_span(scanner, ext.name);
        CN_TRY(gql_record_is(names, type->name, &ext_name, &same));
        if (same) CN_TRY(find_directive(sdl, ext.first, "node", &directive, &has));
        if (!has) continue;
        if (*found)
            return schema_error(names, directive.offset, "Object type \"%s\" has @node twice.", type->name, type->name);
        *out = directive;
        *found = true;
    }
    return CN_OK;
}

/* @node(label): the label, the type name by default, whose first letter lower-cased names the root field. */
static cn_status read_node(struct gql_names *names, struct gql_parser *sdl, plan_ref doc_first,
                           const struct gql_node *def, struct gql_mtype *type)
{
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node directive, value;
    struct gql_source label;
    bool found = false, valid = false;
    CN_TRY(node_directive(names, sdl, doc_first, def, type, &directive, &found));
    if (!found) return schema_error(names, def->offset, "Object type \"%s\" needs @node.", type->name, type->name);
    CN_TRY(gql_source_of(names, type->name, &label));
    CN_TRY(find_argument(sdl, &directive, "label", &value, &found));
    if (found) CN_TRY(string_value(names, scanner, &value, &label));
    type->is_node = 1;
    CN_TRY(gql_name_from(names, &label, FMT_NAME_LABEL, &type->label));
    CN_TRY(gql_source_is_name(names, &label, true, &valid));
    if (!valid)
        return schema_error(names, def->offset, "The label \"%s\" does not give a GraphQL field name.", type->label,
                            type->label);
    return CN_OK;
}

/* The named type of a field definition, and whether it is a list. */
static cn_status field_type(struct gql_parser *sdl, const struct gql_node *def, struct gql_mfield *field,
                            struct gql_node *named)
{
    *named = (struct gql_node){0};
    for (plan_ref ref = def->first; ref != 0; ref = named->next) {
        CN_TRY(gql_node_get(sdl->arena, ref, named));
        if (named->kind == GQL_NAMED_TYPE || named->kind == GQL_LIST_TYPE) break;
    }
    field->non_null = (named->flags & GQL_F_NON_NULL) != 0;
    if (named->kind != GQL_LIST_TYPE) return CN_OK;
    field->list = 1;
    plan_ref item = named->first;
    CN_TRY(gql_node_get(sdl->arena, item, named));
    field->item_non_null = (named->flags & GQL_F_NON_NULL) != 0;
    if (named->kind == GQL_LIST_TYPE) field->inner = item;
    while (named->kind == GQL_LIST_TYPE) CN_TRY(gql_node_get(sdl->arena, named->first, named));
    return CN_OK;
}

cn_status gql_shape_fits(struct plan_arena *arena, plan_ref own, plan_ref wanted, bool *fits)
{
    struct gql_node lhs = {0}, rhs = {0};
    *fits = own == 0 && wanted == 0;
    while (own != 0 && wanted != 0) {
        CN_TRY(gql_node_get(arena, own, &lhs));
        CN_TRY(gql_node_get(arena, wanted, &rhs));
        if (lhs.kind != rhs.kind || (rhs.flags & GQL_F_NON_NULL & ~lhs.flags) != 0) return CN_OK;
        *fits = lhs.kind != GQL_LIST_TYPE;
        if (*fits) return CN_OK;
        own = lhs.first;
        wanted = rhs.first;
    }
    return CN_OK;
}

/* A relationship field's @relationship(type, direction). */
static cn_status read_relationship(struct gql_names *names, struct gql_parser *sdl, const struct gql_mtype *owner,
                                   const struct gql_node *def, struct gql_mfield *field)
{
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node directive, value;
    struct gql_source key;
    bool found = false;
    CN_TRY(find_directive(sdl, def->first, "relationship", &directive, &found));
    if (!found)
        return schema_error(names, def->offset, "Field \"%s.%s\" returns an object type and needs @relationship.",
                            owner->name, field->name);
    CN_TRY(find_argument(sdl, &directive, "type", &value, &found));
    if (!found)
        return schema_error(names, directive.offset, "@relationship on \"%s.%s\" needs a type.", owner->name,
                            field->name);
    CN_TRY(string_value(names, scanner, &value, &key));
    CN_TRY(find_argument(sdl, &directive, "direction", &value, &found));
    bool out_dir = false, in_dir = false;
    if (found && value.kind == GQL_ENUM) {
        CN_TRY(gql_span_is(scanner, value.name, "OUT", &out_dir));
        CN_TRY(gql_span_is(scanner, value.name, "IN", &in_dir));
    }
    if (found && !out_dir && !in_dir)
        return gql_error(names->run, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, value.offset,
                         "the direction of @relationship is OUT or IN");
    field->direction = in_dir ? PLAN_DIR_IN : PLAN_DIR_OUT;
    field->map = GQL_MAP_RELATIONSHIP;
    return gql_name_from(names, &key, FMT_NAME_RTYPE, &field->key);
}

/* A field definition's type and mapping. */
static cn_status read_field(struct gql_names *names, struct gql_parser *sdl, const struct gql_model *model,
                            const struct gql_mtype *owner, const struct gql_node *def, struct gql_mfield *field)
{
    struct plan_arena *arena = sdl->arena;
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node named, directive, value;
    *field = (struct gql_mfield){.direction = PLAN_DIR_OUT};
    CN_TRY(gql_name_span(names, scanner, def->name, 0, &field->name));
    CN_TRY(field_type(sdl, def, field, &named));
    struct gql_source type_name = gql_source_span(scanner, named.name);
    CN_TRY(builtin_scalar(names, &type_name, &field->scalar));
    if (field->scalar == 0) {
        plan_ref target = 0;
        struct gql_mtype type;
        CN_TRY(gql_model_type(names, model, &type_name, &target));
        if (target == 0)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, named.offset, "Unknown type \"%s\".", &type_name,
                            nullptr);
        CN_TRY(plan_arena_read(arena, target, &type, sizeof type));
        switch (type.kind) {
        case GQL_ENUM_TYPE: field->scalar = GQL_SC_ENUM; break;
        case GQL_SCALAR_TYPE: field->scalar = GQL_SC_CUSTOM; break;
        case GQL_OBJECT_TYPE: field->scalar = GQL_SC_OBJECT; break;
        case GQL_INTERFACE_TYPE:
        case GQL_UNION_TYPE: field->scalar = GQL_SC_ABSTRACT; break;
        default:
            return schema_error(names, named.offset, "The type of \"%s.%s\" must be an output type.", owner->name,
                                field->name);
        }
        field->target = target;
    }
    if (field->scalar >= GQL_SC_OBJECT && field->inner != 0)
        return schema_error(names, named.offset,
                            "Field \"%s.%s\" is a list of lists of objects; a relationship is "
                            "one list.",
                            owner->name, field->name);
    if (field->scalar >= GQL_SC_OBJECT) return read_relationship(names, sdl, owner, def, field);
    bool found = false;
    CN_TRY(find_directive(sdl, def->first, "id", &directive, &found));
    if (found) {
        if (field->scalar != GQL_SC_ID || field->list)
            return schema_error(names, directive.offset, "@id needs a field of type ID: \"%s.%s\".", owner->name,
                                field->name);
        field->map = GQL_MAP_ID;
        return CN_OK;
    }
    struct gql_source key;
    CN_TRY(gql_source_of(names, field->name, &key));
    CN_TRY(find_directive(sdl, def->first, "property", &directive, &found));
    if (found) {
        CN_TRY(find_argument(sdl, &directive, "name", &value, &found));
        if (found) CN_TRY(string_value(names, scanner, &value, &key));
    }
    field->map = GQL_MAP_PROPERTY;
    return gql_name_from(names, &key, FMT_NAME_PROPERTY, &field->key);
}

/* The description of a definition as a name record, or 0 when it has none. */
static cn_status describe(struct gql_names *names, struct lang_scanner *scanner, const struct gql_node *def,
                          plan_ref *out)
{
    struct gql_source text;
    *out = 0;
    if ((def->flags & GQL_F_DESCRIBED) == 0) return CN_OK;
    CN_TRY(gql_source_string(scanner, def->aux, &text));
    return gql_name_from(names, &text, 0, out);
}

/* The reason of a definition's @deprecated as a name record, which is "No longer supported" when it gives none; 0 when
 * the definition is not deprecated. */
static cn_status deprecation(struct gql_names *names, struct gql_parser *sdl, const struct gql_node *def, plan_ref *out)
{
    struct gql_node directive, value;
    struct gql_source reason = gql_source_text("No longer supported");
    bool found = false;
    *out = 0;
    CN_TRY(find_directive(sdl, def->first, "deprecated", &directive, &found));
    if (!found) return CN_OK;
    CN_TRY(find_argument(sdl, &directive, "reason", &value, &found));
    if (found) CN_TRY(string_value(names, sdl->syntax->scanner, &value, &reason));
    return gql_name_from(names, &reason, 0, out);
}

/* An input field's default value as written: from its first byte through its last token and the brackets that close
 * after it, reading past white space, commas and comments. */
static cn_status default_text(struct gql_names *names, struct gql_parser *sdl, const struct gql_node *value,
                              plan_ref *out)
{
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node last = *value;
    uint64_t closers = 0, end = 0;
    for (;;) {
        if (last.kind == GQL_LIST || last.kind == GQL_OBJECT) closers++;
        if (last.last == 0) break;
        CN_TRY(gql_node_get(sdl->arena, last.last, &last));
    }
    end = last.kind == GQL_LIST || last.kind == GQL_OBJECT ? last.offset + 1 : last.name.offset + last.name.len;
    bool comment = false;
    while (closers > 0) {
        uint8_t byte = 0;
        uint64_t len = 0;
        CN_TRY(gql_span_text(scanner, (struct gql_span){end++, 1}, &byte, 1, &len));
        if (comment) {
            comment = byte != 10 && byte != 13; /* a comment ends at a line break */
        } else if (byte == '#') {
            comment = true;
        } else if (byte == ']' || byte == '}') {
            closers--;
        }
    }
    struct gql_source text = gql_source_span(scanner, (struct gql_span){value->offset, end - value->offset});
    return gql_name_from(names, &text, 0, out);
}

/* A field of an input object type: its name, type, which must be an input type, and default value. */
static cn_status read_input_field(struct gql_names *names, struct gql_parser *sdl, const struct gql_model *model,
                                  const struct gql_mtype *owner, const struct gql_node *def, struct gql_mfield *field)
{
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node named;
    struct gql_node child;
    *field = (struct gql_mfield){0};
    CN_TRY(gql_name_span(names, scanner, def->name, 0, &field->name));
    for (plan_ref ref = def->first; ref != 0 && field->default_value == 0; ref = child.next) {
        CN_TRY(gql_node_get(sdl->arena, ref, &child));
        if (child.kind >= GQL_INT && child.kind <= GQL_OBJECT)
            CN_TRY(default_text(names, sdl, &child, &field->default_value));
    }
    CN_TRY(field_type(sdl, def, field, &named));
    struct gql_source type_name = gql_source_span(scanner, named.name);
    CN_TRY(builtin_scalar(names, &type_name, &field->scalar));
    if (field->scalar != 0) return CN_OK;
    struct gql_mtype type = {0};
    CN_TRY(gql_model_type(names, model, &type_name, &field->target));
    if (field->target == 0)
        return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, named.offset, "Unknown type \"%s\".", &type_name,
                        nullptr);
    CN_TRY(plan_arena_read(sdl->arena, field->target, &type, sizeof type));
    field->scalar = type.kind == GQL_ENUM_TYPE     ? GQL_SC_ENUM
                    : type.kind == GQL_SCALAR_TYPE ? GQL_SC_CUSTOM
                    : type.kind == GQL_INPUT_TYPE  ? GQL_SC_OBJECT
                                                   : 0;
    if (field->scalar == 0)
        return schema_error(names, named.offset, "The type of \"%s.%s\" must be an input type.", owner->name,
                            field->name);
    return CN_OK;
}

/* The model type that a type system reference names, checked against the kind that it must have. */
static cn_status named_member(struct gql_names *names, struct lang_scanner *scanner, const struct gql_model *model,
                              const struct gql_node *named, uint8_t kind, const char *format, plan_ref *out)
{
    struct gql_source name = gql_source_span(scanner, named->name);
    struct gql_mtype type = {0};
    CN_TRY(gql_model_type(names, model, &name, out));
    if (*out != 0) CN_TRY(plan_arena_read(names->arena, *out, &type, sizeof type));
    if (type.kind != kind)
        return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, named->offset, format, &name, nullptr);
    return CN_OK;
}

static cn_status list_add(struct plan_arena *arena, plan_ref *list, uint64_t *count, plan_ref item)
{
    CN_TRY(plan_list_append(arena, list, item));
    (*count)++;
    return CN_OK;
}

/* The fields, interfaces, members or values of one definition. */
static cn_status read_definition(struct gql_names *names, struct gql_parser *sdl, const struct gql_model *model,
                                 const struct gql_node *def, struct gql_mtype *type)
{
    struct plan_arena *arena = sdl->arena;
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node child;
    for (plan_ref ref = def->first; ref != 0; ref = child.next) {
        CN_TRY(gql_node_get(arena, ref, &child));
        plan_ref added = 0;
        if (child.kind == GQL_FIELD_DEFINITION || (child.kind == GQL_INPUT_VALUE && def->kind == GQL_INPUT_TYPE)) {
            struct gql_mfield field;
            if (child.kind == GQL_FIELD_DEFINITION)
                CN_TRY(read_field(names, sdl, model, type, &child, &field));
            else
                CN_TRY(read_input_field(names, sdl, model, type, &child, &field));
            CN_TRY(describe(names, scanner, &child, &field.description));
            CN_TRY(deprecation(names, sdl, &child, &field.deprecation));
            CN_TRY(plan_arena_new(arena, &field, sizeof field, &added));
            CN_TRY(list_add(arena, &type->fields, &type->field_count, added));
        } else if (child.kind == GQL_NAMED_TYPE && def->kind == GQL_UNION_TYPE) {
            CN_TRY(named_member(names, scanner, model, &child, GQL_OBJECT_TYPE,
                                "Union member \"%s\" must be an object type.", &added));
            CN_TRY(list_add(arena, &type->members, &type->member_count, added));
        } else if (child.kind == GQL_NAMED_TYPE) {
            CN_TRY(named_member(names, scanner, model, &child, GQL_INTERFACE_TYPE,
                                "Type \"%s\" can only implement an interface.", &added));
            CN_TRY(list_add(arena, &type->interfaces, &type->interface_count, added));
        } else if (child.kind == GQL_ENUM_VALUE) {
            plan_ref description = 0;
            CN_TRY(gql_name_span(names, scanner, child.name, 0, &added));
            CN_TRY(list_add(arena, &type->members, &type->member_count, added));
            CN_TRY(describe(names, scanner, &child, &description));
            CN_TRY(plan_list_append(arena, &type->value_descriptions, description));
            CN_TRY(deprecation(names, sdl, &child, &description));
            CN_TRY(plan_list_append(arena, &type->value_deprecations, description));
        }
    }
    struct gql_node directive, url;
    struct gql_source text;
    bool found = false;
    if (def->kind == GQL_INPUT_TYPE) {
        CN_TRY(find_directive(sdl, def->first, "oneOf", &directive, &found));
        if (found) type->one_of = 1;
    }
    if (def->kind != GQL_SCALAR_TYPE) return CN_OK;
    CN_TRY(find_directive(sdl, def->first, "specifiedBy", &directive, &found));
    if (found) CN_TRY(find_argument(sdl, &directive, "url", &url, &found));
    if (!found) return CN_OK;
    CN_TRY(string_value(names, scanner, &url, &text));
    return gql_name_from(names, &text, 0, &type->specified_by);
}

/* An implementing type must define every field of the interface with the same type and the same mapping, so a field
 * read on the interface reads the same property or relationship on each of its types. */
static cn_status check_implements(struct gql_names *names, plan_ref object_ref, const struct gql_mtype *object,
                                  plan_ref interface_ref)
{
    struct plan_arena *arena = names->arena;
    struct gql_mtype interface;
    CN_TRY(plan_arena_read(arena, interface_ref, &interface, sizeof interface));
    for (uint64_t i = 0; i < interface.field_count; i++) {
        plan_ref ref = 0;
        struct gql_mfield wanted, own = {0};
        bool same = false;
        CN_TRY(plan_list_get(arena, interface.fields, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &wanted, sizeof wanted));
        for (uint64_t j = 0; j < object->field_count && !same; j++) {
            CN_TRY(plan_list_get(arena, object->fields, j, &ref));
            CN_TRY(plan_arena_read(arena, ref, &own, sizeof own));
            CN_TRY(gql_names_equal(names, own.name, wanted.name, &same));
        }
        bool keys = same && own.key == 0 && wanted.key == 0, shape = false;
        if (same && own.key != 0 && wanted.key != 0) CN_TRY(gql_names_equal(names, own.key, wanted.key, &keys));
        CN_TRY(gql_shape_fits(arena, own.inner, wanted.inner, &shape));
        if (!keys || !shape || own.scalar != wanted.scalar || own.list != wanted.list || own.target != wanted.target ||
            own.map != wanted.map || own.direction != wanted.direction || own.non_null < wanted.non_null ||
            own.item_non_null < wanted.item_non_null)
            return schema_error(names, 0,
                                "Type \"%s\" must define the field \"%s\" of its interface with the same type and "
                                "mapping.",
                                object->name, wanted.name);
    }
    if (object->kind != GQL_OBJECT_TYPE) return CN_OK; // the members are node types: those of the interface join both
    struct gql_mtype updated = interface;
    CN_TRY(list_add(arena, &updated.members, &updated.member_count, object_ref));
    return plan_arena_write(arena, interface_ref, &updated, sizeof updated);
}

/* Refuses two node types whose labels give the same root field: their list fields are equal, or one plus "ById" is
 * equal to the other. */
static cn_status check_roots(struct gql_names *names, const struct gql_model *model)
{
    struct plan_arena *arena = names->arena;
    struct gql_mtype first, second;
    for (uint64_t i = 0; i < model->type_count; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, model->types, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &first, sizeof first));
        for (uint64_t j = i + 1; first.is_node && j < model->type_count; j++) {
            CN_TRY(plan_list_get(arena, model->types, j, &ref));
            CN_TRY(plan_arena_read(arena, ref, &second, sizeof second));
            if (!second.is_node) continue;
            struct gql_source lhs, rhs;
            bool clash = false, longer = false, shorter = false;
            CN_TRY(gql_source_of(names, first.label, &lhs));
            CN_TRY(gql_source_of(names, second.label, &rhs));
            CN_TRY(gql_names_match(names, &lhs, true, &rhs, true, nullptr, &clash));
            CN_TRY(gql_names_match(names, &lhs, true, &rhs, true, "ById", &longer));
            CN_TRY(gql_names_match(names, &rhs, true, &lhs, true, "ById", &shorter));
            if (clash || longer || shorter)
                return schema_error(names, 0, "The types \"%s\" and \"%s\" give the same root field name.", first.name,
                                    second.name);
        }
    }
    return CN_OK;
}

cn_status gql_model_build(struct gql_names *names, struct gql_parser *sdl, struct gql_model *out)
{
    struct plan_arena *arena = sdl->arena;
    struct lang_scanner *scanner = sdl->syntax->scanner;
    struct gql_node doc, def;
    *out = (struct gql_model){0};
    CN_TRY(gql_node_get(arena, sdl->doc, &doc));
    for (plan_ref ref = doc.first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.flags & GQL_F_EXTENSION) continue;
        if (def.kind == GQL_SCHEMA) CN_TRY(describe(names, scanner, &def, &out->description));
        if (def.kind < GQL_SCALAR_TYPE || def.kind > GQL_INPUT_TYPE) continue;
        struct gql_mtype type = {.kind = def.kind};
        struct gql_source name = gql_source_span(scanner, def.name);
        plan_ref existing = 0, added = 0;
        uint8_t builtin = 0;
        CN_TRY(gql_model_type(names, out, &name, &existing));
        CN_TRY(builtin_scalar(names, &name, &builtin));
        if (existing != 0 || builtin != 0)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, def.offset,
                            "There can be only one type named \"%s\".", &name, nullptr);
        CN_TRY(gql_name_from(names, &name, 0, &type.name));
        CN_TRY(describe(names, scanner, &def, &type.description));
        if (def.kind == GQL_OBJECT_TYPE) CN_TRY(read_node(names, sdl, doc.first, &def, &type));
        CN_TRY(plan_arena_new(arena, &type, sizeof type, &added));
        CN_TRY(list_add(arena, &out->types, &out->type_count, added));
    }
    // Fields are read once every type is known, so a field may name a type defined after it. An extension adds its
    // fields, interfaces, members or values to the type of its name and kind, wherever that type is defined.
    uint64_t index = 0;
    for (plan_ref ref = doc.first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.kind < GQL_SCALAR_TYPE || def.kind > GQL_INPUT_TYPE) continue;
        plan_ref type_ref = 0;
        struct gql_mtype type = {0};
        if (def.flags & GQL_F_EXTENSION) {
            struct gql_source name = gql_source_span(scanner, def.name);
            CN_TRY(gql_model_type(names, out, &name, &type_ref));
            if (type_ref != 0) CN_TRY(plan_arena_read(arena, type_ref, &type, sizeof type));
            if (type_ref == 0 || type.kind != def.kind)
                return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, def.offset,
                                "Cannot extend \"%s\": no type of that name and kind is defined.", &name, nullptr);
        } else {
            CN_TRY(plan_list_get(arena, out->types, index++, &type_ref));
            CN_TRY(plan_arena_read(arena, type_ref, &type, sizeof type));
        }
        CN_TRY(read_definition(names, sdl, out, &def, &type));
        CN_TRY(plan_arena_write(arena, type_ref, &type, sizeof type));
    }
    // Interfaces come once every field is read: each lists the node types that implement it.
    for (uint64_t i = 0; i < out->type_count; i++) {
        plan_ref type_ref = 0, interface = 0;
        struct gql_mtype type;
        CN_TRY(plan_list_get(arena, out->types, i, &type_ref));
        CN_TRY(plan_arena_read(arena, type_ref, &type, sizeof type));
        for (uint64_t j = 0; j < type.interface_count; j++) {
            CN_TRY(plan_list_get(arena, type.interfaces, j, &interface));
            CN_TRY(check_implements(names, type_ref, &type, interface));
        }
    }
    return check_roots(names, out);
}

/* Whether src starts with two underscores, which only the names of introspection do. */
static cn_status is_reserved(struct gql_names *names, const struct gql_source *src, bool *reserved)
{
    uint8_t head[2] = {0};
    uint32_t n = 0;
    CN_TRY(gql_source_read(names, src, 0, head, sizeof head, &n));
    *reserved = n == 2 && head[0] == '_' && head[1] == '_';
    return CN_OK;
}

/* The fields of a type have names of their own. In an object or interface type none is a name that its filter or a list
 * item has already. */
static cn_status check_fields(struct gql_names *names, const struct gql_mtype *type)
{
    static const char *const taken[] = {"and", "or", "not", "_cursor"};
    struct plan_arena *arena = names->arena;
    for (uint64_t i = 0; i < type->field_count; i++) {
        struct gql_mfield field, other;
        struct gql_source name;
        plan_ref ref = 0;
        bool bad = false;
        CN_TRY(plan_list_get(arena, type->fields, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &field, sizeof field));
        CN_TRY(gql_source_of(names, field.name, &name));
        CN_TRY(is_reserved(names, &name, &bad));
        for (size_t k = 0; k < sizeof taken / sizeof taken[0] && !bad && type->kind != GQL_INPUT_TYPE; k++) {
            const struct gql_source text = gql_source_text(taken[k]);
            CN_TRY(gql_same(names, &name, &text, &bad));
        }
        if (bad) return schema_error(names, 0, "The name of the field \"%s.%s\" is reserved.", type->name, field.name);
        for (uint64_t j = 0; j < i && !bad; j++) {
            CN_TRY(plan_list_get(arena, type->fields, j, &ref));
            CN_TRY(plan_arena_read(arena, ref, &other, sizeof other));
            CN_TRY(gql_names_equal(names, field.name, other.name, &bad));
        }
        if (bad) return schema_error(names, 0, "There can be only one field \"%s.%s\".", type->name, field.name);
    }
    return CN_OK;
}

/* The items of a list are different: enum values by their name records, types by their record. */
static cn_status check_once(struct gql_names *names, const struct gql_mtype *type, plan_ref list, uint64_t count,
                            bool values, const char *format)
{
    for (uint64_t i = 0; i < count; i++) {
        plan_ref item = 0, other = 0;
        bool same = false;
        CN_TRY(plan_list_get(names->arena, list, i, &item));
        for (uint64_t j = 0; j < i && !same; j++) {
            CN_TRY(plan_list_get(names->arena, list, j, &other));
            same = item == other;
            if (values) CN_TRY(gql_names_equal(names, item, other, &same));
        }
        if (same) return schema_error(names, 0, format, type->name, type->name);
    }
    return CN_OK;
}

/* A type that implements an interface implements the interfaces of that one too, and no interface itself. */
static cn_status check_interfaces(struct gql_names *names, const struct gql_mtype *type)
{
    struct plan_arena *arena = names->arena;
    for (uint64_t i = 0; i < type->interface_count; i++) {
        plan_ref ref = 0;
        struct gql_mtype interface;
        CN_TRY(plan_list_get(arena, type->interfaces, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &interface, sizeof interface));
        if (interface.name == type->name)
            return schema_error(names, 0, "Interface \"%s\" implements itself.", type->name, type->name);
        for (uint64_t j = 0; j < interface.interface_count; j++) {
            plan_ref wanted = 0, own = 0;
            struct gql_mtype missing;
            CN_TRY(plan_list_get(arena, interface.interfaces, j, &wanted));
            for (uint64_t k = 0; k < type->interface_count && own != wanted; k++)
                CN_TRY(plan_list_get(arena, type->interfaces, k, &own));
            if (own == wanted) continue;
            CN_TRY(plan_arena_read(arena, wanted, &missing, sizeof missing));
            return schema_error(names, 0, "Type \"%s\" must implement \"%s\", which its interface implements.",
                                type->name, missing.name);
        }
    }
    return CN_OK;
}

/* A directive is one of the specification or of the mapping, with the arguments it has, or one the schema defines. */
static cn_status check_directive(struct gql_names *names, struct gql_parser *sdl, const struct gql_node *directive)
{
    static const struct {
        const char *name, *arguments[2];
    } known[] = {{"node", {"label"}},     {"relationship", {"type", "direction"}},
                 {"property", {"name"}},  {"id", {nullptr}},
                 {"oneOf", {nullptr}},    {"deprecated", {"reason"}},
                 {"specifiedBy", {"url"}}};
    struct lang_scanner *scanner = sdl->syntax->scanner;
    const struct gql_source name = gql_source_span(scanner, directive->name);
    struct gql_node node;
    bool found = false;
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) {
        CN_TRY(gql_span_is(scanner, directive->name, known[i].name, &found));
        for (plan_ref ref = found ? directive->first : 0; ref != 0; ref = node.next) {
            bool has = false;
            CN_TRY(gql_node_get(sdl->arena, ref, &node));
            for (size_t k = 0; k < 2 && known[i].arguments[k] != nullptr && !has; k++)
                CN_TRY(gql_span_is(scanner, node.name, known[i].arguments[k], &has));
            const struct gql_source argument = gql_source_span(scanner, node.name);
            if (!has)
                return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, node.offset,
                                "Unknown argument \"%s\" on directive \"@%s\".", &argument, &name);
        }
        if (found) return CN_OK;
    }
    CN_TRY(gql_node_get(sdl->arena, sdl->doc, &node));
    for (plan_ref ref = node.first; ref != 0; ref = node.next) {
        CN_TRY(gql_node_get(sdl->arena, ref, &node));
        if (node.kind != GQL_DIRECTIVE_DEFINITION) continue;
        const struct gql_source own = gql_source_span(scanner, node.name);
        CN_TRY(gql_same(names, &own, &name, &found));
        if (found) return CN_OK;
    }
    return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, directive->offset, "Unknown directive \"@%s\".",
                    &name, nullptr);
}

cn_status gql_model_check(struct gql_names *names, struct gql_parser *sdl, const struct gql_model *model)
{
    struct plan_arena *arena = names->arena;
    struct gql_node node;
    for (uint64_t i = 0; i < model->type_count; i++) {
        plan_ref ref = 0;
        struct gql_mtype type;
        struct gql_source name;
        bool reserved = false;
        CN_TRY(plan_list_get(arena, model->types, i, &ref));
        CN_TRY(plan_arena_read(arena, ref, &type, sizeof type));
        CN_TRY(gql_source_of(names, type.name, &name));
        CN_TRY(is_reserved(names, &name, &reserved));
        if (reserved) return schema_error(names, 0, "The name of the type \"%s\" is reserved.", type.name, type.name);
        CN_TRY(check_fields(names, &type));
        CN_TRY(check_interfaces(names, &type));
        CN_TRY(check_once(names, &type, type.interfaces, type.interface_count, false,
                          "Type \"%s\" implements an interface twice."));
        if (type.kind == GQL_ENUM_TYPE)
            CN_TRY(check_once(names, &type, type.members, type.member_count, true, "Enum \"%s\" has a value twice."));
        if (type.kind == GQL_UNION_TYPE)
            CN_TRY(
                check_once(names, &type, type.members, type.member_count, false, "Union \"%s\" has a member twice."));
    }
    CN_TRY(gql_intro_check(names, model));
    for (plan_ref ref = sdl->doc; ref != 0; ref = node.next) {
        CN_TRY(gql_node_get(arena, ref, &node));
        if (node.kind == GQL_DIRECTIVE) {
            CN_TRY(check_directive(names, sdl, &node));
        } else if (node.first != 0) {
            node.next = node.first;
            continue;
        }
        while (node.next == 0 && node.parent != 0) CN_TRY(gql_node_get(arena, node.parent, &node));
    }
    return CN_OK;
}
