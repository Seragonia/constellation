/* The schema model, and the lowering of queries into ConstructTree plans. */
#include "graphql_test.h"
#include "os.h"
#include "val_lit.h"

static const char sdl_text[] =
    "type Person @node(label: \"Person\") { name: String age: Int @property(name: \"years\") "
    "knows: [Person] @relationship(type: \"KNOWS\") boss: Person @relationship(type: \"REPORTS_TO\", direction: IN) "
    "id: ID! @id } type Movie @node { title: String }";

static cn_status model_of(struct plan_test *test, const char *text, struct gql_model *model)
{
    static struct gql_test gql;
    cn_status status = gql_test_parse(&gql, test, text);
    struct gql_names names = {.arena = &test->arena, .run = &test->base.ctx};
    if (status == CN_OK) status = gql_model_build(&names, &gql.parser, model);
    if (status == CN_OK) status = gql_model_check(&names, &gql.parser, model);
    gql_test_end(&gql);
    return status;
}

struct explain_text {
    char *out;
    size_t used, cap;
};

static cn_status explain_row(void *ctx, const struct plan_explain_row *row)
{
    struct explain_text *text = ctx;
    int n = snprintf(text->out + text->used, text->cap - text->used, "%s%u%.*s", text->used > 0 ? " " : "", row->depth,
                     (int)row->op_name.len, (const char *)row->op_name.ptr);
    if (n > 0) text->used += (size_t)n;
    return CN_OK;
}

/* The response fields as text: the key, list and non-null marks, @ and the column read, and the children in
 * parentheses. Uses an explicit stack instead of recursion. */
static bool tree_text(struct plan_arena *arena, plan_ref fields, char *out, size_t cap)
{
    struct level {
        plan_ref list;
        uint64_t next;
    } stack[16];
    uint32_t depth = 0;
    size_t used = 0;
    out[0] = 0;
    stack[0] = (struct level){fields, 0};
    for (;;) {
        uint64_t count = 0;
        if (plan_list_count(arena, stack[depth].list, &count) != CN_OK || used + 160 > cap) return false;
        if (stack[depth].next == count) {
            if (depth == 0) return true;
            depth--;
            used += (size_t)snprintf(out + used, cap - used, ")");
            continue;
        }
        plan_ref ref = 0;
        struct plan_tree_field field;
        struct plan_name name;
        struct plan_expr value;
        char key[64] = {0};
        if (plan_list_get(arena, stack[depth].list, stack[depth].next++, &ref) != CN_OK ||
            plan_arena_read(arena, ref, &field, sizeof field) != CN_OK ||
            plan_arena_read(arena, field.name, &name, sizeof name) != CN_OK ||
            plan_arena_read(arena, name.bytes, key, (uint32_t)(name.len < 63 ? name.len : 63)) != CN_OK ||
            plan_arena_read(arena, field.value, &value, sizeof value) != CN_OK)
            return false;
        if (value.kind == PLAN_EXPR_CASE && (field.flags & 4)) {
            // List only some types of type: column that reads it when kind has it.
            plan_ref then = 0;
            if (plan_list_get(arena, value.children, 1, &then) != CN_OK ||
                plan_arena_read(arena, then, &value, sizeof value) != CN_OK)
                return false;
        }
        if (value.kind == PLAN_EXPR_PROP) {
            plan_ref column = 0;
            if (plan_list_get(arena, value.children, 0, &column) != CN_OK ||
                plan_arena_read(arena, column, &value, sizeof value) != CN_OK)
                return false;
        }
        bool first = stack[depth].next == 1;
        used +=
            (size_t)snprintf(out + used, cap - used, "%s%s%s%s%s%s%s", first ? "" : " ", key,
                             (field.flags & 1) ? "*" : "", (field.flags & 2) ? "!" : "", (field.flags & 4) ? "^" : "",
                             field.condition != 0 ? "?" : "", (field.flags & 16) ? "~" : "");
        if (value.kind == PLAN_EXPR_COLUMN)
            used += (size_t)snprintf(out + used, cap - used, "@%llu", (unsigned long long)value.arg);
        if (field.children != 0 && depth + 1 < 16) {
            used += (size_t)snprintf(out + used, cap - used, "(");
            stack[++depth] = (struct level){field.children, 0};
        }
    }
}

/* The bound graph of the statement in the lowering tests. It is not the default instance, so a record that misses it
 * shows. */
enum : uint64_t { TEST_GRAPH = 7 };

/* The last lowering, whose introspection tables a test reads. */
static struct gql_lower lower;
static plan_ref tree_root; /* the ConstructTree under the Result root */

/* The values of the variables as literals, by parameter index. Null past the last. */
static const char *const *values;

/* A large value given for the first variable instead of values, when its tag is not 0. */
static val_ref large_value;

static cn_status value_of(void *, uint32_t index, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (large_value.tag != 0 && index == 0) *out = large_value;
    if (values == nullptr || large_value.tag != 0) return CN_OK;
    for (uint32_t i = 0; i <= index; i++)
        if (values[i] == nullptr) return CN_OK;
    *out = lit(values[index]);
    return CN_OK;
}

/* Set for a lowering without values, as at a prepare. Otherwise the lowering has values. */
static bool prepared;

/* Which parameters the execute binds, when the test says so. */
static const struct lang_param_types *bound_params;

/* Lowers text over the model. On success, writes the plan shape and the response tree. */
static cn_status lower_text(struct plan_test *test, const struct gql_model *model, const char *text, char *shape,
                            char *tree, size_t cap)
{
    static struct gql_test gql;
    static struct binder binder;
    binder = (struct binder){.arena = &test->arena, .ctx = &test->base.ctx};
    cn_status status = gql_test_parse(&gql, test, text);
    plan_ref operation = 0;
    uint8_t kind = 0;
    bool done = false;
    if (status == CN_OK) status = gql_doc_classify(&gql.parser, &kind);
    struct gql_names names = {.arena = &test->arena, .run = &test->base.ctx};
    const struct base_src unnamed = {0};
    if (status == CN_OK) status = gql_operation_select(&names, &gql.parser, &unnamed, &operation);
    if (status == CN_OK) status = gql_lower_open(&lower, &names, &gql.parser, &binder, model, operation, TEST_GRAPH);
    if (!prepared) lower.param = value_of;
    lower.params = bound_params;
    while (status == CN_OK && !done) {
        status = gql_lower_turn(&lower, 7, &done);
        plan_arena_unpin_all(&test->arena);
        if (status == LANG_YIELD) status = CN_OK;
    }
    if (status == CN_OK && lower.deferred) status = CN_PENDING;
    if (status == CN_OK) {
        // The root is a Result whose one column is the ConstructTree below it. The shapes start at the tree.
        struct explain_text explain = {shape, 0, cap};
        struct plan_node node;
        shape[0] = 0;
        status = plan_arena_read(&test->arena, lower.root, &node, sizeof node);
        if (status == CN_OK && (node.op != PLAN_OP_RESULT || node.child_count != 1)) status = CN_ERR_INTERNAL;
        if (status == CN_OK) status = plan_list_get(&test->arena, node.children, 0, &tree_root);
        if (status == CN_OK) status = plan_place_eager(&test->arena, lower.root);
        if (status == CN_OK) status = plan_explain(&test->arena, tree_root, 0, explain_row, &explain);
        if (status == CN_OK) status = plan_arena_read(&test->arena, tree_root, &node, sizeof node);
        struct plan_construct_tree params;
        if (status == CN_OK) status = plan_arena_read(&test->arena, node.params, &params, sizeof params);
        if (status == CN_OK && !tree_text(&test->arena, params.fields, tree, cap)) status = CN_ERR_INTERNAL;
    }
    gql_test_end(&gql);
    return status;
}

struct lower_case {
    const char *text;
    const char *shape;
    const char *tree;
};

static const struct lower_case lower_cases[] = {
    {"{ person { name knows { name } } }", "0ConstructTree 1Apply 2Values 2Apply 3Scan 3Filter 4Expand 5Argument",
     "person*@0(name@0 knows*@2(name@2))"},
    {"{ a: movie { title } person { __typename boss { age } } }",
     "0ConstructTree 1Apply 2Values 2Union 3Scan 3Apply 4Scan 4Filter 5Expand 6Argument",
     "a*@0(title@0) person*@1(__typename! boss@3(age@3))"},
    {"{ person(where: {name: {eq: \"a\"}, knows: {some: {age: {gt: 3}}}}, orderBy: {name: DESC}, first: 2) { name } }",
     "0ConstructTree 1Apply 2Values 2Limit 3Sort 4Filter 5Apply 6Scan 6Filter 7Filter 8Expand 9Argument",
     "person*@0(name@0)"},
    {"query Q { person { ...F name @skip(if: true) } } fragment F on Person { age name }",
     "0ConstructTree 1Apply 2Values 2Scan", "person*@0(age@0 name@0)"},
    {"{ person { ...A } } fragment A on Person { ...B ...B ...B ...B ...B ...B ...B ...B ...B ...B } "
     "fragment B on Person { ...C ...C ...C ...C ...C ...C ...C ...C ...C ...C } "
     "fragment C on Person { ...D ...D ...D ...D ...D ...D ...D ...D ...D ...D } "
     "fragment D on Person { ...E ...E ...E ...E ...E ...E ...E ...E ...E ...E } "
     "fragment E on Person { name name name name name name name name name name }",
     "0ConstructTree 1Apply 2Values 2Scan", "person*@0(name@0)"},
    {"query($v: Boolean!) { person { ...F @include(if: $v) ...F } } fragment F on Person { age }",
     "0ConstructTree 1Apply 2Values 2Scan", "person*@0(age@0)"},
    {"{ person { knows { name } knows { age } } }",
     "0ConstructTree 1Apply 2Values 2Apply 3Scan 3Filter 4Expand 5Argument", "person*@0(knows*@2(name@2 age@2))"},
    {"query($v: Boolean!, $w: Boolean = true) { person { name @include(if: $v) age @skip(if: $w) age } }",
     "0ConstructTree 1Apply 2Values 2Scan", "person*@0(name?@0 age@0)"},
    {"query($v: Boolean!) { person { ... @skip(if: $v) { name } } }", "0ConstructTree 1Apply 2Values 2Scan",
     "person*@0(name?@0)"},
    {"mutation { createPerson(input: {name: \"a\", age: 3}) { name } }",
     "0ConstructTree 1Apply 2Values 2Create 3Values", "createPerson*@0(name@0)"},
    {"mutation { updatePerson(where: {name: {eq: \"a\"}}, set: {age: 4}) { age } deletePerson(where: {age: {lt: 1}}) "
     "{ name } }",
     "0ConstructTree 1Apply 2Values 2Union 3Eager 4SetProperty 5Eager 6Filter 7Scan 3Delete 4Eager 5Project "
     "6Filter 7Scan",
     "updatePerson*@0(age@0) deletePerson*@1(name@2)"},
    {"mutation { createPerson(input: {name: \"a\", knows: {connect: {name: {eq: \"b\"}}}}) { name } "
     "updatePerson(set: {knows: {disconnect: {age: {gt: 1}}}}) { name } }",
     "0ConstructTree 1Apply 2Values 2Union 3Eager 4Distinct 5Apply 6Eager 7Create 8Values 6Create 7Eager 8Apply "
     "9Argument 9Filter 10Scan 3Distinct 4Apply 5Eager 6Scan 5Delete 6Eager 7Filter 8Filter 9Expand 10Argument",
     "createPerson*@0(name@0) updatePerson*@4(name@4)"},
    {"{ person { name @skip(if: false) @include(if: false) age } }", "0ConstructTree 1Apply 2Values 2Scan",
     "person*@0(age@0)"},
    {"{ __type(name: \"Nope\") { name } }", "0ConstructTree 1Apply 2Values 2Filter 3Values", "__type@0(name@2)"},
};

