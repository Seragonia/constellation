/* Gremlin check phase: every method call is checked, argument by argument, against the grammar's alternatives for its
 * place (source, spawn, step, predicate, terminal), together with TinkerPop's construction-time errors. A work stack in
 * the arena replaces recursion into nested traversals, collections and predicates. */
#include "gremlin_internal.h"

#include <stdio.h>
#include <string.h>

#define BIT(kind) (UINT64_C(1) << GREMLIN_SLOT_##kind)

enum : uint64_t {
    MASK_GENERIC = BIT(GENERIC_LITERAL) | BIT(GENERIC_LITERAL_VARARGS) | BIT(GENERIC_ARGUMENT) |
        BIT(GENERIC_ARGUMENT_VARARGS) | BIT(WITH_VALUE),
    MASK_VARIABLE = BIT(GENERIC_ARGUMENT) | BIT(GENERIC_ARGUMENT_VARARGS) | BIT(GENERIC_MAP_ARGUMENT) |
        BIT(GENERIC_MAP_NULLABLE_ARGUMENT) | BIT(INTEGER_ARGUMENT) | BIT(STRING_ARGUMENT) |
        BIT(STRING_NULLABLE_ARGUMENT) | BIT(STRING_NULLABLE_ARGUMENT_VARARGS),
    MASK_CLASS = BIT(CLASS_TYPE) | BIT(CLASS_TYPE_LIST) | BIT(TRAVERSAL_STRATEGY) | BIT(TRAVERSAL_STRATEGY_VARARGS),
    MASK_STRATEGY = BIT(TRAVERSAL_STRATEGY) | BIT(TRAVERSAL_STRATEGY_VARARGS),
    MASK_NULLABLE = BIT(STRING_NULLABLE_LITERAL) | BIT(STRING_NULLABLE_ARGUMENT) |
        BIT(STRING_NULLABLE_LITERAL_VARARGS) | BIT(STRING_NULLABLE_ARGUMENT_VARARGS),
    MASK_STRING = MASK_NULLABLE | BIT(STRING_LITERAL) | BIT(STRING_ARGUMENT) | BIT(WITH_KEY) | MASK_GENERIC,
    MASK_NULL = MASK_NULLABLE | BIT(GENERIC_MAP_NULLABLE_ARGUMENT) | MASK_GENERIC,
    MASK_INTEGER = BIT(INTEGER_LITERAL) | BIT(INTEGER_ARGUMENT) | BIT(NUMERIC_LITERAL) | MASK_GENERIC,
    MASK_NUMBER = BIT(NUMERIC_LITERAL) | MASK_GENERIC,
    MASK_BOOLEAN = BIT(BOOLEAN_LITERAL) | MASK_GENERIC,
    MASK_MAP = BIT(GENERIC_MAP_ARGUMENT) | BIT(GENERIC_MAP_NULLABLE_ARGUMENT) | MASK_GENERIC,
    MASK_NESTED = BIT(NESTED_TRAVERSAL) | BIT(NESTED_TRAVERSAL_LIST) | MASK_GENERIC,
    MASK_MULTI = BIT(GENERIC_LITERAL_VARARGS) | BIT(GENERIC_ARGUMENT_VARARGS) | BIT(STRING_NULLABLE_LITERAL_VARARGS) |
        BIT(STRING_NULLABLE_ARGUMENT_VARARGS) | BIT(TRAVERSAL_STRATEGY_VARARGS) | BIT(CLASS_TYPE_LIST) |
        BIT(NESTED_TRAVERSAL_LIST),
};

static const uint64_t enum_masks[] = {
    [GREMLIN_ENUM_T] = BIT(TRAVERSAL_T) | BIT(TRAVERSAL_FUNCTION) | MASK_GENERIC,
    [GREMLIN_ENUM_SCOPE] = BIT(TRAVERSAL_SCOPE),
    [GREMLIN_ENUM_BARRIER] = BIT(TRAVERSAL_SACK_METHOD),
    [GREMLIN_ENUM_MERGE] = BIT(TRAVERSAL_MERGE) | MASK_GENERIC,
    [GREMLIN_ENUM_ORDER] = BIT(TRAVERSAL_ORDER) | BIT(TRAVERSAL_COMPARATOR),
    [GREMLIN_ENUM_DIRECTION] = BIT(TRAVERSAL_DIRECTION) | MASK_GENERIC,
    [GREMLIN_ENUM_CARDINALITY] = BIT(TRAVERSAL_CARDINALITY) | MASK_GENERIC,
    [GREMLIN_ENUM_COLUMN] = BIT(TRAVERSAL_COLUMN) | BIT(TRAVERSAL_FUNCTION),
    [GREMLIN_ENUM_POP] = BIT(TRAVERSAL_POP),
    [GREMLIN_ENUM_OPERATOR] = BIT(TRAVERSAL_BI_FUNCTION),
    [GREMLIN_ENUM_PICK] = MASK_GENERIC,
    [GREMLIN_ENUM_DT] = BIT(TRAVERSAL_DT) | MASK_GENERIC,
    [GREMLIN_ENUM_GTYPE] = BIT(TRAVERSAL_GTYPE) | MASK_GENERIC,
    [GREMLIN_ENUM_WITH_KEY] = BIT(WITH_KEY),
    [GREMLIN_ENUM_WITH_VALUE] = BIT(WITH_VALUE),
    [GREMLIN_ENUM_IO_VALUE] = BIT(WITH_VALUE),
};

/* What needs checking in a value below its own node. */
enum deep_kind : uint8_t {
    DEEP_NONE = 0,
    DEEP_CHAIN,
    DEEP_PREDICATE,
    DEEP_TERMINATED,
    DEEP_ELEMENTS,
    DEEP_MAP,
    DEEP_CONFIGURATIONS,
    DEEP_VALUE,
};

/* A value's shape: the slot kinds that it satisfies, and its deep check. */
struct value_class {
    uint64_t mask;
    uint8_t deep;
    uint8_t enum_group; /* for an enum, its first group */
    uint8_t pad[6];
};

uint32_t gremlin_keyword_families(uint16_t keyword)
{
    uint32_t families = 0;
    for (uint32_t i = 0; i < GREMLIN_ALT_COUNT; i++)
        if (gremlin_alts[i].keyword == keyword) families |= 1u << gremlin_alts[i].family;
    return families;
}

