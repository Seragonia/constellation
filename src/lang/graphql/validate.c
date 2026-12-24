/* Document-wide validation that the lowering cannot do field by field: every variable used is defined and every one
 * defined is used, every fragment is used, and the arguments of fields merged under one response key agree. Trees are
 * walked with an explicit arena stack, one node per step. */
#include "gql_internal.h"

struct gql_pending {
    plan_ref below, ref;
};

static cn_status push(struct plan_arena *arena, plan_ref *stack, plan_ref ref)
{
    if (ref == 0) return CN_OK;
    struct gql_pending pending = {.below = *stack, .ref = ref};
    return plan_arena_new(arena, &pending, sizeof pending, stack);
}

static cn_status listed(struct plan_arena *arena, plan_ref list, plan_ref ref, bool *found)
{
    uint64_t count = 0;
    *found = false;
    CN_TRY(plan_list_count(arena, list, &count));
    for (uint64_t i = 0; i < count && !*found; i++) {
        plan_ref item = 0;
        CN_TRY(plan_list_get(arena, list, i, &item));
        *found = item == ref;
    }
    return CN_OK;
}

cn_status gql_fragment_named(struct gql_names *names, struct gql_parser *query, struct gql_span name, plan_ref *out)
{
    struct plan_arena *arena = query->arena;
    struct lang_scanner *scanner = query->syntax->scanner;
    struct gql_source wanted = gql_source_span(scanner, name);
    struct gql_node doc, def;
    *out = 0;
    CN_TRY(gql_node_get(arena, query->doc, &doc));
    for (plan_ref ref = doc.first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.kind != GQL_FRAGMENT_DEFINITION) continue;
        struct gql_source own = gql_source_span(scanner, def.name);
        bool equal = false;
        CN_TRY(gql_same(names, &own, &wanted, &equal));
        if (equal) *out = ref;
    }
    return CN_OK;
}

cn_status gql_variable_definition(struct gql_names *names, struct gql_parser *query, plan_ref operation,
                                  struct gql_span name, plan_ref *out)
{
    struct plan_arena *arena = query->arena;
    struct lang_scanner *scanner = query->syntax->scanner;
    struct gql_source wanted = gql_source_span(scanner, name);
    struct gql_node op_node, def;
    *out = 0;
    CN_TRY(gql_node_get(arena, operation, &op_node));
    for (plan_ref ref = op_node.first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.kind != GQL_VARIABLE_DEFINITION) continue;
        struct gql_source own = gql_source_span(scanner, def.name);
        bool equal = false;
        CN_TRY(gql_same(names, &own, &wanted, &equal));
        if (equal) {
            *out = ref;
            return CN_OK;
        }
    }
    return CN_OK;
}