static bool plan_walk(struct plan_arena *arena, plan_ref root, uint16_t oper, plan_ref *found, char *out, size_t cap);

static void lower_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024];
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK && model.type_count == 2);
    for (size_t i = 0; i < sizeof lower_cases / sizeof lower_cases[0]; i++) {
        shape[0] = tree[0] = 0;
        cn_status status = lower_text(test, &model, lower_cases[i].text, shape, tree, sizeof shape);
        if (status != CN_OK || strcmp(shape, lower_cases[i].shape) != 0 || strcmp(tree, lower_cases[i].tree) != 0) {
            printf("  case %zu status %u %s\n  got:  %s | %s\n  want: %s | %s\n", i, status, test->base.error.message,
                   shape, tree, lower_cases[i].shape, lower_cases[i].tree);
            *failed = 1;
        }
    }
    // One value where a list is wanted is the list of that value: the same plan and the same predicate.
    static char one[1024], listed[1024], one_filter[1024], listed_filter[1024];
    CN_CHECK(lower_text(test, &model, "{ person(where: {name: {in: [\"Ann\"]}}) { name } }", listed, tree,
                        sizeof listed) == CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, listed_filter, sizeof listed_filter));
    CN_CHECK(lower_text(test, &model, "{ person(where: {name: {in: \"Ann\"}}) { name } }", one, tree, sizeof one) ==
             CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, one_filter, sizeof one_filter));
    CN_CHECK(strcmp(one, listed) == 0 && strcmp(one_filter, listed_filter) == 0);
}

struct refusal {
    const char *text;
    cn_status status;
    const char *message;
};

/* An expression as its kinds, with every value, inline or read from a parameter, as v. Uses an explicit stack. */
static bool mark_params; /* a parameter read is written p, not v */

static bool expr_text(struct plan_arena *arena, plan_ref root, char *out, size_t *used, size_t cap)
{
    struct open_expr {
        plan_ref ref;
        plan_ref children;
        uint32_t next, count;
    } stack[32];
    uint32_t depth = 0;
    stack[0] = (struct open_expr){root, 0, 0, UINT32_MAX};
    for (;;) {
        if (*used + 16 > cap) return false;
        if (stack[depth].count == UINT32_MAX) {
            struct plan_expr expr;
            if (plan_arena_read(arena, stack[depth].ref, &expr, sizeof expr) != CN_OK) return false;
            bool value = expr.kind == PLAN_EXPR_CONST || expr.kind == PLAN_EXPR_PARAM || expr.kind == PLAN_EXPR_INDEX;
            const char *leaf = mark_params && expr.kind == PLAN_EXPR_PARAM ? "p " : "v ";
            *used += (size_t)snprintf(out + *used, cap - *used, value ? leaf : "%u(", expr.kind);
            stack[depth].children = expr.children;
            stack[depth].count = value ? 0 : expr.child_count;
            if (value) stack[depth].next = 1;
        }
        if (stack[depth].next < stack[depth].count) {
            plan_ref child = 0;
            if (depth + 1 == 32 || plan_list_get(arena, stack[depth].children, stack[depth].next++, &child) != CN_OK)
                return false;
            stack[++depth] = (struct open_expr){child, 0, 0, UINT32_MAX};
            continue;
        }
        if (stack[depth].count != 0 || stack[depth].next == 0)
            *used += (size_t)snprintf(out + *used, cap - *used, ") ");
        if (depth == 0) return true;
        depth--;
    }
}

/* The first node of oper in preorder, or every Filter predicate as text when oper is 0. */
static bool plan_walk(struct plan_arena *arena, plan_ref root, uint16_t oper, plan_ref *found, char *out, size_t cap)
{
    plan_ref nodes[64];
    uint32_t count = 0;
    size_t used = 0;
    nodes[count++] = root;
    if (out != nullptr) out[0] = 0;
    while (count > 0) {
        plan_ref ref = nodes[--count];
        struct plan_node node;
        struct plan_filter filter;
        if (plan_arena_read(arena, ref, &node, sizeof node) != CN_OK) return false;
        if (oper != 0 && node.op == oper) {
            *found = ref;
            return true;
        }
        for (uint32_t i = node.child_count; i-- > 0;) {
            if (count == 64 || plan_list_get(arena, node.children, i, &nodes[count]) != CN_OK) return false;
            count++;
        }
        if (oper != 0 || node.op != PLAN_OP_FILTER) continue;
        if (plan_arena_read(arena, node.params, &filter, sizeof filter) != CN_OK ||
            !expr_text(arena, filter.predicate, out, &used, cap))
            return false;
    }
    return oper == 0;
}

/* The value of a variable against the same value written inline: the same plan, the same response and the same
 * predicates, except for where each value comes from. */
struct variable_case {
    const char *text;
    const char *const *values;
    const char *inline_text;
};

static const char *const nested_where[] = {
    "{or: [{and: [{not: {or: [{and: [{not: {name: {eq: 'x'}}}, {age: {gt: 1}}]}, {name: {in: ['a', 'b']}}]}}, "
    "{age: {lt: 9}}]}, {knows: {some: {age: {gt: 3}}}}]}",
    nullptr};
static const char *const one_where[] = {"{name: {eq: 'x'}}", nullptr};
static const char *const some_where[] = {"{age: {gt: 3}}", nullptr};
static const char *const link_inputs[] = {"{knows: {connect: {name: {eq: 'b'}}}, name: 'a'}",
                                          "{knows: {disconnect: {age: {gt: 1}}}}", nullptr};
static const char *const descending[] = {"{name: 'DESC'}", nullptr};
static const char *const down[] = {"'DESC'", nullptr};
static const char *const one_in[] = {"{name: {in: 'a'}}", nullptr};

static const struct variable_case variable_cases[] = {
    {"query($w: Person_Where) { person(where: $w) { name } }", nested_where,
     "{ person(where: {or: [{and: [{not: {or: [{and: [{not: {name: {eq: \"x\"}}}, {age: {gt: 1}}]}, "
     "{name: {in: [\"a\", \"b\"]}}]}}, {age: {lt: 9}}]}, {knows: {some: {age: {gt: 3}}}}]}) { name } }"},
    {"query($a: [Person_Where!]) { person(where: {and: $a}) { name } }", one_where,
     "{ person(where: {and: [{name: {eq: \"x\"}}]}) { name } }"},
    {"query($s: Person_Where) { person(where: {or: [{knows: {some: $s}}, {age: {gt: 2}}]}) { name } }", some_where,
     "{ person(where: {or: [{knows: {some: {age: {gt: 3}}}}, {age: {gt: 2}}]}) { name } }"},
    {"mutation($p: Person_Input!, $s: Person_Input!) { createPerson(input: $p) { name } updatePerson(set: $s) "
     "{ name } }",
     link_inputs,
     "mutation { createPerson(input: {name: \"a\", knows: {connect: {name: {eq: \"b\"}}}}) { name } "
     "updatePerson(set: {knows: {disconnect: {age: {gt: 1}}}}) { name } }"},
    {"query($o: [Person_OrderBy!]) { person(orderBy: $o) { name } }", descending,
     "{ person(orderBy: {name: DESC}) { name } }"},
    {"query($d: SortDirection) { person(orderBy: {name: $d}) { name } }", down,
     "{ person(orderBy: {name: DESC}) { name } }"},
    // A null is a value: the default is for a variable without one.
    {"query($w: Person_Where = {name: {eq: \"x\"}}) { person(where: $w) { name } }", nullptr, "{ person { name } }"},
    {"query($w: Person_Where) { person(where: $w) { name } }", one_in,
     "{ person(where: {name: {in: [\"a\"]}}) { name } }"},
    // The fragment's second use reads a value that is in place already.
    {"query($w: Person_Where) { a: person { ...F knows(where: $w) { age } } "
     "b: person { ...F knows(where: $w) { age } } } fragment F on Person { knows(where: $w) { name } }",
     one_in,
     "{ a: person { knows(where: {name: {in: [\"a\"]}}) { name age } } "
     "b: person { knows(where: {name: {in: [\"a\"]}}) { name age } } }"},
};

static const char *const unknown_filter[] = {"{nam: {eq: 'x'}}", nullptr};
static const char *const big_int[] = {"3000000000", nullptr};
static const char *const big_where[] = {"{age: {gt: 3000000000}}", nullptr};
static const char *const bad_int[] = {"{age: {gt: 'x'}}", nullptr};
static const char *const unknown_input[] = {"{extra: 1, name: 'a'}", nullptr};
static const char *const number_name[] = {"{name: 5}", nullptr};

static const struct {
    const char *text;
    const char *const *values;
    const char *message;
} variable_refusals[] = {
    {"query($w: Person_Where) { person(where: $w) { name } }", unknown_filter,
     "Field \"nam\" is not defined by the filter of type \"Person\"."},
    {"query($w: Person_Where) { person(where: $w) { name } }", bad_int, "A variable's value is not a valid \"Int\"."},
    {"mutation($p: Person_Input!) { createPerson(input: $p) { name } }", unknown_input,
     "Field \"extra\" is not defined by the input of type \"Person\"."},
    {"query($w: Person_Where) { person(where: {and: $w}) { name } }", nested_where, "expecting type \"Person_Where\""},
    {"mutation($p: Person_Input!) { createPerson(input: $p) { name } }", number_name,
     "A variable's value is not a valid \"String\"."},
    {"query($a: Int) { person(where: {age: {eq: $a}}) { name } }", big_int,
     "Int cannot represent non 32-bit signed integer value."},
    {"query($w: Person_Where) { person(where: $w) { name } }", big_where,
     "Int cannot represent non 32-bit signed integer value."},
};