static bool has_family(uint16_t keyword, uint8_t family)
{
    return keyword != 0 && (gremlin_keyword_families(keyword) & (1u << family)) != 0;
}

cn_status gremlin_text(struct lang_parser *parser, uint64_t offset, uint64_t len, char *out, uint32_t cap)
{
    uint32_t want = len < cap - 1 ? (uint32_t)len : cap - 1, n = 0;
    CN_TRY(lang_scan_read(parser->scanner, offset, (uint8_t *)out, want, &n));
    out[n] = '\0';
    return CN_OK;
}

static cn_status node_child(struct plan_arena *arena, const struct lang_ast *ast, uint64_t index, plan_ref *out)
{
    return plan_list_get(arena, ast->children, index, out);
}

static cn_status node_count(struct plan_arena *arena, const struct lang_ast *ast, uint64_t *out)
{
    *out = 0;
    if (ast->children == 0) return CN_OK;
    return plan_list_count(arena, ast->children, out);
}

static cn_status work_push(struct plan_arena *arena, struct gremlin_state *state, plan_ref node, uint8_t want)
{
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(arena, sizeof(struct gremlin_work), &ref));
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(arena, ref, &ptr));
    *(struct gremlin_work *)ptr = (struct gremlin_work){.node = node, .below = state->work, .want = want};
    plan_arena_unpin(arena, ref);
    state->work = ref;
    return CN_OK;
}

static cn_status error_at(struct lang_parser *parser, cn_status code, uint32_t detail, uint64_t pos,
                          const char *message)
{
    uint8_t diag = code == CN_ERR_SYNTAX        ? CN_DIAG_SYNTAX
                   : code == CN_ERR_UNSUPPORTED ? CN_DIAG_UNSUPPORTED
                                                : CN_DIAG_OTHER;
    return gremlin_error(parser, code, detail, diag, pos, message);
}

/* An error that names the call: "<format with %s the call's name>". */
static cn_status call_error(struct lang_parser *parser, cn_status code, uint32_t detail, const struct lang_ast *call,
                            const char *format)
{
    char name[65], message[192];
    CN_TRY(gremlin_text(parser, call->offset, call->len, name, sizeof name));
    (void)snprintf(message, sizeof message, format, name);
    return error_at(parser, code, detail, call->offset, message);
}

/* The calls of the chain that ends at last, root first, as an arena list; *count is its length. */
static cn_status chain_list(struct plan_arena *arena, plan_ref last, plan_ref *list, uint64_t *count)
{
    plan_ref reversed = 0;
    uint64_t n = 0;
    for (plan_ref ref = last; ref != 0; n++) {
        CN_TRY(plan_list_append(arena, &reversed, ref));
        struct lang_ast ast;
        CN_TRY(gremlin_ast_get(arena, ref, &ast));
        ref = 0;
        if (ast.kind == GREMLIN_AST_CALL) CN_TRY(node_child(arena, &ast, 0, &ref));
    }
    *list = 0;
    for (uint64_t i = n; i > 0; i--) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(arena, reversed, i - 1, &ref));
        CN_TRY(plan_list_append(arena, list, ref));
    }
    *count = n;
    return CN_OK;
}

static cn_status chain_root(struct plan_arena *arena, plan_ref last, plan_ref *root, uint64_t *length)
{
    *length = 0;
    for (plan_ref ref = last; ref != 0; (*length)++) {
        *root = ref;
        struct lang_ast ast;
        CN_TRY(gremlin_ast_get(arena, ref, &ast));
        ref = 0;
        if (ast.kind == GREMLIN_AST_CALL) CN_TRY(node_child(arena, &ast, 0, &ref));
    }
    return CN_OK;
}

static bool is_bare(const struct lang_ast *ast)
{
    return ast->kind == GREMLIN_AST_CALL && (ast->flags & GREMLIN_CALL_PARENS) == 0;
}

static bool is_text_predicate(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_STARTINGWITH:
    case GREMLIN_KW_NOTSTARTINGWITH:
    case GREMLIN_KW_ENDINGWITH:
    case GREMLIN_KW_NOTENDINGWITH:
    case GREMLIN_KW_CONTAINING:
    case GREMLIN_KW_NOTCONTAINING:
    case GREMLIN_KW_REGEX:
    case GREMLIN_KW_NOTREGEX: return true;
    default: return false;
    }
}

/* Whether the chain at last is a predicate: P.x(...), TextP.x(...) or a predicate word; not(...) is a predicate when
 * its own argument is one. */
static cn_status is_predicate(struct plan_arena *arena, plan_ref last, bool *out)
{
    *out = false;
    for (plan_ref ref = last; ref != 0;) {
        plan_ref root = 0;
        uint64_t length = 0;
        CN_TRY(chain_root(arena, ref, &root, &length));
        struct lang_ast ast;
        CN_TRY(gremlin_ast_get(arena, root, &ast));
        if (ast.op == GREMLIN_KW_P || ast.op == GREMLIN_KW_TEXTP) {
            *out = is_bare(&ast) && length >= 2;
            return CN_OK;
        }
        if ((ast.flags & GREMLIN_CALL_PARENS) == 0) return CN_OK;
        bool predicate = has_family(ast.op, GREMLIN_FAMILY_PREDICATE);
        if (!predicate || !has_family(ast.op, GREMLIN_FAMILY_STEP)) {
            *out = predicate;
            return CN_OK;
        }
        uint64_t count = 0;
        CN_TRY(node_count(arena, &ast, &count));
        ref = 0;
        if (count == 2) CN_TRY(node_child(arena, &ast, 1, &ref));
    }
    return CN_OK;
}

/* The enum rows that a bare word or Class.member spells; a member that takes a value has one argument. */
static void enum_mask(const struct lang_ast *member, uint16_t class_keyword, uint64_t args, struct value_class *out)
{
    for (uint32_t i = 0; i < sizeof gremlin_enums / sizeof gremlin_enums[0]; i++) {
        const struct gremlin_enum *row = &gremlin_enums[i];
        if (row->member != member->op || row->class_keyword != class_keyword) continue;
        bool parens = (member->flags & GREMLIN_CALL_PARENS) != 0;
        if (row->takes_value ? !(parens && args == 1) : parens) continue;
        out->mask |= enum_masks[row->group];
        if (out->enum_group == 0) out->enum_group = row->group;
        if (row->takes_value) out->deep = DEEP_VALUE;
    }
}