/* One node of the operation being walked: variables are noted, and spreads enter their fragment once. */
static cn_status visit(struct gql_names *names, struct gql_parser *query, struct gql_check *check, plan_ref ref)
{
    struct plan_arena *arena = query->arena;
    struct lang_scanner *scanner = query->syntax->scanner;
    struct gql_node node;
    CN_TRY(gql_node_get(arena, ref, &node));
    // A definition on the stack marks the return from a fragment, including spreads under child fields.
    if (node.kind == GQL_FRAGMENT_DEFINITION) return plan_list_append(arena, &check->visited, ref);
    CN_TRY(push(arena, &check->stack, node.next));
    CN_TRY(push(arena, &check->stack, node.first));
    if (node.kind == GQL_VARIABLE) {
        plan_ref def = 0;
        CN_TRY(gql_variable_definition(names, query, check->operation, node.name, &def));
        struct gql_source name = gql_source_span(scanner, node.name);
        if (def == 0)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node.offset,
                            "Variable \"$%s\" is not defined.", &name, nullptr);
        bool seen = false;
        CN_TRY(listed(arena, check->used_variables, def, &seen));
        return seen ? CN_OK : plan_list_append(arena, &check->used_variables, def);
    }
    if (node.kind == GQL_OBJECT_FIELD) {
        const struct gql_source name = gql_source_span(scanner, node.name);
        struct gql_node other;
        for (plan_ref next = node.next; next != 0; next = other.next) {
            bool same = false;
            CN_TRY(gql_node_get(arena, next, &other));
            const struct gql_source other_name = gql_source_span(scanner, other.name);
            CN_TRY(gql_same(names, &name, &other_name, &same));
            if (same)
                return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_ARGUMENTS, other.offset,
                                "There can be only one input field named \"%s\".", &name, nullptr);
        }
    }
    if (node.kind != GQL_FRAGMENT_SPREAD) return CN_OK;
    plan_ref def = 0;
    bool seen = false;
    CN_TRY(gql_fragment_named(names, query, node.name, &def));
    struct gql_source name = gql_source_span(scanner, node.name);
    if (def == 0)
        return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, node.offset, "Unknown fragment \"%s\".", &name,
                        nullptr);
    CN_TRY(listed(arena, check->visited, def, &seen));
    if (seen) return CN_OK;
    for (plan_ref at = check->stack; at != 0;) {
        struct gql_pending pending;
        CN_TRY(plan_arena_read(arena, at, &pending, sizeof pending));
        if (pending.ref == def)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, node.offset,
                            "Cannot spread fragment \"%s\" within itself.", &name, nullptr);
        at = pending.below;
    }
    struct gql_node fragment;
    CN_TRY(gql_node_get(arena, def, &fragment));
    CN_TRY(push(arena, &check->stack, def));
    CN_TRY(listed(arena, check->used_fragments, def, &seen));
    if (!seen) CN_TRY(plan_list_append(arena, &check->used_fragments, def));
    return push(arena, &check->stack, fragment.first);
}

/* The operation's variables all used. */
static cn_status operation_done(struct gql_names *names, struct gql_parser *query, const struct gql_check *check)
{
    struct plan_arena *arena = query->arena;
    struct gql_node op_node, def;
    CN_TRY(gql_node_get(arena, check->operation, &op_node));
    for (plan_ref ref = op_node.first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.kind != GQL_VARIABLE_DEFINITION) continue;
        bool used = false;
        CN_TRY(listed(arena, check->used_variables, ref, &used));
        struct gql_source name = gql_source_span(query->syntax->scanner, def.name);
        if (!used)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, def.offset, "Variable \"$%s\" is never used.", &name,
                            nullptr);
    }
    return CN_OK;
}

static cn_status fragments_done(struct gql_names *names, struct gql_parser *query, const struct gql_check *check)
{
    struct plan_arena *arena = query->arena;
    struct gql_node doc, def;
    CN_TRY(gql_node_get(arena, query->doc, &doc));
    for (plan_ref ref = doc.first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(arena, ref, &def));
        if (def.kind != GQL_FRAGMENT_DEFINITION) continue;
        bool used = false;
        CN_TRY(listed(arena, check->used_fragments, ref, &used));
        struct gql_source name = gql_source_span(query->syntax->scanner, def.name);
        if (!used)
            return gql_fail(names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, def.offset, "Fragment \"%s\" is never used.", &name,
                            nullptr);
    }
    return CN_OK;
}

cn_status gql_check_step(struct gql_names *names, struct gql_parser *query, struct gql_check *check, bool *done)
{
    struct plan_arena *arena = query->arena;
    *done = false;
    if (check->stack != 0) {
        struct gql_pending pending;
        CN_TRY(plan_arena_read(arena, check->stack, &pending, sizeof pending));
        check->stack = pending.below;
        return visit(names, query, check, pending.ref);
    }
    if (check->operation != 0) {
        CN_TRY(operation_done(names, query, check));
        check->operation = 0;
        return CN_OK;
    }
    struct gql_node node;
    if (check->next == 0 && !check->started) {
        CN_TRY(gql_node_get(arena, query->doc, &node));
        check->next = node.first;
        check->started = true;
    }
    while (check->next != 0) {
        plan_ref ref = check->next;
        CN_TRY(gql_node_get(arena, ref, &node));
        check->next = node.next;
        if (node.kind != GQL_OPERATION) continue;
        *check = (struct gql_check){
            .next = check->next, .operation = ref, .used_fragments = check->used_fragments, .started = true};
        return push(arena, &check->stack, node.first);
    }
    *done = true;
    return fragments_done(names, query, check);
}