/* SetProperty items in an update, text, that sets to $p with value: the property names in order. */
static bool set_names(struct plan_test *test, const struct gql_model *model, const char *text, const char *value,
                      char *out, size_t cap)
{
    static char shape[1024], tree[1024];
    const char *const one[] = {value, nullptr};
    values = one;
    cn_status status = lower_text(test, model, text, shape, tree, sizeof shape);
    plan_ref set = 0;
    struct plan_node node;
    struct plan_writes writes;
    uint64_t count = 0;
    size_t used = 0;
    out[0] = 0;
    if (status != CN_OK || !plan_walk(&test->arena, lower.root, PLAN_OP_SET_PROPERTY, &set, nullptr, 0) ||
        plan_arena_read(&test->arena, set, &node, sizeof node) != CN_OK ||
        plan_arena_read(&test->arena, node.params, &writes, sizeof writes) != CN_OK ||
        plan_list_count(&test->arena, writes.items, &count) != CN_OK)
        return false;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref ref = 0;
        struct plan_write_item item;
        struct plan_name name;
        struct plan_expr written;
        char key[32] = {0};
        if (plan_list_get(&test->arena, writes.items, i, &ref) != CN_OK ||
            plan_arena_read(&test->arena, ref, &item, sizeof item) != CN_OK ||
            plan_arena_read(&test->arena, item.name, &name, sizeof name) != CN_OK || name.len > 31 ||
            plan_arena_read(&test->arena, name.bytes, key, (uint32_t)name.len) != CN_OK ||
            plan_arena_read(&test->arena, item.value, &written, sizeof written) != CN_OK ||
            written.kind != PLAN_EXPR_INDEX)
            return false;
        used += (size_t)snprintf(out + used, cap - used, "%s%s", i > 0 ? " " : "", key);
    }
    return true;
}

enum : uint32_t { LONG_TEXT = 1100, SHORT_TEXT = 600 };

/* Appends a value head to out. */
static void head_put(base_wcursor *out, uint8_t tag, uint64_t count, uint64_t byte_len)
{
    struct fmt_value_head head = {.count = count, .byte_len = byte_len, .tag = tag};
    CN_ASSERT(fmt_value_head_encode(&head, out));
}

/* {<LONG_TEXT k>: {eq: 'x'}} as a large value, whose one key is longer than an inline value. */
static cn_status long_key(struct run_ctx *ctx, val_ref *out)
{
    static uint8_t body[2048];
    base_wcursor whole = {body, body + sizeof body};
    CN_ASSERT(base_wr_leb128(&whole, LONG_TEXT));
    memset(whole.p, 'k', LONG_TEXT);
    whole.p += LONG_TEXT;
    head_put(&whole, FMT_TAG_MAP, 1, 6);
    CN_ASSERT(base_wr_leb128(&whole, 2) && base_wr_bytes(&whole, (const uint8_t *)"eq", 2));
    head_put(&whole, FMT_TAG_STRING, 1, 0);
    CN_ASSERT(base_wr_bytes(&whole, (const uint8_t *)"x", 1));
    struct val_builder builder;
    cn_status status = val_builder_init(&builder, ctx, FMT_TAG_MAP);
    if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){body, (uint64_t)(whole.p - body)});
    if (status == CN_OK) status = val_builder_finish(&builder, out);
    val_builder_close(&builder);
    return status == CN_OK && out->tag != FMT_TAG_LOB_REF ? CN_ERR_INTERNAL : status;
}

/* The temp large value of the name of the first object field, under the where argument of the operation's first
 * field. */
static bool where_key_lob(struct plan_arena *arena, lob_loc *out)
{
    struct gql_node node;
    plan_ref ref = lower.operation;
    static const uint8_t path[] = {GQL_SELECTION_SET, GQL_FIELD, GQL_ARGUMENT};
    for (size_t i = 0; i < sizeof path; i++) {
        if (gql_node_get(arena, ref, &node) != CN_OK) return false;
        for (ref = node.first; ref != 0; ref = node.next)
            if (gql_node_get(arena, ref, &node) != CN_OK || node.kind == path[i]) break;
        if (ref == 0) return false;
    }
    // The argument's value, then its first field.
    for (int level = 0; level < 2; level++)
        if (gql_node_get(arena, node.first, &node) != CN_OK) return false;
    if (!(node.name.len & GQL_SPAN_LOB)) return false;
    return plan_arena_read(arena, node.name.offset, out, sizeof *out) == CN_OK;
}

/* {name: {in: [a string of LONG_TEXT x, one of SHORT_TEXT y]}} as a large value. Its one item, the map under name, and
 * the list of that map are longer than an inline value, and so is the first string. */
static cn_status long_where(struct run_ctx *ctx, val_ref *out)
{
    static uint8_t body[4096], text[LONG_TEXT];
    base_wcursor list = {body + 64, body + sizeof body};
    memset(text, 'x', LONG_TEXT);
    head_put(&list, FMT_TAG_STRING, LONG_TEXT, 0);
    CN_ASSERT(base_wr_bytes(&list, text, LONG_TEXT));
    memset(text, 'y', SHORT_TEXT);
    head_put(&list, FMT_TAG_STRING, SHORT_TEXT, 0);
    CN_ASSERT(base_wr_bytes(&list, text, SHORT_TEXT));
    uint64_t items_len = (uint64_t)(list.p - (body + 64));
    static uint8_t map[4096];
    base_wcursor inner = {map, map + sizeof map};
    CN_ASSERT(base_wr_leb128(&inner, 2) && base_wr_bytes(&inner, (const uint8_t *)"in", 2));
    head_put(&inner, FMT_TAG_LIST, 2, items_len);
    CN_ASSERT(base_wr_bytes(&inner, body + 64, (uint32_t)items_len));
    uint64_t inner_len = (uint64_t)(inner.p - map);
    base_wcursor whole = {body, body + sizeof body};
    CN_ASSERT(base_wr_leb128(&whole, 4) && base_wr_bytes(&whole, (const uint8_t *)"name", 4));
    head_put(&whole, FMT_TAG_MAP, 1, inner_len);
    CN_ASSERT(base_wr_bytes(&whole, map, (uint32_t)inner_len));
    struct val_builder builder;
    cn_status status = val_builder_init(&builder, ctx, FMT_TAG_MAP);
    if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){body, (uint64_t)(whole.p - body)});
    if (status == CN_OK) status = val_builder_finish(&builder, out);
    val_builder_close(&builder);
    return status == CN_OK && out->tag != FMT_TAG_LOB_REF ? CN_ERR_INTERNAL : status;
}