static cn_status all_entries(struct plan_arena *arena, const struct lang_ast *ast, uint64_t from, bool *out)
{
    uint64_t count = 0;
    CN_TRY(node_count(arena, ast, &count));
    *out = true;
    for (uint64_t i = from; i < count && *out; i++) {
        plan_ref ref = 0;
        struct lang_ast child;
        CN_TRY(node_child(arena, ast, i, &ref));
        CN_TRY(gremlin_ast_get(arena, ref, &child));
        *out = child.kind == GREMLIN_AST_ENTRY;
    }
    return CN_OK;
}

static uint16_t literal_kind(const struct lang_ast *ast)
{
    return (uint16_t)(ast->token >> 16);
}

/* A single call with no receiver. */
static cn_status classify_word(struct plan_arena *arena, const struct lang_ast *ast, struct value_class *out)
{
    uint64_t count = 0;
    CN_TRY(node_count(arena, ast, &count));
    uint64_t args = count - 1;
    bool parens = (ast->flags & GREMLIN_CALL_PARENS) != 0;
    if (ast->flags & GREMLIN_CALL_NEW) {
        bool configs = false;
        CN_TRY(all_entries(arena, ast, 1, &configs));
        if (configs) *out = (struct value_class){.mask = MASK_STRATEGY, .deep = DEEP_CONFIGURATIONS};
        return CN_OK;
    }
    if (ast->op == 0) {
        bool configs = false;
        CN_TRY(all_entries(arena, ast, 1, &configs));
        if (!parens)
            *out = (struct value_class){.mask = MASK_VARIABLE | MASK_CLASS};
        else if (configs)
            *out = (struct value_class){.mask = MASK_STRATEGY, .deep = DEEP_CONFIGURATIONS};
        return CN_OK;
    }
    if (!parens) {
        switch (ast->op) {
        case GREMLIN_KW_NULL: out->mask = MASK_NULL; return CN_OK;
        case GREMLIN_KW_TRUE:
        case GREMLIN_KW_FALSE: out->mask = MASK_BOOLEAN; return CN_OK;
        case GREMLIN_KW_NAN:
        case GREMLIN_KW_INFINITY: out->mask = MASK_NUMBER; return CN_OK;
        default: enum_mask(ast, 0, args, out); return CN_OK;
        }
    }
    if (ast->op == GREMLIN_KW_DATETIME || ast->op == GREMLIN_KW_DATETIMEC || ast->op == GREMLIN_KW_UUID) {
        bool string = args == 0;
        if (args == 1) {
            plan_ref ref = 0;
            struct lang_ast arg;
            CN_TRY(node_child(arena, ast, 1, &ref));
            CN_TRY(gremlin_ast_get(arena, ref, &arg));
            string = arg.kind == LANG_AST_LITERAL && literal_kind(&arg) == LANG_TOK_STRING;
        }
        if (string) out->mask = ast->op == GREMLIN_KW_UUID ? MASK_GENERIC : BIT(DATE_LITERAL) | MASK_GENERIC;
        return CN_OK;
    }
    enum_mask(ast, 0, args, out);
    return CN_OK;
}

static cn_status classify(struct plan_arena *arena, plan_ref ref, struct value_class *out)
{
    *out = (struct value_class){0};
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    switch (ast.kind) {
    case LANG_AST_LITERAL:
        switch (literal_kind(&ast)) {
        case LANG_TOK_STRING: out->mask = MASK_STRING; break;
        case LANG_TOK_INTEGER: out->mask = MASK_INTEGER; break;
        default: out->mask = MASK_NUMBER; break;
        }
        return CN_OK;
    case GREMLIN_AST_SET:
    case GREMLIN_AST_RANGE:
        out->mask = MASK_GENERIC;
        out->deep = ast.kind == GREMLIN_AST_SET ? DEEP_ELEMENTS : 0;
        return CN_OK;
    case GREMLIN_AST_MAP_EMPTY: out->mask = MASK_MAP; return CN_OK;
    case GREMLIN_AST_LIST: {
        bool map = false;
        CN_TRY(all_entries(arena, &ast, 0, &map));
        *out = (struct value_class){.mask = map ? MASK_MAP : MASK_GENERIC, .deep = map ? DEEP_MAP : DEEP_ELEMENTS};
        return CN_OK;
    }
    case GREMLIN_AST_CALL: break;
    default: return CN_OK;
    }
    plan_ref root = 0;
    uint64_t length = 0;
    CN_TRY(chain_root(arena, ref, &root, &length));
    struct lang_ast first;
    CN_TRY(gremlin_ast_get(arena, root, &first));
    if (length == 1) {
        if (!is_bare(&first) && has_family(first.op, GREMLIN_FAMILY_STEP)) {
            bool predicate = false;
            CN_TRY(is_predicate(arena, ref, &predicate));
            if (predicate)
                *out = (struct value_class){.mask = BIT(TRAVERSAL_PREDICATE), .deep = DEEP_PREDICATE};
            else
                *out = (struct value_class){.mask = MASK_NESTED, .deep = DEEP_CHAIN};
            return CN_OK;
        }
        if (!is_bare(&first) && has_family(first.op, GREMLIN_FAMILY_PREDICATE)) {
            *out = (struct value_class){.mask = BIT(TRAVERSAL_PREDICATE), .deep = DEEP_PREDICATE};
            return CN_OK;
        }
        return classify_word(arena, &first, out);
    }
    if (is_bare(&first) && first.op == GREMLIN_KW_ANON_TRAVERSAL_ROOT) {
        *out = (struct value_class){.mask = MASK_NESTED, .deep = DEEP_CHAIN};
        return CN_OK;
    }
    if (is_bare(&first) && first.op == GREMLIN_KW_TRAVERSAL_ROOT) {
        *out = (struct value_class){.mask = MASK_GENERIC, .deep = DEEP_TERMINATED};
        return CN_OK;
    }
    bool predicate = false;
    CN_TRY(is_predicate(arena, ref, &predicate));
    if (predicate) {
        *out = (struct value_class){.mask = BIT(TRAVERSAL_PREDICATE), .deep = DEEP_PREDICATE};
        return CN_OK;
    }
    if (length == 2 && is_bare(&first)) {
        struct lang_ast member;
        uint64_t count = 0;
        CN_TRY(gremlin_ast_get(arena, ref, &member));
        CN_TRY(node_count(arena, &member, &count));
        enum_mask(&member, first.op, count - 1, out);
        if (out->mask != 0) return CN_OK;
    }
    if (!is_bare(&first) && has_family(first.op, GREMLIN_FAMILY_STEP))
        *out = (struct value_class){.mask = MASK_NESTED, .deep = DEEP_CHAIN};
    return CN_OK;
}