/* Whether two values are written alike: the same kinds, texts and children, in order. */
static cn_status same_value(struct gql_names *names, struct gql_parser *query, plan_ref lhs, plan_ref rhs, bool *same)
{
    struct plan_arena *arena = query->arena;
    struct lang_scanner *scanner = query->syntax->scanner;
    plan_ref left = 0, right = 0;
    CN_TRY(push(arena, &left, lhs));
    CN_TRY(push(arena, &right, rhs));
    *same = true;
    while (*same && left != 0) {
        struct gql_pending lpend, rpend;
        struct gql_node lnode, rnode;
        CN_TRY(plan_arena_read(arena, left, &lpend, sizeof lpend));
        CN_TRY(plan_arena_read(arena, right, &rpend, sizeof rpend));
        left = lpend.below;
        right = rpend.below;
        CN_TRY(gql_node_get(arena, lpend.ref, &lnode));
        CN_TRY(gql_node_get(arena, rpend.ref, &rnode));
        if (lnode.written != 0) CN_TRY(gql_node_get(arena, lnode.written, &lnode));
        if (rnode.written != 0) CN_TRY(gql_node_get(arena, rnode.written, &rnode));
        struct gql_source ltext = gql_source_span(scanner, lnode.name), rtext = gql_source_span(scanner, rnode.name);
        *same = lnode.kind == rnode.kind && lnode.flags == rnode.flags && lnode.child_count == rnode.child_count;
        if (*same) CN_TRY(gql_same(names, &ltext, &rtext, same));
        if (!*same || lnode.first == 0) continue;
        CN_TRY(push(arena, &left, lnode.first));
        CN_TRY(push(arena, &right, rnode.first));
        CN_TRY(gql_node_get(arena, lnode.first, &lnode));
        CN_TRY(gql_node_get(arena, rnode.first, &rnode));
        // The siblings of the first child follow through their own next links below.
        for (plan_ref lref = lnode.next, rref = rnode.next; lref != 0; lref = lnode.next, rref = rnode.next) {
            CN_TRY(push(arena, &left, lref));
            CN_TRY(push(arena, &right, rref));
            CN_TRY(gql_node_get(arena, lref, &lnode));
            CN_TRY(gql_node_get(arena, rref, &rnode));
        }
    }
    return CN_OK;
}

cn_status gql_same_arguments(struct gql_names *names, struct gql_parser *query, plan_ref lhs_field, plan_ref rhs_field,
                             bool *same)
{
    struct plan_arena *arena = query->arena;
    struct lang_scanner *scanner = query->syntax->scanner;
    struct gql_node lfield, rfield, larg, rarg;
    uint64_t lcount = 0, rcount = 0;
    CN_TRY(gql_node_get(arena, lhs_field, &lfield));
    CN_TRY(gql_node_get(arena, rhs_field, &rfield));
    for (plan_ref ref = rfield.first; ref != 0; ref = rarg.next) {
        CN_TRY(gql_node_get(arena, ref, &rarg));
        rcount += rarg.kind == GQL_ARGUMENT;
    }
    *same = true;
    for (plan_ref ref = lfield.first; ref != 0 && *same; ref = larg.next) {
        CN_TRY(gql_node_get(arena, ref, &larg));
        if (larg.kind != GQL_ARGUMENT) continue;
        lcount++;
        struct gql_source name = gql_source_span(scanner, larg.name);
        bool found = false;
        for (plan_ref other = rfield.first; other != 0 && !found; other = rarg.next) {
            CN_TRY(gql_node_get(arena, other, &rarg));
            struct gql_source other_name = gql_source_span(scanner, rarg.name);
            if (rarg.kind == GQL_ARGUMENT) CN_TRY(gql_same(names, &name, &other_name, &found));
        }
        *same = found;
        if (found) CN_TRY(same_value(names, query, larg.first, rarg.first, same));
    }
    if (*same) *same = lcount == rcount;
    return CN_OK;
}