static void variable_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024], filters[2048], want_shape[1024], want_tree[1024], want_filters[2048];
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK);
    for (size_t i = 0; i < sizeof variable_cases / sizeof variable_cases[0]; i++) {
        const struct variable_case *one = &variable_cases[i];
        values = nullptr;
        cn_status want = lower_text(test, &model, one->inline_text, want_shape, want_tree, sizeof want_shape);
        bool ok = want == CN_OK && !lower.value_keyed &&
                  plan_walk(&test->arena, lower.root, 0, nullptr, want_filters, sizeof want_filters);
        values = one->values;
        cn_status status = lower_text(test, &model, one->text, shape, tree, sizeof shape);
        ok = ok && status == CN_OK && lower.value_keyed &&
             plan_walk(&test->arena, lower.root, 0, nullptr, filters, sizeof filters) &&
             strcmp(shape, want_shape) == 0 && strcmp(tree, want_tree) == 0 && strcmp(filters, want_filters) == 0;
        if (!ok) {
            printf("  case %zu status %u %u %s\n  got:  %s | %s | %s\n  want: %s | %s | %s\n", i, want, status,
                   test->base.error.message, shape, tree, filters, want_shape, want_tree, want_filters);
            *failed = 1;
        }
    }
    for (size_t i = 0; i < sizeof variable_refusals / sizeof variable_refusals[0]; i++) {
        values = variable_refusals[i].values;
        cn_status status = lower_text(test, &model, variable_refusals[i].text, shape, tree, sizeof shape);
        if (status != CN_ERR_SEMANTIC || strstr(test->base.error.message, variable_refusals[i].message) == nullptr) {
            printf("  refusal %zu: status %u: %s\n", i, status, test->base.error.message);
            *failed = 1;
        }
    }
    // Items longer than an inline value: a nested map and list are opened as their own items, and a string is read as a
    // leaf. The strings of the inline twin are short, because the comparison reads every value as v.
    values = nullptr;
    CN_CHECK(lower_text(test, &model, "{ person(where: {name: {in: [\"x\", \"y\"]}}) { name } }", want_shape, want_tree,
                        sizeof want_shape) == CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, want_filters, sizeof want_filters));
    CN_CHECK(long_where(&test->base.ctx, &large_value) == CN_OK);
    cn_status long_status =
        lower_text(test, &model, "query($w: Person_Where) { person(where: $w) { name } }", shape, tree, sizeof shape);
    lob_loc large;
    memcpy(&large, large_value.u.raw, sizeof large);
    lob_drop_temp(&test->base.ctx, &large);
    large_value = (val_ref){0};
    CN_CHECK(long_status == CN_OK && plan_walk(&test->arena, lower.root, 0, nullptr, filters, sizeof filters));
    if (strcmp(shape, want_shape) != 0 || strcmp(filters, want_filters) != 0) {
        printf("  long value\n  got:  %s | %s\n  want: %s | %s\n", shape, filters, want_shape, want_filters);
        *failed = 1;
    }
    // A key longer than an inline value is read in pieces and matched like any name, here an unknown field.
    CN_CHECK(long_key(&test->base.ctx, &large_value) == CN_OK);
    long_status =
        lower_text(test, &model, "query($w: Person_Where) { person(where: $w) { name } }", shape, tree, sizeof shape);
    memcpy(&large, large_value.u.raw, sizeof large);
    lob_drop_temp(&test->base.ctx, &large);
    large_value = (val_ref){0};
    CN_CHECK(long_status == CN_ERR_SEMANTIC && strstr(test->base.error.message, "Field \"kkkk") != nullptr &&
             strstr(test->base.error.message, "is not defined by the filter of type \"Person\".") != nullptr);
    CN_CHECK(where_key_lob(&test->arena, &large));
    lob_drop_temp(&test->base.ctx, &large);
    // An update writes the fields that its value holds: an omitted one stays, and an explicit null clears.
    static char names[128];
    static const char update[] = "mutation($p: Person_Input!) { updatePerson(set: $p) { name } }";
    CN_CHECK(set_names(test, &model, update, "{age: null}", names, sizeof names) && strcmp(names, "years") == 0);
    CN_CHECK(set_names(test, &model, update, "{age: 4, name: 'b'}", names, sizeof names) &&
             strcmp(names, "years name") == 0);
    // A variable that the execute leaves unbound takes its default, as if it were written inline. A bound one reads the
    // parameter.
    static const struct lang_param int_bound[1] = {{.types = 1u << FMT_TAG_INTEGER}};
    static const struct lang_param *const int_pages[1] = {int_bound};
    static const struct lang_param_types none_bound = {int_pages, 0, 1}, first_bound = {int_pages, 1, 1};
    static const char *const age_25[] = {"25", nullptr};
    static const char by_age[] = "query($a: Int = 30) { person(where: {age: {eq: $a}}) { name } }";
    mark_params = true;
    values = nullptr;
    CN_CHECK(lower_text(test, &model, "{ person(where: {age: {eq: 30}}) { name } }", want_shape, want_tree,
                        sizeof want_shape) == CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, want_filters, sizeof want_filters));
    bound_params = &none_bound;
    CN_CHECK(lower_text(test, &model, by_age, shape, tree, sizeof shape) == CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, filters, sizeof filters));
    CN_CHECK(strcmp(shape, want_shape) == 0 && strcmp(filters, want_filters) == 0 && strstr(filters, "p ") == nullptr);
    bound_params = &first_bound;
    values = age_25;
    CN_CHECK(lower_text(test, &model, by_age, shape, tree, sizeof shape) == CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, filters, sizeof filters));
    CN_CHECK(strcmp(shape, want_shape) == 0 && strstr(filters, "p ") != nullptr);
    // An unbound variable of input object type takes its default too.
    bound_params = &none_bound;
    CN_CHECK(lower_text(test, &model, "query($w: Person_Where = {age: {eq: 30}}) { person(where: $w) { name } }", shape,
                        tree, sizeof shape) == CN_OK);
    CN_CHECK(plan_walk(&test->arena, lower.root, 0, nullptr, filters, sizeof filters));
    CN_CHECK(strcmp(filters, want_filters) == 0);
    // Without a default, the argument or the object field it is the value of is as one not written.
    static const char *const unbound[][2] = {
        {"query($n: String) { person(where: {name: {eq: $n}}) { name } }", "{ person { name } }"},
        {"query($w: Person_Where, $o: [Person_OrderBy!], $f: Int) "
         "{ person(where: $w, orderBy: $o, first: $f) { name } }",
         "{ person { name } }"},
        {"mutation($a: Int) { updatePerson(set: {age: $a}) { name } }", "mutation { updatePerson(set: {}) { name } }"},
        {"mutation($w: Person_Where) { deletePerson { name } createPerson(input: {knows: {connect: $w}}) { name } }",
         "mutation { deletePerson(where: {}) { name } createPerson(input: {}) { name } }"},
    };
    for (size_t i = 0; i < sizeof unbound / sizeof unbound[0]; i++) {
        CN_CHECK(lower_text(test, &model, unbound[i][1], want_shape, want_tree, sizeof want_shape) == CN_OK);
        CN_CHECK(lower_text(test, &model, unbound[i][0], shape, tree, sizeof shape) == CN_OK);
        CN_CHECK(strcmp(shape, want_shape) == 0 && strcmp(tree, want_tree) == 0);
    }
    // But a condition of a mutation is not left out: it would write nodes the request does not name.
    static const char *const unnamed[] = {
        "mutation($v: String) { deletePerson(where: {name: {eq: $v}}) { name } }",
        "mutation($v: StringFilter) { deletePerson(where: {name: $v}) { name } }",
        "mutation($v: Person_Where) { deletePerson(where: $v) { name } }",
        "mutation($v: Person_Where) { updatePerson(where: {knows: {some: $v}}, set: {age: 1}) { name } }",
        "mutation($v: [Person_Where!]) { updatePerson(where: {and: $v}, set: {age: 1}) { name } }",
        "mutation($v: String) { createPerson(input: {knows: {connect: {name: {eq: $v}}}}) { name } }",
        "mutation($v: Int) { updatePerson(set: {knows: {disconnect: {age: {gt: $v}}}}) { name } }",
    };
    for (size_t i = 0; i < sizeof unnamed / sizeof unnamed[0]; i++) {
        const cn_status status = lower_text(test, &model, unnamed[i], shape, tree, sizeof shape);
        if (status == CN_ERR_SEMANTIC && strstr(test->base.error.message, "Variable \"$v\" in the filter of a mutation "
                                                                          "was not provided.") != nullptr)
            continue;
        printf("  mutation %zu status %u %s\n", i, status, test->base.error.message);
        *failed = 1;
    }
    CN_CHECK(lower_text(test, &model, "query($n: String!) { person(where: {name: {eq: $n}}) { name } }", shape, tree,
                        sizeof shape) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "Variable \"$n\" of a non-null type was not provided.") != nullptr);
    // A bound value of another type is refused.
    bound_params = &first_bound;
    CN_CHECK(lower_text(test, &model, "query($n: String) { person(where: {name: {eq: $n}}) { name } }", shape, tree,
                        sizeof shape) == CN_ERR_SEMANTIC);
    bound_params = nullptr;
    mark_params = false;
    values = nullptr;
    // A prepare has no values: a variable of input object type waits for them, and a scalar one does not.
    prepared = true;
    CN_CHECK(lower_text(test, &model, "query($w: Person_Where) { person(where: $w) { name } }", shape, tree,
                        sizeof shape) == CN_PENDING);
    CN_CHECK(lower_text(test, &model, "query($n: String) { person(where: {name: {eq: $n}}) { name } }", shape, tree,
                        sizeof shape) == CN_OK &&
             !lower.deferred && !lower.value_keyed);
    prepared = false;
    values = nullptr;
}

CN_TEST(u_graphql_variable_values)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, variable_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static const char lists_sdl[] = "enum Color { RED GREEN } type L @node { name: String ok: Boolean color: Color "
                                "tags: [String!] grid: [[Int]] }";

/* Text whose predicates are those of inline_text, or that is refused with message. */
struct list_case {
    const char *text;
    const char *const *values;
    const char *inline_text;
    const char *message;
};

#define V(value)                                                                                                       \
    (const char *const[])                                                                                              \
    {                                                                                                                  \
        value, nullptr                                                                                                 \
    }
static const struct list_case list_cases[] = {
    // One value stands for a list of it, at every level.
    {"query($g: [[Int]]) { l(where: {grid: {eq: $g}}) { name } }", V("[1, null, 3]"),
     "{ l(where: {grid: {eq: [[1], null, [3]]}}) { name } }", nullptr},
    {"query($g: [[Int]]) { l(where: {grid: {eq: $g}}) { name } }", V("1"), "{ l(where: {grid: {eq: [[1]]}}) { name } }",
     nullptr},
    {"{ l(where: {grid: {eq: [1, null, 3]}}) { name } }", nullptr,
     "{ l(where: {grid: {eq: [[1], null, [3]]}}) { name } }", nullptr},
    {"query($r: [Int]) { l(where: {grid: {eq: [$r, 2]}}) { name } }", V("1"),
     "{ l(where: {grid: {eq: [[1], [2]]}}) { name } }", nullptr},
    // A value that has the type is read as it is.
    {"query($t: [String!]) { l(where: {name: {in: $t}}) { name } }", V("['a', 'b']"),
     "query($t: [String!]) { l(where: {name: {in: $t}}) { name } }", nullptr},
    {"query($t: [String]) { l(where: {tags: {eq: $t}}) { name } }", V("['a', null]"),
     "query($t: [String]) { l(where: {tags: {eq: $t}}) { name } }", nullptr},
    {"{ l(where: {ok: {isNull: null}}) { name } }", nullptr, "{ l(where: {ok: {isNull: null}}) { name } }", nullptr},

    {"query($t: [String!]) { l(where: {name: {in: $t}}) { name } }", V("['a', 5]"), nullptr,
     "A variable's value is not a valid \"String\"."},
    {"query($t: [String!]) { l(where: {name: {in: $t}}) { name } }", V("['a', null]"), nullptr,
     "A variable's value is not a valid \"String\"."},
    {"query($t: [String!]) { l(where: {name: {in: $t}}) { name } }", V("[['a']]"), nullptr,
     "A variable's value is not a valid \"String\"."},
    {"query($t: [String!]) { l(where: {name: {in: $t}}) { name } }", V("5"), nullptr,
     "A variable's value is not a valid \"String\"."},
    {"query($t: [String]) { l(where: {name: {in: $t}}) { name } }", V("['a']"), nullptr, "expecting type \"String\""},
    {"query($c: [Color!]) { l(where: {color: {in: $c}}) { name } }", V("['RED', 'BLUE']"), nullptr,
     "Value \"BLUE\" does not exist in \"Color\" enum."},
    {"query($g: [[Int]]) { l(where: {grid: {eq: $g}}) { name } }", V("[[1], [2, 3000000000]]"), nullptr,
     "Int cannot represent non 32-bit signed integer value."},
    {"query($g: [[Int]]) { l(where: {grid: {eq: $g}}) { name } }", V("[1, 'x']"), nullptr,
     "A variable's value is not a valid \"Int\"."},
    {"query($g: [[Int!]]) { l(where: {grid: {eq: $g}}) { name } }", V("[[1, null]]"), nullptr,
     "A variable's value is not a valid \"Int\"."},
    {"query($g: [[Int]]) { l(where: {grid: {eq: $g}}) { name } }", V("[[[1]]]"), nullptr,
     "A variable's value is not a valid \"Int\"."},
    {"{ l(where: {name: {in: [\"a\", null]}}) { name } }", nullptr, nullptr,
     "Expected a value of type \"String\", found null."},
    {"{ l(where: {name: {eq: [\"a\"]}}) { name } }", nullptr, nullptr, "Expected a value of type \"String\"."},
    {"mutation { createL(input: {name: [\"a\"]}) { name } }", nullptr, nullptr, "Expected a value of type \"String\"."},
    {"mutation { createL(input: {tags: [\"a\", null]}) { name } }", nullptr, nullptr,
     "Expected a value of type \"String\", found null."},
    {"mutation { createL(input: {name: \"a\", ok: true, name: \"b\"}) { name } }", nullptr, nullptr,
     "There can be only one input field named \"name\"."},
    {"query($w: L_Where = {ok: {}, ok: {}}) { l(where: $w) { name } }", nullptr, nullptr,
     "There can be only one input field named \"ok\"."},
    // The operators of a filter are the ones introspection gives.
    {"{ l(where: {ok: {lt: true}}) { name } }", nullptr, nullptr, "Unknown filter operator \"lt\"."},
    {"{ l(where: {color: {contains: \"R\"}}) { name } }", nullptr, nullptr, "Unknown filter operator \"contains\"."},
    {"{ l(where: {tags: {in: [\"a\"]}}) { name } }", nullptr, nullptr, "Unknown filter operator \"in\"."},
    {"query($f: StringFilter) { l(where: {tags: $f}) { name } }", V("{eq: 'a'}"), nullptr,
     "expecting type \"StringListFilter\""},
};
#undef V