/* Queues the checks below the node of one argument. */
static cn_status push_deep(struct plan_arena *arena, struct gremlin_state *state, plan_ref ref, uint8_t deep)
{
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    uint64_t count = 0;
    switch (deep) {
    case DEEP_CHAIN: return work_push(arena, state, ref, GREMLIN_WANT_CHAIN_STEPS);
    case DEEP_PREDICATE: return work_push(arena, state, ref, GREMLIN_WANT_PREDICATE);
    case DEEP_TERMINATED: return work_push(arena, state, ref, GREMLIN_WANT_TERMINATED);
    case DEEP_VALUE: {
        plan_ref value = 0;
        CN_TRY(node_child(arena, &ast, 1, &value));
        return work_push(arena, state, value, GREMLIN_SLOT_GENERIC_LITERAL);
    }
    case DEEP_ELEMENTS:
    case DEEP_MAP:
    case DEEP_CONFIGURATIONS: {
        CN_TRY(node_count(arena, &ast, &count));
        uint64_t from = deep == DEEP_CONFIGURATIONS ? 1 : 0;
        for (uint64_t i = count; i > from; i--) {
            plan_ref child = 0;
            CN_TRY(node_child(arena, &ast, i - 1, &child));
            uint8_t want = deep == DEEP_ELEMENTS ? GREMLIN_SLOT_GENERIC_LITERAL
                           : deep == DEEP_MAP    ? GREMLIN_WANT_MAP_KEY
                                                 : GREMLIN_WANT_CONFIGURATION;
            CN_TRY(work_push(arena, state, child, want));
        }
        return CN_OK;
    }
    default: return CN_OK;
    }
}

/* Whether the arguments fit the alternative: one for each fixed slot, any number for a last multi slot, and at most one
 * for a last optional slot. */
static cn_status alt_fits(struct plan_arena *arena, const struct lang_ast *call, uint64_t args, uint32_t alt, bool *out)
{
    const struct gremlin_alt *form = &gremlin_alts[alt];
    *out = false;
    uint32_t fixed = form->slot_count;
    bool open_end = false;
    if (fixed > 0) {
        uint8_t last = gremlin_slots[form->slot_start + fixed - 1];
        bool multi = (gremlin_slot_bit(last) & MASK_MULTI) != 0;
        if (multi || (last & GREMLIN_SLOT_OPTIONAL)) {
            fixed--;
            open_end = true;
        }
        if (multi ? false : (last & GREMLIN_SLOT_OPTIONAL) && args > fixed + 1) return CN_OK;
    }
    if (args < fixed || (!open_end && args != fixed)) return CN_OK;
    for (uint64_t i = 0; i < args; i++) {
        uint8_t slot = gremlin_slots[form->slot_start + (i < fixed ? i : fixed)];
        plan_ref ref = 0;
        CN_TRY(node_child(arena, call, i + 1, &ref));
        struct value_class value;
        CN_TRY(classify(arena, ref, &value));
        if ((value.mask & gremlin_slot_bit(slot)) == 0) return CN_OK;
    }
    *out = true;
    return CN_OK;
}

static const char *family_noun(uint8_t family)
{
    switch (family) {
    case GREMLIN_FAMILY_SOURCE: return "%s() is not a traversal source method";
    case GREMLIN_FAMILY_SPAWN: return "%s() cannot start a traversal";
    case GREMLIN_FAMILY_PREDICATE: return "%s() is not a predicate";
    case GREMLIN_FAMILY_TERMINAL: return "%s() is not a terminal method";
    default: return "%s() is not a traversal step";
    }
}

/* Matches one method call against its family's alternatives and queues the deep checks of its arguments. */
static cn_status match_call(struct lang_parser *parser, struct gremlin_state *state, plan_ref ref, uint8_t family)
{
    struct plan_arena *arena = parser->arena;
    struct lang_ast call;
    CN_TRY(gremlin_ast_get(arena, ref, &call));
    if (call.kind != GREMLIN_AST_CALL)
        return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, call.offset, "expected a method call");
    if ((call.flags & GREMLIN_CALL_PARENS) == 0)
        return call_error(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, &call, "expected '(' after %s");
    uint64_t count = 0;
    CN_TRY(node_count(arena, &call, &count));
    uint64_t args = count - 1;
    bool named = false;
    for (uint32_t alt = 0; alt < GREMLIN_ALT_COUNT; alt++) {
        if (gremlin_alts[alt].keyword != call.op || gremlin_alts[alt].family != family) continue;
        named = true;
        bool fits = false;
        CN_TRY(alt_fits(arena, &call, args, alt, &fits));
        if (!fits) continue;
        call.flags = (call.flags & ((1u << GREMLIN_ALT_SHIFT) - 1)) | (alt + 1) << GREMLIN_ALT_SHIFT;
        CN_TRY(gremlin_ast_put(arena, ref, &call));
        bool repeat = call.op == GREMLIN_KW_REPEAT;
        for (uint64_t i = args; i > 0; i--) {
            plan_ref arg = 0;
            CN_TRY(node_child(arena, &call, i, &arg));
            struct value_class value;
            CN_TRY(classify(arena, arg, &value));
            if (repeat && value.deep == DEEP_CHAIN)
                CN_TRY(work_push(arena, state, arg, GREMLIN_WANT_REPEAT_BODY));
            else
                CN_TRY(push_deep(arena, state, arg, value.deep));
        }
        return CN_OK;
    }
    return call_error(parser, CN_ERR_SYNTAX, GREMLIN_DETAIL_ARGUMENTS, &call,
                      named ? "%s() does not take these arguments" : family_noun(family));
}