static void lists_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024], filters[1024], want[1024], names[64];
    CN_CHECK(model_of(test, lists_sdl, &model) == CN_OK);
    for (size_t i = 0; i < sizeof list_cases / sizeof list_cases[0]; i++) {
        const struct list_case *one = &list_cases[i];
        values = nullptr;
        bool ok = one->inline_text == nullptr ||
                  (lower_text(test, &model, one->inline_text, shape, tree, sizeof shape) == CN_OK &&
                   plan_walk(&test->arena, lower.root, 0, nullptr, want, sizeof want));
        values = one->values;
        const cn_status status = lower_text(test, &model, one->text, shape, tree, sizeof shape);
        if (one->message != nullptr)
            ok = status == CN_ERR_SEMANTIC && strstr(test->base.error.message, one->message) != nullptr;
        else
            ok = ok && status == CN_OK && lower.value_keyed == (one->values != nullptr) &&
                 plan_walk(&test->arena, lower.root, 0, nullptr, filters, sizeof filters) && strcmp(filters, want) == 0;
        if (ok) continue;
        printf("  case %zu status %u %s\n  got:  %s\n  want: %s\n", i, status, test->base.error.message, filters, want);
        *failed = 1;
    }
    // A null for a list clears the property: it is not a list of a null.
    CN_CHECK(set_names(test, &model, "mutation($p: L_Input!) { updateL(set: $p) { name } }", "{tags: null}", names,
                       sizeof names) &&
             strcmp(names, "tags") == 0);
    values = nullptr;
}

CN_TEST(u_graphql_list_values)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, lists_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static const char abstract_sdl[] =
    "interface Named { name: String } union Pet = Dog | Cat "
    "type Dog implements Named @node { name: String barks: Boolean } type Cat @node { name: String } "
    "type Person implements Named @node { name: String pets: [Pet] @relationship(type: \"OWNS\") "
    "named: [Named] @relationship(type: \"KNOWS\") }";

static const struct lower_case abstract_cases[] = {
    {"{ person { pets { __typename ... on Dog { barks } ... on Cat { name } } } }",
     "0ConstructTree 1Apply 2Values 2Apply 3Scan 3Filter 4Expand 5Argument",
     "person*@0(pets*@2(__typename! barks~ name~))"},
    {"{ person { named { name ... on Person { name } ... on Dog { barks } } } }",
     "0ConstructTree 1Apply 2Values 2Apply 3Scan 3Filter 4Expand 5Argument", "person*@0(named*@2(name@2 barks~))"},
    {"{ dog { ... on Named { name } ... on Pet { barks } } }", "0ConstructTree 1Apply 2Values 2Scan",
     "dog*@0(name@0 barks@0)"},
    {"{ person(where: {named: {some: {name: {eq: \"Ann\"}}}, pets: {none: {}}}) { name } }",
     "0ConstructTree 1Apply 2Values 2Filter 3Apply 4Apply 5Scan 5Filter 6Filter 7Expand 8Argument 4Filter 5Expand "
     "6Argument",
     "person*@0(name@0)"},
};

static const struct refusal abstract_refusals[] = {
    {"{ dog { ... on Person { name } } }", CN_ERR_SEMANTIC, "can never be of type \"Person\""},
    {"{ person { pets { name } } }", CN_ERR_SEMANTIC, "Cannot query field \"name\" on type \"Pet\"."},
    {"{ person { named { barks } } }", CN_ERR_SEMANTIC, "Cannot query field \"barks\" on type \"Named\"."},
    {"{ person(where: {named: {some: {barks: {eq: true}}}}) { name } }", CN_ERR_SEMANTIC,
     "Field \"barks\" is not defined by the filter of type \"Named\"."},
};

static void abstract_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024];
    CN_CHECK(model_of(test, abstract_sdl, &model) == CN_OK);
    for (size_t i = 0; i < sizeof abstract_cases / sizeof abstract_cases[0]; i++) {
        shape[0] = tree[0] = 0;
        cn_status status = lower_text(test, &model, abstract_cases[i].text, shape, tree, sizeof shape);
        if (status != CN_OK || strcmp(shape, abstract_cases[i].shape) != 0 ||
            strcmp(tree, abstract_cases[i].tree) != 0) {
            printf("  case %zu status %u %s\n  got:  %s | %s\n  want: %s | %s\n", i, status, test->base.error.message,
                   shape, tree, abstract_cases[i].shape, abstract_cases[i].tree);
            *failed = 1;
        }
    }
    for (size_t i = 0; i < sizeof abstract_refusals / sizeof abstract_refusals[0]; i++) {
        cn_status status = lower_text(test, &model, abstract_refusals[i].text, shape, tree, sizeof shape);
        if (status != abstract_refusals[i].status ||
            strstr(test->base.error.message, abstract_refusals[i].message) == nullptr) {
            printf("  refusal %zu: status %u: %s\n", i, status, test->base.error.message);
            *failed = 1;
        }
    }
    // One response key on two members of a union returns one shape.
    CN_CHECK(model_of(test,
                      "union Thing = Person | Movie type Person @node { code: Int name: String } "
                      "type Movie @node { code: String title: String } "
                      "type Holder @node { thing: [Thing] @relationship(type: \"HAS\") }",
                      &model) == CN_OK);
    CN_CHECK(lower_text(test, &model, "{ holder { thing { ... on Person { code } ... on Movie { code } } } }", shape,
                        tree, sizeof shape) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message,
                    "Fields \"code\" conflict because they return conflicting types \"Int\" and \"String\".") !=
             nullptr);
    CN_CHECK(lower_text(test, &model,
                        "{ holder { thing { ... on Person { code: name } ... on Movie { code: title } } } }", shape,
                        tree, sizeof shape) == CN_OK);
    CN_CHECK(lower_text(test, &model, "{ holder { thing { ... on Person { n: code } ... on Movie { n: title } } } }",
                        shape, tree, sizeof shape) == CN_ERR_SEMANTIC);
    CN_CHECK(model_of(test, "interface N { a: Int } type T implements N @node { a: String }", &model) ==
             CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "must define the field \"a\" of its interface") != nullptr);
    CN_CHECK(model_of(test, "union U = N interface N { a: Int }", &model) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "Union member \"N\" must be an object type.") != nullptr);
}

CN_TEST(u_graphql_lower_abstract)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, abstract_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static const struct lower_case intro_cases[] = {
    {"{ __schema { queryType { name } } }",
     "0ConstructTree 1Apply 2Values 2Apply 3Values 3Filter 4Apply 5Argument 5Values",
     "__schema!@1(queryType!@8(name@10))"},
    {"{ __typename __type(name: \"Person\") { __typename name fields(includeDeprecated: true) { name type { kind "
     "ofType { name } } } } }",
     "0ConstructTree 1Apply 2Values 2Apply 3Filter 4Values 3Apply 4Filter 5Apply 6Argument 6Values 4Apply 5Filter "
     "6Apply 7Argument 7Values 5Filter 6Apply 7Argument 7Values",
     "__typename! __type@0(__typename! name@2 fields*^@19(name!@20 type!@32(kind!@33 ofType@50(name@52))))"},
    {"{ __type(name: \"Person\") { interfaces { name } possibleTypes { name } enumValues { name } inputFields { name } "
     "ofType { name } } }",
     "0ConstructTree 1Apply 2Values 2Apply 3Filter 4Values 3Union 4Filter 5Apply 6Argument 6Values 4Filter 5Apply "
     "6Argument 6Values 4Filter 5Apply 6Argument 6Values 4Filter 5Apply 6Argument 6Values 4Filter 5Apply 6Argument "
     "6Values",
     "__type@0(interfaces*^@18(name@20) possibleTypes*^@36(name@38) enumValues*^@55(name!@55) "
     "inputFields*^@69(name!@69) "
     "ofType@84(name@86))"},
    {"query { __schema { types { ...T } directives { name locations args { name } } } } "
     "fragment T on __Type { name kind }",
     "0ConstructTree 1Apply 2Values 2Apply 3Values 3Union 4Filter 5Apply 6Argument 6Values 4Apply 5Apply 6Argument "
     "6Values 5Filter 6Apply 7Argument 7Values",
     "__schema!@1(types*!@8(name@10 kind!@9) directives*!@21(name!@22 locations*!@24 args*!@32(name!@32)))"},
};

/* Whether a row of the table holds a string constant that spells text in column col. */
static bool table_has(struct plan_arena *arena, plan_ref rows, uint32_t col, const char *text)
{
    uint64_t count = 0;
    size_t len = strlen(text);
    if (plan_list_count(arena, rows, &count) != CN_OK) return false;
    for (uint64_t i = 0; i < count; i++) {
        plan_ref row = 0, cell = 0;
        struct plan_expr expr;
        char bytes[80] = {0};
        if (plan_list_get(arena, rows, i, &row) != CN_OK || plan_list_get(arena, row, col, &cell) != CN_OK ||
            plan_arena_read(arena, cell, &expr, sizeof expr) != CN_OK)
            return false;
        // The encoded string: tag and length, then the bytes.
        if (expr.kind != PLAN_EXPR_CONST || expr.aux < len + 2 || expr.aux > len + 4 ||
            plan_arena_read(arena, expr.arg, bytes, (uint32_t)expr.aux) != CN_OK)
            continue;
        if (memcmp(bytes + expr.aux - len, text, len) == 0) return true;
    }
    return false;
}

/* One cell of a table row, decoded. False for a cell that is not an inline constant. */
static bool table_cell(struct plan_arena *arena, plan_ref rows, uint64_t index, uint32_t col, uint8_t *bytes,
                       val_ref *out)
{
    plan_ref row = 0, cell = 0;
    struct plan_expr expr;
    if (plan_list_get(arena, rows, index, &row) != CN_OK || plan_list_get(arena, row, col, &cell) != CN_OK ||
        plan_arena_read(arena, cell, &expr, sizeof expr) != CN_OK || expr.kind != PLAN_EXPR_CONST || expr.flags != 0 ||
        expr.aux > 256 || plan_arena_read(arena, expr.arg, bytes, (uint32_t)expr.aux) != CN_OK)
        return false;
    base_cursor input = {bytes, bytes + expr.aux};
    return val_decode(&input, out);
}

/* The index of the row whose column col is the string text, or the integer id when text is null. */
static bool table_find(struct plan_arena *arena, plan_ref rows, uint32_t col, const char *text, int64_t id,
                       uint64_t *index)
{
    uint64_t count = 0;
    if (plan_list_count(arena, rows, &count) != CN_OK) return false;
    for (*index = 0; *index < count; (*index)++) {
        uint8_t bytes[256];
        val_ref value;
        if (!table_cell(arena, rows, *index, col, bytes, &value)) continue;
        if (text == nullptr ? value.tag == FMT_TAG_INTEGER && value.u.i == id
                            : value.tag == FMT_TAG_STRING && value.u.s.len == strlen(text) &&
                                  memcmp(value.u.s.ptr, text, value.u.s.len) == 0)
            return true;
    }
    return false;
}

/* The type of the FIELD (or INPUT) row named name, written as wrappers around the named type: "NON_NULL LIST String".
 */
static bool field_type_text(struct plan_arena *arena, const struct gql_intro *intro, uint8_t kind, const char *name,
                            char *out, size_t cap)
{
    uint8_t bytes[256];
    val_ref value;
    uint64_t index = 0;
    uint32_t name_col = kind == GQL_IN_FIELD ? 2 : 1, type_col = kind == GQL_IN_FIELD ? 4 : 3;
    size_t used = 0;
    if (!table_find(arena, intro->rows[kind], name_col, name, 0, &index) ||
        !table_cell(arena, intro->rows[kind], index, type_col, bytes, &value))
        return false;
    for (int depth = 0; depth < 4; depth++) {
        int64_t id = value.u.i;
        if (!table_find(arena, intro->rows[GQL_IN_TYPE], 0, nullptr, id, &index) ||
            !table_cell(arena, intro->rows[GQL_IN_TYPE], index, 1, bytes, &value))
            return false;
        bool wrapper = value.u.s.len == 4 || value.u.s.len == 8;
        if (!wrapper && !table_cell(arena, intro->rows[GQL_IN_TYPE], index, 2, bytes, &value)) return false;
        used += (size_t)snprintf(out + used, cap - used, "%s%.*s", used > 0 ? " " : "", (int)value.u.s.len,
                                 (const char *)value.u.s.ptr);
        if (!wrapper) return true;
        if (!table_cell(arena, intro->rows[GQL_IN_TYPE], index, 4, bytes, &value)) return false;
    }
    return false;
}

static const char spec_sdl[] =
    "\"the schema\" schema { query: Query } "
    "\"A person\" type Person @node { \"the name\" name: String tags: [String!]! pets: [Pet!] "
    "@relationship(type: \"OWNS\") old: String @deprecated(reason: \"use name\") } "
    "type Pet @node { color: Color shades: [Color] owner: [Owner] @relationship(type: \"OWNS\", direction: IN) } "
    "union Owner = Person input One @oneOf { a: Int b: Int } "
    "enum Color { \"red one\" RED GREEN @deprecated } input Range { lo: Int = 1 hi: [Int!] = [1, # one\n 2 ] } "
    "scalar Url @specifiedBy(url: \"https://u\")";

/* The tables against the introspection rules of the spec: descriptions, wrappers as the schema writes them, input
 * objects with their defaults, and the built-in directives with their arguments. */
static void intro_spec(struct plan_test *test, int *failed)
{
    static struct gql_model model;
    static char shape[1024], tree[1024], type[96];
    const struct gql_intro *intro = &lower.intro;
    CN_CHECK(model_of(test, spec_sdl, &model) == CN_OK);
    CN_CHECK(lower_text(test, &model, "{ __schema { queryType { name } } }", shape, tree, sizeof shape) == CN_OK);
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_TYPE], 3, "A person"));
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_FIELD], 3, "the name"));
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_ENUM], 2, "red one"));
    static const struct {
        uint8_t kind;
        const char *name, *type;
    } typed[] = {
        {GQL_IN_FIELD, "tags", "NON_NULL LIST NON_NULL String"},
        {GQL_IN_FIELD, "pets", "LIST NON_NULL Pet"},
        {GQL_IN_FIELD, "name", "String"},
        {GQL_IN_INPUT, "hi", "LIST NON_NULL Int"},
        {GQL_IN_FIELD, "types", "NON_NULL LIST NON_NULL __Type"},
        {GQL_IN_INPUT, "tags", "StringListFilter"},
        {GQL_IN_INPUT, "shades", "ColorListFilter"},
        {GQL_IN_INPUT, "includeDeprecated", "Boolean"},
        {GQL_IN_INPUT, "url", "NON_NULL String"},
    };
    for (size_t i = 0; i < sizeof typed / sizeof typed[0]; i++) {
        type[0] = 0;
        if (!field_type_text(&test->arena, intro, typed[i].kind, typed[i].name, type, sizeof type) ||
            strcmp(type, typed[i].type) != 0) {
            printf("  type of %s: %s\n", typed[i].name, type);
            *failed = 1;
        }
    }
    static const char *const defaults[] = {"1", "[1, # one\n 2 ]", "false", "\"No longer supported\""};
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; i++) {
        if (!table_has(&test->arena, intro->rows[GQL_IN_INPUT], 4, defaults[i])) {
            printf("  no default %s\n", defaults[i]);
            *failed = 1;
        }
    }
    static const char *const directives[] = {"skip", "include", "deprecated", "specifiedBy", "oneOf"};
    for (size_t i = 0; i < sizeof directives / sizeof directives[0]; i++)
        CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_DIRECTIVE], 1, directives[i]));
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "Range"));
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_INPUT], 1, "lo"));
    // @deprecated and @specifiedBy as the schema writes them; a value deprecated without a reason gets the default.
    uint8_t bytes[256];
    uint64_t index = 0;
    val_ref cell;
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_SCHEMA], 0, "the schema"));
    CN_CHECK(table_find(&test->arena, intro->rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "One", 0, &index));
    CN_CHECK(table_cell(&test->arena, intro->rows[GQL_IN_TYPE], index, 8, bytes, &cell) && cell.tag == FMT_TAG_TRUE);
    CN_CHECK(table_find(&test->arena, intro->rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "Range", 0, &index));
    CN_CHECK(table_cell(&test->arena, intro->rows[GQL_IN_TYPE], index, 8, bytes, &cell) && cell.tag == FMT_TAG_FALSE);
    // An input type has fields: a union has nothing to order by and is not created.
    CN_CHECK(table_find(&test->arena, intro->rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "Owner_Link", 0, &index));
    CN_CHECK(!table_find(&test->arena, intro->rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "Owner_OrderBy", 0, &index));
    CN_CHECK(!table_find(&test->arena, intro->rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "Owner_Input", 0, &index));
    CN_CHECK(table_find(&test->arena, intro->rows[GQL_IN_FIELD], 2, "old", 0, &index));
    CN_CHECK(table_cell(&test->arena, intro->rows[GQL_IN_FIELD], index, 5, bytes, &cell) && cell.tag == FMT_TAG_TRUE);
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_FIELD], 6, "use name"));
    CN_CHECK(table_find(&test->arena, intro->rows[GQL_IN_FIELD], 2, "name", 0, &index));
    CN_CHECK(table_cell(&test->arena, intro->rows[GQL_IN_FIELD], index, 5, bytes, &cell) && cell.tag == FMT_TAG_FALSE);
    CN_CHECK(table_find(&test->arena, intro->rows[GQL_IN_ENUM], 1, "GREEN", 0, &index));
    CN_CHECK(table_cell(&test->arena, intro->rows[GQL_IN_ENUM], index, 3, bytes, &cell) && cell.tag == FMT_TAG_TRUE);
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_ENUM], 4, "No longer supported"));
    CN_CHECK(table_has(&test->arena, intro->rows[GQL_IN_TYPE], 5, "https://u"));
}

/* The kinds of type whose rows have the list in field index of the first root field, as "OBJECT INTERFACE". */
static bool guard_kinds(struct plan_arena *arena, plan_ref root, uint64_t index, char *out, size_t cap)
{
    struct plan_node node;
    struct plan_construct_tree params;
    struct plan_tree_field field;
    struct plan_expr expr;
    plan_ref ref = 0;
    uint64_t count = 0;
    size_t used = 0;
    out[0] = 0;
    if (plan_arena_read(arena, root, &node, sizeof node) != CN_OK ||
        plan_arena_read(arena, node.params, &params, sizeof params) != CN_OK ||
        plan_list_get(arena, params.fields, 0, &ref) != CN_OK ||
        plan_arena_read(arena, ref, &field, sizeof field) != CN_OK ||
        plan_list_get(arena, field.children, index, &ref) != CN_OK ||
        plan_arena_read(arena, ref, &field, sizeof field) != CN_OK ||
        plan_arena_read(arena, field.value, &expr, sizeof expr) != CN_OK || expr.kind != PLAN_EXPR_CASE ||
        plan_list_get(arena, expr.children, 0, &ref) != CN_OK ||
        plan_arena_read(arena, ref, &expr, sizeof expr) != CN_OK || expr.kind != PLAN_EXPR_IN ||
        plan_list_get(arena, expr.children, 1, &ref) != CN_OK ||
        plan_arena_read(arena, ref, &expr, sizeof expr) != CN_OK ||
        plan_list_count(arena, expr.children, &count) != CN_OK)
        return false;
    for (uint64_t i = 0; i < count; i++) {
        struct plan_expr item;
        uint8_t bytes[64];
        val_ref value;
        if (plan_list_get(arena, expr.children, i, &ref) != CN_OK ||
            plan_arena_read(arena, ref, &item, sizeof item) != CN_OK || item.kind != PLAN_EXPR_CONST || item.aux > 64 ||
            plan_arena_read(arena, item.arg, bytes, (uint32_t)item.aux) != CN_OK)
            return false;
        base_cursor input = {bytes, bytes + item.aux};
        if (!val_decode(&input, &value) || value.tag != FMT_TAG_STRING) return false;
        used += (size_t)snprintf(out + used, cap - used, "%s%.*s", i > 0 ? " " : "", (int)value.u.s.len,
                                 (const char *)value.u.s.ptr);
    }
    return true;
}

static void intro_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024];
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK);
    for (size_t i = 0; i < sizeof intro_cases / sizeof intro_cases[0]; i++) {
        shape[0] = tree[0] = 0;
        cn_status status = lower_text(test, &model, intro_cases[i].text, shape, tree, sizeof shape);
        if (status != CN_OK || strcmp(shape, intro_cases[i].shape) != 0 || strcmp(tree, intro_cases[i].tree) != 0) {
            printf("  case %zu status %u %s\n  got:  %s | %s\n  want: %s | %s\n", i, status, test->base.error.message,
                   shape, tree, intro_cases[i].shape, intro_cases[i].tree);
            *failed = 1;
        }
    }
    // A list of __Type is null on the kinds of type that do not have it.
    static const char *const kinds[] = {"OBJECT INTERFACE", "INTERFACE UNION", "ENUM", "INPUT_OBJECT"};
    static char kind_text[64];
    CN_CHECK(lower_text(test, &model, intro_cases[2].text, shape, tree, sizeof shape) == CN_OK);
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (!guard_kinds(&test->arena, tree_root, i, kind_text, sizeof kind_text) || strcmp(kind_text, kinds[i]) != 0) {
            printf("  list %zu applies to %s\n", i, kind_text);
            *failed = 1;
        }
    }
    static const char *const types[] = {"Person",           "Movie",        "Query",          "Mutation",
                                        "Person_Where",     "Person_Input", "Person_OrderBy", "Person_Link",
                                        "Movie_ListFilter", "StringFilter", "__Type",         "__DirectiveLocation"};
    for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) {
        if (!table_has(&test->arena, lower.intro.rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, types[i])) {
            printf("  no type %s\n", types[i]);
            *failed = 1;
        }
    }
    static const char *const fields[] = {"person", "personById", "createPerson", "deleteMovie", "knows", "_cursor"};
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        if (!table_has(&test->arena, lower.intro.rows[GQL_IN_FIELD], 2, fields[i])) {
            printf("  no field %s\n", fields[i]);
            *failed = 1;
        }
    }
    static const char *const inputs[] = {"where", "orderBy", "set", "connect", "some", "and", "startsWith", "if"};
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        if (!table_has(&test->arena, lower.intro.rows[GQL_IN_INPUT], 1, inputs[i])) {
            printf("  no input field %s\n", inputs[i]);
            *failed = 1;
        }
    }
    CN_CHECK(table_has(&test->arena, lower.intro.rows[GQL_IN_ENUM], 1, "INPUT_OBJECT"));
    CN_CHECK(!table_has(&test->arena, lower.intro.rows[GQL_IN_TYPE], GQL_INTRO_TYPE_NAME, "Person_Filter"));
    intro_spec(test, failed);
}