static bool is_mutating(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_ADDV:
    case GREMLIN_KW_ADDE:
    case GREMLIN_KW_PROPERTY:
    case GREMLIN_KW_DROP:
    case GREMLIN_KW_MERGEV:
    case GREMLIN_KW_MERGEE: return true;
    default: return false;
    }
}

static bool is_vertex_step(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_OUT:
    case GREMLIN_KW_IN:
    case GREMLIN_KW_BOTH:
    case GREMLIN_KW_OUTE:
    case GREMLIN_KW_INE:
    case GREMLIN_KW_BOTHE: return true;
    default: return false;
    }
}

static bool is_repeat_modulator(uint16_t keyword)
{
    return keyword == GREMLIN_KW_EMIT || keyword == GREMLIN_KW_UNTIL || keyword == GREMLIN_KW_TIMES;
}

/* TinkerPop's step name in "<name> step can only have one by modulator"; null for a step that takes several. */
static const char *single_by_step(uint16_t keyword)
{
    switch (keyword) {
    case GREMLIN_KW_DEDUP: return "Dedup";
    case GREMLIN_KW_GROUPCOUNT: return "GroupCount";
    case GREMLIN_KW_SAMPLE: return "Sample";
    case GREMLIN_KW_SACK: return "Sack";
    case GREMLIN_KW_AGGREGATE: return "Aggregate";
    case GREMLIN_KW_VALUEMAP: return "ValueMap";
    default: return nullptr;
    }
}

static const char *const numeric_gtypes[] = {"BIGDECIMAL", "BIGINT", "BYTE",   "DOUBLE", "FLOAT",
                                             "INT",        "LONG",   "NUMBER", "SHORT"};

/* asNumber() takes only a numeric type token. */
static cn_status check_as_number(struct lang_parser *parser, const struct lang_ast *call)
{
    uint64_t count = 0;
    CN_TRY(node_count(parser->arena, call, &count));
    if (count != 2) return CN_OK;
    plan_ref arg = 0;
    CN_TRY(node_child(parser->arena, call, 1, &arg));
    struct value_class value;
    CN_TRY(classify(parser->arena, arg, &value));
    if ((value.mask & BIT(TRAVERSAL_GTYPE)) == 0) return CN_OK;
    struct lang_ast member;
    CN_TRY(gremlin_ast_get(parser->arena, arg, &member));
    char name[32];
    CN_TRY(gremlin_text(parser, member.offset, member.len, name, sizeof name));
    const char *dot = strrchr(name, '.');
    char upper[32];
    size_t n = 0;
    for (const char *cursor = dot ? dot + 1 : name; *cursor != '\0' && n + 1 < sizeof upper; cursor++)
        upper[n++] = *cursor >= 'a' && *cursor <= 'z' ? (char)(*cursor - 'a' + 'A') : *cursor;
    upper[n] = '\0';
    for (size_t i = 0; i < sizeof numeric_gtypes / sizeof numeric_gtypes[0]; i++)
        if (strcmp(upper, numeric_gtypes[i]) == 0) return CN_OK;
    char message[96];
    (void)snprintf(message, sizeof message, "asNumber() requires a numeric type token, got %s", upper);
    return error_at(parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_NUMERIC_TYPE, member.offset, message);
}

/* The construction-time rules along one chain of steps: repeat() modulators, single by() modulators, Pick tokens. */
struct chain_rules {
    bool after_repeat;
    bool placeholder;
    uint64_t placeholder_pos;
    const char *by_step;
    uint32_t by_count;
    uint16_t option_owner; /* the step that following option() calls modulate */
};

static cn_status chain_rule(struct lang_parser *parser, struct gremlin_state *state, struct chain_rules *rules,
                            const struct lang_ast *call, bool repeat_body)
{
    uint16_t keyword = call->op;
    if (is_mutating(keyword)) state->query_flags |= GREMLIN_QUERY_MUTATES;
    if (keyword == GREMLIN_KW_PATH || keyword == GREMLIN_KW_SIMPLEPATH || keyword == GREMLIN_KW_CYCLICPATH ||
        keyword == GREMLIN_KW_TREE || keyword == GREMLIN_KW_OTHERV)
        state->query_flags |= GREMLIN_QUERY_PATH;
    if (keyword == GREMLIN_KW_LOOPS) state->query_flags |= GREMLIN_QUERY_LOOPS;
    if (keyword == GREMLIN_KW_WHERE) state->tag_history = 1;
    if (keyword == GREMLIN_KW_SELECT) {
        plan_ref first = 0;
        struct lang_ast arg;
        CN_TRY(node_child(parser->arena, call, 1, &first));
        CN_TRY(gremlin_ast_get(parser->arena, first, &arg));
        if (arg.op == GREMLIN_KW_ALL || arg.op == GREMLIN_KW_MIXED || arg.op == GREMLIN_KW_FIRST)
            state->tag_history = 1;
    }
    if (is_vertex_step(keyword)) {
        uint64_t count = 0;
        CN_TRY(node_count(parser->arena, call, &count));
        if (count == 1) state->query_flags |= GREMLIN_QUERY_UNLABELED;
    }
    if (repeat_body && keyword == GREMLIN_KW_INJECT)
        return error_at(parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_INJECT_IN_REPEAT, call->offset,
                        GREMLIN_MSG_INJECT_IN_REPEAT);
    if (keyword == GREMLIN_KW_ASNUMBER) CN_TRY(check_as_number(parser, call));
    if (keyword == GREMLIN_KW_OPTION && rules->option_owner == GREMLIN_KW_CHOOSE) {
        uint64_t count = 0;
        CN_TRY(node_count(parser->arena, call, &count));
        if (count == 3) {
            plan_ref token = 0;
            CN_TRY(node_child(parser->arena, call, 1, &token));
            struct value_class value;
            CN_TRY(classify(parser->arena, token, &value));
            if (value.deep == DEEP_CHAIN)
                return error_at(parser, CN_ERR_ARGUMENT, GREMLIN_DETAIL_PICK_TRAVERSAL, call->offset,
                                GREMLIN_MSG_PICK_TRAVERSAL);
        }
    }
    if (keyword == GREMLIN_KW_BY) {
        if (rules->by_step != nullptr && ++rules->by_count > 1) {
            char message[96];
            (void)snprintf(message, sizeof message, "%s step can only have one by modulator", rules->by_step);
            return error_at(parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_BY_MODULATOR, call->offset, message);
        }
        return CN_OK;
    }
    if (keyword == GREMLIN_KW_REPEAT) {
        rules->after_repeat = true;
        rules->placeholder = false;
    } else if (is_repeat_modulator(keyword)) {
        if (!rules->after_repeat && !rules->placeholder) {
            rules->placeholder = true;
            rules->placeholder_pos = call->offset;
        }
    } else {
        if (rules->placeholder)
            return error_at(parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_REPEAT_UNDEFINED, rules->placeholder_pos,
                            GREMLIN_MSG_REPEAT_UNDEFINED);
        rules->after_repeat = false;
    }
    rules->by_step = single_by_step(keyword);
    rules->by_count = 0;
    if (keyword != GREMLIN_KW_OPTION) rules->option_owner = keyword;
    return CN_OK;
}