CN_TEST(u_graphql_introspection)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, intro_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_graphql_lower_shapes)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, lower_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static const struct refusal refusals[] = {
    {"{ person { nam } }", CN_ERR_SEMANTIC, "Cannot query field \"nam\" on type \"Person\"."},
    {"{ person { name { x } } }", CN_ERR_SEMANTIC, "must not have a selection"},
    {"{ person }", CN_ERR_SEMANTIC, "must have a selection of subfields"},
    {"{ person { ...G } } fragment G on Person { ...G }", CN_ERR_SEMANTIC,
     "Cannot spread fragment \"G\" within itself."},
    {"{ person { ...G } } fragment G on Person { knows { ...H } } fragment H on Person { ...G }", CN_ERR_SEMANTIC,
     "Cannot spread fragment \"G\" within itself."},
    {"{ person { ...H } }", CN_ERR_SEMANTIC, "Unknown fragment \"H\"."},
    {"{ person { ... on Movie { title } } }", CN_ERR_SEMANTIC, "can never be of type \"Movie\""},
    {"{ person(after: \"x\") { name } }", CN_ERR_UNSUPPORTED, "needs the function id"},
    {"{ person { _cursor } }", CN_ERR_UNSUPPORTED, "needs the function id"},
    {"{ person(limit: 1) { name } }", CN_ERR_SEMANTIC, "Unknown argument \"limit\" on field \"person\"."},
    {"{ personById(id: \"7\") { name } }", CN_ERR_UNSUPPORTED, "needs the function id"},
    {"{ personById { name } }", CN_ERR_SEMANTIC, "argument \"id\" of type \"ID!\" is required"},
    {"mutation { person { name } }", CN_ERR_SEMANTIC, "Cannot query field \"person\" on type \"Mutation\"."},
    {"mutation { createPerson { name } }", CN_ERR_SEMANTIC, "argument \"input\" is required"},
    {"mutation { updatePerson(input: {}) { name } }", CN_ERR_SEMANTIC, "Unknown argument \"input\""},
    {"mutation { createPerson(input: {id: \"1\"}) { name } }", CN_ERR_SEMANTIC, "the element id, which cannot"},
    {"mutation { createPerson(input: {knows: {disconnect: {}}}) { name } }", CN_ERR_SEMANTIC,
     "has nothing to disconnect"},
    {"mutation { updatePerson(set: {knows: {link: {}}}) { name } }", CN_ERR_SEMANTIC, "use connect or disconnect"},
    {"mutation { deletePerson { knows { name } } }", CN_ERR_SEMANTIC, "reads related nodes of a deleted node"},
    {"mutation($p: Movie_Input!) { createPerson(input: $p) { name } }", CN_ERR_SEMANTIC,
     "expecting type \"Person_Input\""},
    {"mutation($p: Person_Input) { createPerson(input: $p) { name } }", CN_ERR_SEMANTIC,
     "expecting type \"Person_Input\""},
    {"query($n: String) { person(where: {name: {eq: $m}}) { name } }", CN_ERR_SEMANTIC,
     "Variable \"$m\" is not defined."},
    {"query($v: Int) { person { name @include(if: $v) } }", CN_ERR_SEMANTIC,
     "Variable \"$v\" is used in a position expecting type \"Boolean\"."},
    {"query($v: Boolean) { person { name @skip(if: $v) } }", CN_ERR_SEMANTIC, "expecting type \"Boolean\""},
    {"query($v: String) { person(first: $v) { name } }", CN_ERR_SEMANTIC, "expecting type \"Int\""},
    {"query($v: [String]) { person(where: {name: {eq: $v}}) { name } }", CN_ERR_SEMANTIC, "expecting type \"String\""},
    {"{ person { name @include(if: $v) } }", CN_ERR_SEMANTIC, "Variable \"$v\" is not defined."},
    {"query($v: Int) { person { name } }", CN_ERR_SEMANTIC, "Variable \"$v\" is never used."},
    {"{ person { name } } fragment F on Person { name }", CN_ERR_SEMANTIC, "Fragment \"F\" is never used."},
    {"{ person { n: knows(first: 1) { name } n: knows(first: 2) { name } } }", CN_ERR_SEMANTIC,
     "conflict because they have differing arguments"},
    {"{ person { name @later } }", CN_ERR_SEMANTIC, "Unknown directive \"@later\"."},
    {"{ person { n: name n: age } }", CN_ERR_SEMANTIC, "conflict because they select different fields"},
    {"{ person(where: {knows: {all: {}}}) { name } }", CN_ERR_SEMANTIC, "use some, none or every"},
    {"{ person(where: {name: {like: \"a\"}}) { name } }", CN_ERR_SEMANTIC, "Unknown filter operator \"like\"."},
    {"{ __schema { types } }", CN_ERR_SEMANTIC, "Field \"types\" of an object type must have a selection"},
    {"{ __schema { foo { name } } }", CN_ERR_SEMANTIC, "Cannot query field \"foo\" on type \"__Schema\"."},
    {"{ __type { name } }", CN_ERR_SEMANTIC, "argument \"name\" of type \"String!\" is required"},
    {"query($n: Int!) { __type(name: $n) { name } }", CN_ERR_SEMANTIC, "expecting type \"String\""},
    {"{ __type(name: \"Person\") { kind { name } } }", CN_ERR_SEMANTIC, "must not have a selection"},
    {"{ __type(name: \"Person\") { fields(first: 1) { name } } }", CN_ERR_SEMANTIC,
     "Unknown argument \"first\" on field \"fields\"."},
    {"mutation { __schema { types { name } } }", CN_ERR_SEMANTIC,
     "Cannot query field \"__schema\" on type \"Mutation\"."},
    {"{ __types { name } }", CN_ERR_SEMANTIC, "Cannot query field \"__types\" on type \"Query\"."},
    {"{ person { __schema { types { name } } } }", CN_ERR_SEMANTIC,
     "Cannot query field \"__schema\" on type \"Person\"."},
    {"{ __schema { ... on __Type { name } } }", CN_ERR_SEMANTIC, "Unknown type \"__Type\"."},
    {"{ person(where: {age: {eq: 3000000000}}) { name } }", CN_ERR_SEMANTIC,
     "Int cannot represent non 32-bit signed integer value."},
    {"{ person(where: {age: {eq: 30.5}}) { name } }", CN_ERR_SEMANTIC, "Int cannot represent non-integer value."},
    {"{ person(where: {age: {eq: \"30\"}}) { name } }", CN_ERR_SEMANTIC, "Int cannot represent non-integer value."},
    {"{ person(where: {name: {eq: 5}}) { name } }", CN_ERR_SEMANTIC, "String cannot represent a non string value."},
    {"{ person(orderBy: {name: \"ASC\"}) { name } }", CN_ERR_SEMANTIC,
     "Enum \"SortDirection\" cannot represent non-enum value."},
    {"{ person(orderBy: {name: UP}) { name } }", CN_ERR_SEMANTIC,
     "Value \"UP\" does not exist in \"SortDirection\" enum."},
    {"{ person(first: 1, after: \"x\") { name } person(after: \"x\", first: 2) { name } }", CN_ERR_SEMANTIC,
     "conflict because they have differing arguments"},
};

/* Enum filters take the enum's own values, and the string of a variable must name one of them. */
static const char enum_sdl[] = "enum Color { RED GREEN } type Car @node { color: Color }";
static const char *const blue[] = {"'BLUE'", nullptr};
static const char *const red[] = {"'RED'", nullptr};

static void refusals_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024];
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK);
    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        cn_status status = lower_text(test, &model, refusals[i].text, shape, tree, sizeof shape);
        if (status != refusals[i].status || strstr(test->base.error.message, refusals[i].message) == nullptr ||
            test->base.error.phase != CN_PHASE_COMPILE) {
            printf("  case %zu: status %u: %s\n", i, status, test->base.error.message);
            *failed = 1;
        }
    }
    // Arguments merge whatever their order. The second field is the same field read again.
    CN_CHECK(lower_text(test, &model,
                        "{ person(first: 1, orderBy: {name: ASC}) { name } person(orderBy: {name: ASC}, first: 1) "
                        "{ age } }",
                        shape, tree, sizeof shape) == CN_OK);
    CN_CHECK(strcmp(tree, "person*@0(name@0 age@0)") == 0);
    CN_CHECK(model_of(test, enum_sdl, &model) == CN_OK);
    CN_CHECK(lower_text(test, &model, "{ car(where: {color: {eq: RED}}) { color } }", shape, tree, sizeof shape) ==
             CN_OK);
    CN_CHECK(lower_text(test, &model, "{ car(where: {color: {in: [RED, GREEN]}}) { color } }", shape, tree,
                        sizeof shape) == CN_OK);
    CN_CHECK(lower_text(test, &model, "{ car(where: {color: {eq: \"RED\"}}) { color } }", shape, tree, sizeof shape) ==
             CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "Enum \"Color\" cannot represent non-enum value.") != nullptr);
    CN_CHECK(lower_text(test, &model, "{ car(where: {color: {eq: BLUE}}) { color } }", shape, tree, sizeof shape) ==
             CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "Value \"BLUE\" does not exist in \"Color\" enum.") != nullptr);
    static const char by_color[] = "query($c: Color) { car(where: {color: {eq: $c}}) { color } }";
    values = blue;
    CN_CHECK(lower_text(test, &model, by_color, shape, tree, sizeof shape) == CN_ERR_SEMANTIC);
    CN_CHECK(strstr(test->base.error.message, "Value \"BLUE\" does not exist in \"Color\" enum.") != nullptr);
    values = red;
    CN_CHECK(lower_text(test, &model, by_color, shape, tree, sizeof shape) == CN_OK && lower.value_keyed);
    values = nullptr;
}

CN_TEST(u_graphql_lower_errors)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, refusals_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static const struct refusal schema_errors[] = {
    {"type A @node(label: \"Ab\") { x: Int } type B @node(label: \"ab\") { y: Int }", CN_ERR_SEMANTIC,
     "The types \"A\" and \"B\" give the same root field name."},
    {"type A @node { x: Int } type AById @node { y: Int }", CN_ERR_SEMANTIC, "give the same root field name"},
    {"type A { x: Int }", CN_ERR_SEMANTIC, "Object type \"A\" needs @node."},
    {"type A @node { x: B }", CN_ERR_SEMANTIC, "Unknown type \"B\"."},
    {"type A @node { x: A }", CN_ERR_SEMANTIC, "returns an object type and needs @relationship"},
    {"type A @node { x: Int @id }", CN_ERR_SEMANTIC, "@id needs a field of type ID"},
    {"type A @node { x: Int } scalar A", CN_ERR_SEMANTIC, "There can be only one type named \"A\"."},
    {"type A @node { x: A @relationship(type: \"R\", direction: UP) }", CN_ERR_SEMANTIC, "OUT or IN"},
    {"type A @node { x: Int } extend type B { y: Int }", CN_ERR_SEMANTIC, "Cannot extend \"B\""},
    {"type A @node { x: Int } extend interface A { y: Int }", CN_ERR_SEMANTIC, "Cannot extend \"A\""},
    {"type A @node { x: Int } extend type A @node(label: \"B\")", CN_ERR_SEMANTIC, "has @node twice"},
    {"extend type A { y: B } type A @node { x: Int }", CN_ERR_SEMANTIC, "Unknown type \"B\"."},
    {"type A @node { x: Int } extend type A { x: String }", CN_ERR_SEMANTIC, "There can be only one field \"A.x\"."},
    {"type A @node { and: Int }", CN_ERR_SEMANTIC, "The name of the field \"A.and\" is reserved."},
    {"input A { __x: Int }", CN_ERR_SEMANTIC, "The name of the field \"A.__x\" is reserved."},
    {"scalar __A", CN_ERR_SEMANTIC, "The name of the type \"__A\" is reserved."},
    {"enum E { P } extend enum E { P }", CN_ERR_SEMANTIC, "Enum \"E\" has a value twice."},
    {"type A @node { x: Int } union U = A | A", CN_ERR_SEMANTIC, "Union \"U\" has a member twice."},
    {"interface N { x: Int } type A implements N & N @node { x: Int }", CN_ERR_SEMANTIC,
     "implements an interface twice"},
    {"input A_Where { y: Int } type A @node { x: Int }", CN_ERR_SEMANTIC,
     "The type \"A_Where\" has the name of a type"},
    {"enum SortDirection { UP }", CN_ERR_SEMANTIC, "The type \"SortDirection\" has the name of a type"},
    {"interface N { x: Int } interface M implements N { x: Int } type A implements M @node { x: Int }", CN_ERR_SEMANTIC,
     "Type \"A\" must implement \"N\", which its interface implements."},
    {"interface N { x: [Int!] } type A implements N @node { x: [Int] }", CN_ERR_SEMANTIC,
     "must define the field \"x\" of its interface"},
    {"interface N implements N { x: Int }", CN_ERR_SEMANTIC, "Interface \"N\" implements itself."},
    {"type A @node { x: Int @propery(name: \"y\") }", CN_ERR_SEMANTIC, "Unknown directive \"@propery\"."},
    {"type A @node(lable: \"B\") { x: Int }", CN_ERR_SEMANTIC, "Unknown argument \"lable\" on directive \"@node\"."},
};

static void schema_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    for (size_t i = 0; i < sizeof schema_errors / sizeof schema_errors[0]; i++) {
        cn_status status = model_of(test, schema_errors[i].text, &model);
        if (status != schema_errors[i].status ||
            strstr(test->base.error.message, schema_errors[i].message) == nullptr) {
            printf("  case %zu: status %u: %s\n", i, status, test->base.error.message);
            *failed = 1;
        }
    }
    struct gql_mtype type;
    struct gql_mfield field;
    plan_ref ref = 0;
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, model.types, 0, &ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, ref, &type, sizeof type) == CN_OK && type.is_node && type.field_count == 5);
    struct plan_name label;
    char label_text[8] = {0};
    CN_CHECK(plan_arena_read(&test->arena, type.label, &label, sizeof label) == CN_OK && label.len == 6 &&
             !label.is_lob);
    CN_CHECK(plan_arena_read(&test->arena, label.bytes, label_text, 6) == CN_OK && strcmp(label_text, "Person") == 0);
    CN_CHECK(plan_list_get(&test->arena, type.fields, 3, &ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, ref, &field, sizeof field) == CN_OK && field.map == GQL_MAP_RELATIONSHIP);
    CN_CHECK(field.direction == PLAN_DIR_IN && field.list == 0 && field.scalar == GQL_SC_OBJECT);
    // Extensions before and after their type add fields, values and the @node label.
    CN_CHECK(model_of(test,
                      "extend type A { y: Int } type A { x: Int } extend type A @node(label: \"L\") { z: E } "
                      "enum E { P } extend enum E { Q }",
                      &model) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, model.types, 0, &ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, ref, &type, sizeof type) == CN_OK && type.is_node && type.field_count == 3);
    CN_CHECK(plan_arena_read(&test->arena, type.label, &label, sizeof label) == CN_OK && label.len == 1);
    CN_CHECK(plan_list_get(&test->arena, model.types, 1, &ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, ref, &type, sizeof type) == CN_OK && type.member_count == 2);
    // The members of an interface are node types, not the interface that implements it; a directive may be defined.
    CN_CHECK(model_of(test,
                      "directive @mine(a: Int) on OBJECT interface N { x: Int } interface M implements N { x: Int } "
                      "type A implements M & N @node @mine(a: 1) { x: Int }",
                      &model) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, model.types, 0, &ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, ref, &type, sizeof type) == CN_OK && type.member_count == 1);
}

CN_TEST(u_graphql_schema_model)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, schema_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

static cn_status record_graph(struct plan_arena *arena, const struct plan_node *node, uint64_t *graph, bool *data)
{
    *data = true;
    switch (node->op) {
    case PLAN_OP_SCAN: {
        struct plan_scan record;
        CN_TRY(plan_arena_read(arena, node->params, &record, sizeof record));
        *graph = record.graph;
        return CN_OK;
    }
    case PLAN_OP_EXPAND: {
        struct plan_expand record;
        CN_TRY(plan_arena_read(arena, node->params, &record, sizeof record));
        *graph = record.graph;
        return CN_OK;
    }
    case PLAN_OP_CREATE:
    case PLAN_OP_SET_PROPERTY: {
        struct plan_writes record;
        CN_TRY(plan_arena_read(arena, node->params, &record, sizeof record));
        *graph = record.graph;
        return CN_OK;
    }
    case PLAN_OP_DELETE: {
        struct plan_delete record;
        CN_TRY(plan_arena_read(arena, node->params, &record, sizeof record));
        *graph = record.graph;
        return CN_OK;
    }
    default: *data = false; return CN_OK;
    }
}

static cn_status graph_walk(struct plan_arena *arena, plan_ref root, uint64_t graph, uint32_t *data, uint32_t *bad)
{
    plan_ref nodes[64];
    uint32_t count = 0;
    nodes[count++] = root;
    while (count > 0) {
        plan_ref ref = nodes[--count];
        struct plan_node node;
        uint64_t record = 0;
        bool is_data = false;
        CN_TRY(plan_arena_read(arena, ref, &node, sizeof node));
        CN_TRY(record_graph(arena, &node, &record, &is_data));
        if (is_data) {
            *data += 1;
            if (record != graph) *bad += 1;
        }
        for (uint32_t i = node.child_count; i-- > 0;) {
            if (count == 64) return CN_ERR_INTERNAL;
            CN_TRY(plan_list_get(arena, node.children, i, &nodes[count++]));
        }
    }
    return CN_OK;
}

static const char *const graph_cases[] = {
    "{ person { name knows { name } } }",
    "{ person(where: {knows: {some: {age: {gt: 3}}}}) { name } }",
    "mutation { createPerson(input: {name: \"a\", knows: {connect: {name: {eq: \"b\"}}}}) { name } }",
    "mutation { updatePerson(where: {name: {eq: \"a\"}}, set: {age: 4}) { age } }",
    "mutation { deletePerson(where: {age: {lt: 1}}) { name } }",
    "mutation { updatePerson(set: {knows: {disconnect: {age: {gt: 1}}}}) { name } }",
};

static void graph_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    static char shape[1024], tree[1024];
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK);
    for (size_t i = 0; i < sizeof graph_cases / sizeof graph_cases[0]; i++) {
        uint32_t data = 0, bad = 0;
        cn_status status = lower_text(test, &model, graph_cases[i], shape, tree, sizeof shape);
        if (status == CN_OK) status = graph_walk(&test->arena, lower.root, TEST_GRAPH, &data, &bad);
        if (status != CN_OK || data == 0 || bad != 0) {
            printf("  case %zu status %u data %u bad %u: %s\n", i, status, data, bad, graph_cases[i]);
            *failed = 1;
        }
    }
}

/* Lowers n aliases of one field, { a0: person { name } a1: person { name } ... }, and returns the time it took. */
static uint64_t aliases_ns(struct plan_test *test, const struct gql_model *model, uint32_t n, cn_status *status)
{
    static char text[5000 * 32], shape[1u << 21], tree[1u << 21];
    size_t len = (size_t)snprintf(text, sizeof text, "{");
    for (uint32_t i = 0; i < n; i++) len += (size_t)snprintf(text + len, sizeof text - len, " a%u: person { name }", i);
    snprintf(text + len, sizeof text - len, " }");
    uint64_t start = os_now_monotonic_ns();
    *status = lower_text(test, model, text, shape, tree, sizeof tree);
    return os_now_monotonic_ns() - start;
}

static void large_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static struct gql_model model;
    CN_CHECK(model_of(test, sdl_text, &model) == CN_OK);
    cn_status quarter_status = CN_OK, whole_status = CN_OK;
    uint64_t quarter = aliases_ns(test, &model, 1250, &quarter_status);
    uint64_t whole = aliases_ns(test, &model, 5000, &whole_status);
    printf("  aliases: 1,250 in %llu us, 5,000 in %llu us\n", (unsigned long long)(quarter / 1000),
           (unsigned long long)(whole / 1000));
    CN_CHECK(quarter_status == CN_OK && whole_status == CN_OK);
    // Four times the aliases take about four times as long; a field merge that compares each key with every earlier
    // one would take sixteen times.
    CN_CHECK(!cn_test_timed() || whole < quarter * 8 + 50000000);
    // Selections nested 10,000 deep compile or stop at the memory limit, never on the C stack.
    enum : uint32_t { DEEP = 10000 };
    static char deep[DEEP * 10 + 32], shape[1u << 21], tree[1u << 21];
    size_t len = (size_t)snprintf(deep, sizeof deep, "{ person {");
    for (uint32_t i = 0; i < DEEP; i++) len += (size_t)snprintf(deep + len, sizeof deep - len, " knows {");
    len += (size_t)snprintf(deep + len, sizeof deep - len, " name");
    memset(deep + len, '}', DEEP + 2);
    deep[len + DEEP + 2] = 0;
    cn_status status = lower_text(test, &model, deep, shape, tree, sizeof tree);
    if (status != CN_OK && status != CN_ERR_MEMORY_LIMIT) {
        printf("  deep: status %u: %s\n", status, test->base.error.message);
        *failed = 1;
    }
}

CN_TEST(u_graphql_lower_large)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, large_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

CN_TEST(u_graphql_bound_graph)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, graph_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