/* Steps L[from, end) of a chain: each must match a STEP alternative, or a TERMINAL one for the last step when terminal
 * is set. */
static cn_status check_steps(struct lang_parser *parser, struct gremlin_state *state, plan_ref list, uint64_t from,
                             uint64_t end, bool terminal, bool repeat_body)
{
    struct chain_rules rules = {0};
    for (uint64_t i = from; i < end; i++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(parser->arena, list, i, &ref));
        struct lang_ast call;
        CN_TRY(gremlin_ast_get(parser->arena, ref, &call));
        bool last = i + 1 == end;
        uint8_t family = terminal && last ? GREMLIN_FAMILY_TERMINAL : GREMLIN_FAMILY_STEP;
        CN_TRY(match_call(parser, state, ref, family));
        if (family == GREMLIN_FAMILY_STEP) CN_TRY(chain_rule(parser, state, &rules, &call, repeat_body));
    }
    if (rules.placeholder)
        return error_at(parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_REPEAT_UNDEFINED, rules.placeholder_pos,
                        GREMLIN_MSG_REPEAT_UNDEFINED);
    return CN_OK;
}

static cn_status list_call(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref *ref,
                           struct lang_ast *call)
{
    CN_TRY(plan_list_get(arena, list, index, ref));
    return gremlin_ast_get(arena, *ref, call);
}

/* Notes the source's strategies that change what a query may do. */
static cn_status note_strategies(struct lang_parser *parser, struct gremlin_state *state, const struct lang_ast *call)
{
    if (call->op != GREMLIN_KW_WITHSTRATEGIES) return CN_OK;
    uint64_t count = 0;
    CN_TRY(node_count(parser->arena, call, &count));
    for (uint64_t i = 1; i < count; i++) {
        plan_ref ref = 0;
        struct lang_ast strategy;
        CN_TRY(node_child(parser->arena, call, i, &ref));
        CN_TRY(gremlin_ast_get(parser->arena, ref, &strategy));
        char name[64];
        CN_TRY(gremlin_text(parser, strategy.offset, strategy.len, name, sizeof name));
        if (strcmp(name, "ReadOnlyStrategy") == 0) state->query_flags |= GREMLIN_QUERY_READ_ONLY;
        if (strcmp(name, "VertexProgramRestrictionStrategy") == 0) state->query_flags |= GREMLIN_QUERY_NO_COMPUTER;
        if (strcmp(name, "VertexProgramStrategy") == 0) state->query_flags |= GREMLIN_QUERY_COMPUTER;
        // SubgraphStrategy may walk both() edges as otherV(), which needs the path.
        if (strcmp(name, "SubgraphStrategy") == 0) state->query_flags |= GREMLIN_QUERY_PATH;
        if (strcmp(name, "EdgeLabelVerificationStrategy") != 0) continue;
        uint64_t configs = 0;
        CN_TRY(node_count(parser->arena, &strategy, &configs));
        for (uint64_t config = 1; config < configs; config++) {
            plan_ref entry_ref = 0, key = 0, value = 0;
            struct lang_ast entry, key_ast, value_ast;
            CN_TRY(node_child(parser->arena, &strategy, config, &entry_ref));
            CN_TRY(gremlin_ast_get(parser->arena, entry_ref, &entry));
            if (entry.kind != GREMLIN_AST_ENTRY) continue;
            CN_TRY(node_child(parser->arena, &entry, 0, &key));
            CN_TRY(node_child(parser->arena, &entry, 1, &value));
            CN_TRY(gremlin_ast_get(parser->arena, key, &key_ast));
            CN_TRY(gremlin_ast_get(parser->arena, value, &value_ast));
            char key_name[32];
            CN_TRY(gremlin_text(parser, key_ast.offset, key_ast.len, key_name, sizeof key_name));
            if (strcmp(key_name, "throwException") == 0 && value_ast.op == GREMLIN_KW_TRUE)
                state->query_flags |= GREMLIN_QUERY_EDGE_LABELS;
        }
    }
    return CN_OK;
}

/* A query or, with terminated set, a terminated traversal used as a value. */
static cn_status check_query(struct lang_parser *parser, struct gremlin_state *state, plan_ref ref, bool terminated)
{
    struct plan_arena *arena = parser->arena;
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, ref, &ast));
    if (!terminated) {
        state->query_flags = 0;
        state->query_pos = ast.offset;
        CN_TRY(work_push(arena, state, ref, GREMLIN_WANT_QUERY_END));
    }
    if (ast.kind == LANG_AST_LITERAL && literal_kind(&ast) == LANG_TOK_STRING && ast.len == 2 && !terminated)
        return CN_OK;
    if (ast.kind != GREMLIN_AST_CALL)
        return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, ast.offset,
                        "expected a traversal from g");
    plan_ref list = 0, call_ref = 0;
    uint64_t n = 0;
    CN_TRY(chain_list(arena, ref, &list, &n));
    struct lang_ast call;
    while (!terminated && n > 1) {
        CN_TRY(list_call(arena, list, n - 1, &call_ref, &call));
        uint64_t count = 0;
        CN_TRY(node_count(arena, &call, &count));
        if (call.op != GREMLIN_KW_TOSTRING || (call.flags & GREMLIN_CALL_PARENS) == 0 || count != 1) break;
        n--;
    }
    CN_TRY(list_call(arena, list, 0, &call_ref, &call));
    if (call.op != GREMLIN_KW_TRAVERSAL_ROOT || !is_bare(&call))
        return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, call.offset, "a traversal starts at g");
    uint64_t i = 1;
    for (; i < n; i++) {
        CN_TRY(list_call(arena, list, i, &call_ref, &call));
        if (!has_family(call.op, GREMLIN_FAMILY_SOURCE)) break;
        CN_TRY(match_call(parser, state, call_ref, GREMLIN_FAMILY_SOURCE));
        CN_TRY(note_strategies(parser, state, &call));
        if (call.op == GREMLIN_KW_WITHPATH) state->query_flags |= GREMLIN_QUERY_PATH;
    }
    if (i == n) {
        if (terminated)
            return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, ast.offset,
                            "expected a traversal that ends in a terminal method");
        return CN_OK;
    }
    if (call.op == GREMLIN_KW_TX && !terminated) {
        uint64_t count = 0;
        struct lang_ast action;
        plan_ref action_ref = 0;
        CN_TRY(node_count(arena, &call, &count));
        bool ok = (call.flags & GREMLIN_CALL_PARENS) && count == 1 && i + 2 == n;
        if (ok) {
            CN_TRY(list_call(arena, list, i + 1, &action_ref, &action));
            CN_TRY(node_count(arena, &action, &count));
            ok =
                (action.op == GREMLIN_KW_BEGIN || action.op == GREMLIN_KW_COMMIT || action.op == GREMLIN_KW_ROLLBACK) &&
                (action.flags & GREMLIN_CALL_PARENS) && count == 1;
        }
        if (!ok)
            return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, call.offset,
                            "expected tx().begin(), tx().commit() or tx().rollback()");
        return CN_OK;
    }
    CN_TRY(match_call(parser, state, call_ref, GREMLIN_FAMILY_SPAWN));
    if (is_mutating(call.op)) state->query_flags |= GREMLIN_QUERY_MUTATES;
    i++;
    bool terminal = false;
    if (i < n) {
        CN_TRY(list_call(arena, list, n - 1, &call_ref, &call));
        terminal = has_family(call.op, GREMLIN_FAMILY_TERMINAL);
    }
    if (terminated && !terminal)
        return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, ast.offset,
                        "expected a traversal that ends in a terminal method");
    return check_steps(parser, state, list, i, n, terminal, false);
}

/* An anonymous traversal: __.steps or steps. */
static cn_status check_nested(struct lang_parser *parser, struct gremlin_state *state, plan_ref ref, bool repeat_body)
{
    plan_ref list = 0, first_ref = 0;
    uint64_t n = 0;
    CN_TRY(chain_list(parser->arena, ref, &list, &n));
    struct lang_ast first;
    CN_TRY(list_call(parser->arena, list, 0, &first_ref, &first));
    uint64_t from = 0;
    if (first.op == GREMLIN_KW_ANON_TRAVERSAL_ROOT) {
        if (!is_bare(&first) || n < 2)
            return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, first.offset,
                            "expected a step after __");
        from = 1;
    }
    return check_steps(parser, state, list, from, n, false, repeat_body);
}

/* A predicate: [P. | TextP.] name(args) then .and(p), .or(p) and .negate(). */
static cn_status check_predicate(struct lang_parser *parser, struct gremlin_state *state, plan_ref ref)
{
    struct plan_arena *arena = parser->arena;
    plan_ref list = 0, call_ref = 0;
    uint64_t n = 0;
    CN_TRY(chain_list(arena, ref, &list, &n));
    struct lang_ast call;
    CN_TRY(list_call(arena, list, 0, &call_ref, &call));
    uint64_t i = 0;
    uint16_t class_keyword = 0;
    if (call.op == GREMLIN_KW_P || call.op == GREMLIN_KW_TEXTP) {
        if (!is_bare(&call) || n < 2)
            return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, call.offset, "expected a predicate");
        class_keyword = call.op;
        i = 1;
        CN_TRY(list_call(arena, list, i, &call_ref, &call));
    }
    if (class_keyword != 0 && (class_keyword == GREMLIN_KW_TEXTP) != is_text_predicate(call.op))
        return call_error(parser, CN_ERR_SYNTAX, GREMLIN_DETAIL_ARGUMENTS, &call,
                          class_keyword == GREMLIN_KW_TEXTP ? "%s() is not a TextP predicate"
                                                            : "%s() is not a P predicate");
    CN_TRY(match_call(parser, state, call_ref, GREMLIN_FAMILY_PREDICATE));
    for (i++; i < n; i++) {
        CN_TRY(list_call(arena, list, i, &call_ref, &call));
        uint64_t count = 0;
        CN_TRY(node_count(arena, &call, &count));
        bool parens = (call.flags & GREMLIN_CALL_PARENS) != 0;
        if (call.op == GREMLIN_KW_NEGATE && parens && count == 1) continue;
        if ((call.op == GREMLIN_KW_AND || call.op == GREMLIN_KW_OR) && parens && count == 2) {
            plan_ref arg = 0;
            CN_TRY(node_child(arena, &call, 1, &arg));
            struct value_class value;
            CN_TRY(classify(arena, arg, &value));
            if (value.deep == DEEP_PREDICATE) {
                CN_TRY(work_push(arena, state, arg, GREMLIN_WANT_PREDICATE));
                continue;
            }
        }
        return call_error(parser, CN_ERR_SYNTAX, GREMLIN_DETAIL_ARGUMENTS, &call, "%s() does not continue a predicate");
    }
    return CN_OK;
}

/* A value in a slot: a generic literal or argument of a collection, a map value, or the value of an enum. */
static cn_status check_value(struct lang_parser *parser, struct gremlin_state *state, plan_ref ref, uint8_t want)
{
    struct value_class value;
    CN_TRY(classify(parser->arena, ref, &value));
    if ((value.mask & gremlin_slot_bit(want)) == 0) {
        struct lang_ast ast;
        CN_TRY(gremlin_ast_get(parser->arena, ref, &ast));
        return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, ast.offset, "expected a literal value");
    }
    return push_deep(parser->arena, state, ref, value.deep);
}

/* A map key: (T), T.x, (Direction), Direction.X, a set, list or map with or without parentheses, a string, a number, or
 * a keyword or name. */
static cn_status check_map_key(struct lang_parser *parser, struct gremlin_state *state, plan_ref entry_ref)
{
    struct plan_arena *arena = parser->arena;
    struct lang_ast entry;
    CN_TRY(gremlin_ast_get(arena, entry_ref, &entry));
    plan_ref key = 0, value = 0;
    CN_TRY(node_child(arena, &entry, 0, &key));
    CN_TRY(node_child(arena, &entry, 1, &value));
    CN_TRY(work_push(arena, state, value, GREMLIN_SLOT_GENERIC_LITERAL));
    struct lang_ast ast;
    CN_TRY(gremlin_ast_get(arena, key, &ast));
    bool paren = ast.kind == GREMLIN_AST_PAREN;
    if (paren) {
        uint64_t count = 0;
        CN_TRY(node_count(arena, &ast, &count));
        if (count != 1)
            return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, ast.offset,
                            "expected one map key in parentheses");
        CN_TRY(node_child(arena, &ast, 0, &key));
        CN_TRY(gremlin_ast_get(arena, key, &ast));
    }
    struct value_class value_class;
    CN_TRY(classify(arena, key, &value_class));
    switch (ast.kind) {
    case LANG_AST_LITERAL: return CN_OK;
    case GREMLIN_AST_SET:
    case GREMLIN_AST_LIST:
    case GREMLIN_AST_MAP_EMPTY: return push_deep(arena, state, key, value_class.deep);
    case GREMLIN_AST_CALL: {
        bool t_or_direction =
            value_class.enum_group == GREMLIN_ENUM_T || value_class.enum_group == GREMLIN_ENUM_DIRECTION;
        plan_ref receiver = 0;
        CN_TRY(node_child(arena, &ast, 0, &receiver));
        bool word = is_bare(&ast) && receiver == 0 && ast.op != GREMLIN_KW_ANON_TRAVERSAL_ROOT;
        if (paren ? t_or_direction : word || (t_or_direction && receiver != 0)) return CN_OK;
        break;
    }
    default: break;
    }
    return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, ast.offset, "expected a map key");
}

/* name : genericArgument of a strategy. */
static cn_status check_configuration(struct lang_parser *parser, struct gremlin_state *state, plan_ref ref)
{
    struct lang_ast entry, key;
    CN_TRY(gremlin_ast_get(parser->arena, ref, &entry));
    plan_ref key_ref = 0, value = 0;
    CN_TRY(node_child(parser->arena, &entry, 0, &key_ref));
    CN_TRY(node_child(parser->arena, &entry, 1, &value));
    CN_TRY(gremlin_ast_get(parser->arena, key_ref, &key));
    plan_ref receiver = 0;
    if (key.kind == GREMLIN_AST_CALL) CN_TRY(node_child(parser->arena, &key, 0, &receiver));
    if (!is_bare(&key) || receiver != 0 || key.op == GREMLIN_KW_ANON_TRAVERSAL_ROOT)
        return error_at(parser, CN_ERR_SYNTAX, LANG_DETAIL_UNEXPECTED_SYNTAX, key.offset,
                        "expected a configuration name");
    return check_value(parser, state, value, GREMLIN_SLOT_GENERIC_ARGUMENT);
}

/* The strategy rules of a finished query. */
static cn_status check_query_end(struct lang_parser *parser, const struct gremlin_state *state)
{
    uint8_t flags = state->query_flags;
    if ((flags & GREMLIN_QUERY_NO_COMPUTER) && (flags & GREMLIN_QUERY_COMPUTER))
        return error_at(parser, CN_ERR_NOT_ALLOWED, GREMLIN_DETAIL_COMPUTER, state->query_pos, GREMLIN_MSG_COMPUTER);
    if ((flags & GREMLIN_QUERY_READ_ONLY) && (flags & GREMLIN_QUERY_MUTATES))
        return error_at(parser, CN_ERR_NOT_ALLOWED, GREMLIN_DETAIL_READ_ONLY, state->query_pos, GREMLIN_MSG_READ_ONLY);
    if ((flags & GREMLIN_QUERY_EDGE_LABELS) && (flags & GREMLIN_QUERY_UNLABELED))
        return error_at(parser, CN_ERR_SEMANTIC, GREMLIN_DETAIL_EDGE_LABEL, state->query_pos, GREMLIN_MSG_EDGE_LABEL);
    return CN_OK;
}

cn_status gremlin_check_start(struct lang_parser *parser, struct gremlin_state *state)
{
    struct lang_ast tree;
    CN_TRY(gremlin_ast_get(parser->arena, state->tree, &tree));
    uint64_t count = 0;
    CN_TRY(node_count(parser->arena, &tree, &count));
    for (uint64_t i = count; i > 0; i--) {
        plan_ref query = 0;
        CN_TRY(node_child(parser->arena, &tree, i - 1, &query));
        CN_TRY(work_push(parser->arena, state, query, GREMLIN_WANT_QUERY));
    }
    return CN_OK;
}

cn_status gremlin_check(struct lang_parser *parser, struct gremlin_state *state)
{
    while (state->work != 0) {
        if (state->budget == 0) return LANG_YIELD;
        state->budget--;
        struct gremlin_work item;
        void *ptr = nullptr;
        CN_TRY(plan_arena_pin(parser->arena, state->work, &ptr));
        item = *(struct gremlin_work *)ptr;
        plan_arena_unpin(parser->arena, state->work);
        state->work = item.below;
        switch (item.want) {
        case GREMLIN_WANT_QUERY: CN_TRY(check_query(parser, state, item.node, false)); break;
        case GREMLIN_WANT_TERMINATED: CN_TRY(check_query(parser, state, item.node, true)); break;
        case GREMLIN_WANT_QUERY_END: CN_TRY(check_query_end(parser, state)); break;
        case GREMLIN_WANT_CHAIN_STEPS: CN_TRY(check_nested(parser, state, item.node, false)); break;
        case GREMLIN_WANT_REPEAT_BODY: CN_TRY(check_nested(parser, state, item.node, true)); break;
        case GREMLIN_WANT_PREDICATE: CN_TRY(check_predicate(parser, state, item.node)); break;
        case GREMLIN_WANT_MAP_KEY: CN_TRY(check_map_key(parser, state, item.node)); break;
        case GREMLIN_WANT_CONFIGURATION: CN_TRY(check_configuration(parser, state, item.node)); break;
        default: CN_TRY(check_value(parser, state, item.node, item.want)); break;
        }
    }
    return CN_OK;
}
