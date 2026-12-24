/* RDF terms of the SPARQL text: IRIs resolved against BASE (RFC 3986 5.2) and prefixes, literals typed as N2 asks
 * (int64 when the value fits, else an xsd:integer literal), and lower-cased language tags. Also the records, lists and
 * plan nodes that every lowering file builds. */
#include "lower.h"

#include "bt.h"
#include "exec.h"
#include "val.h"

#include <stdio.h>
#include <string.h>

#define XSD "http://www.w3.org/2001/XMLSchema#"
#define RDF "http://www.w3.org/1999/02/22-rdf-syntax-ns#"
const char sparql_rdf_type[] = RDF "type";
const char sparql_rdf_first[] = RDF "first";
const char sparql_rdf_rest[] = RDF "rest";
const char sparql_rdf_nil[] = RDF "nil";
static const char xsd_string[] = XSD "string", xsd_integer[] = XSD "integer", xsd_boolean[] = XSD "boolean",
                  xsd_double[] = XSD "double";

cn_status sparql_rec_new(struct sparql_lower *lower, const void *rec, uint32_t bytes, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(lower->arena, bytes == 0 ? 1 : bytes, out));
    return sparql_rec_write(lower, *out, rec, bytes);
}

cn_status sparql_rec_read(struct sparql_lower *lower, plan_ref ref, void *rec, uint32_t bytes)
{
    return plan_arena_read(lower->arena, ref, rec, bytes);
}

cn_status sparql_rec_write(struct sparql_lower *lower, plan_ref ref, const void *rec, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, ref, &ptr));
    if (bytes != 0) memcpy(ptr, rec, bytes);
    plan_arena_unpin(lower->arena, ref);
    return CN_OK;
}

cn_status sparql_list_get(struct sparql_lower *lower, plan_ref list, uint64_t index, plan_ref *out)
{
    return plan_list_get(lower->arena, list, index, out);
}

cn_status sparql_list_count(struct sparql_lower *lower, plan_ref list, uint64_t *out)
{
    *out = 0;
    return list == 0 ? CN_OK : plan_list_count(lower->arena, list, out);
}

cn_status sparql_node(struct sparql_lower *lower, uint16_t oper, plan_ref input, const void *params, uint32_t bytes,
                      plan_ref *out)
{
    CN_TRY(plan_node_new(lower->arena, oper, out));
    if (input != 0) CN_TRY(plan_node_child_add(lower->arena, *out, input));
    if (bytes == 0) return CN_OK;
    plan_ref record = 0;
    CN_TRY(sparql_rec_new(lower, params, bytes, &record));
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(lower->arena, *out, &node));
    node->params = record;
    plan_node_unpin(lower->arena, *out);
    return CN_OK;
}

cn_status sparql_node_flags(struct sparql_lower *lower, plan_ref ref, uint8_t flags, uint8_t join_kind)
{
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(lower->arena, ref, &node));
    node->flags |= flags;
    node->join_kind = join_kind;
    plan_node_unpin(lower->arena, ref);
    return CN_OK;
}

cn_status sparql_expr(struct sparql_lower *lower, uint8_t kind, uint8_t oper, uint64_t arg, uint64_t aux, plan_ref *out)
{
    struct plan_expr node = {.kind = kind,
                             .op = oper,
                             .arg = arg,
                             .aux = aux,
                             .type = {.tags = PLAN_TYPE_ANY_TAGS, .flags = PLAN_TYPE_MAY_BE_UNBOUND}};
    return sparql_rec_new(lower, &node, sizeof node, out);
}

cn_status sparql_expr_read(struct sparql_lower *lower, plan_ref ref, struct plan_expr *out)
{
    return sparql_rec_read(lower, ref, out, sizeof *out);
}

cn_status sparql_expr_write(struct sparql_lower *lower, plan_ref ref, const struct plan_expr *source)
{
    return sparql_rec_write(lower, ref, source, sizeof *source);
}

cn_status sparql_expr_child(struct sparql_lower *lower, plan_ref parent, plan_ref child)
{
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, parent, &node));
    CN_TRY(plan_list_append(lower->arena, &node.children, child));
    node.child_count++;
    return sparql_expr_write(lower, parent, &node);
}

/* Copies node by node: the children of a copied node are copied when it is popped. */
cn_status sparql_expr_copy(struct sparql_lower *lower, plan_ref expr, plan_ref *out)
{
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, expr, &node));
    CN_TRY(sparql_rec_new(lower, &node, sizeof node, out));
    CN_TRY(pc_stack_push(&lower->scratch, out));
    plan_ref copy = 0;
    cn_status status = CN_OK;
    while (status == CN_OK && pc_stack_pop(&lower->scratch, &copy) == CN_OK) {
        status = sparql_expr_read(lower, copy, &node);
        plan_ref old = node.children, fresh = 0;
        for (uint32_t i = 0; i < node.child_count && status == CN_OK; i++) {
            plan_ref child = 0, child_copy = 0;
            struct plan_expr child_node;
            status = plan_list_get(lower->arena, old, i, &child);
            if (status == CN_OK) status = sparql_expr_read(lower, child, &child_node);
            if (status == CN_OK) status = sparql_rec_new(lower, &child_node, sizeof child_node, &child_copy);
            if (status == CN_OK) status = plan_list_append(lower->arena, &fresh, child_copy);
            if (status == CN_OK) status = pc_stack_push(&lower->scratch, &child_copy);
        }
        node.children = fresh;
        if (status == CN_OK) status = sparql_expr_write(lower, copy, &node);
    }
    while (pc_stack_pop(&lower->scratch, &copy) == CN_OK) {
    }
    return status;
}

cn_status sparql_item_get(struct sparql_lower *lower, uint64_t index, struct sparql_item *out)
{
    return pc_array_get(&lower->items, index, out);
}

cn_status sparql_item_push(struct sparql_lower *lower, const struct sparql_item *item)
{
    CN_TRY(pc_array_set(&lower->items, lower->n_items, item));
    lower->n_items++;
    return CN_OK;
}

cn_status sparql_fail(struct sparql_lower *lower, cn_status code, uint32_t detail, uint64_t pos, const char *message)
{
    uint8_t diag = code == CN_ERR_UNSUPPORTED ? CN_DIAG_UNSUPPORTED
                   : code == CN_ERR_SYNTAX    ? CN_DIAG_SYNTAX
                                              : CN_DIAG_OTHER;
    return sparql_error(lower->parse->scanner, code, detail, diag, pos, message);
}

cn_status sparql_unsupported(struct sparql_lower *lower, uint64_t pos, const char *message)
{
    return sparql_fail(lower, CN_ERR_UNSUPPORTED, 0, pos, message);
}

/* Counts, then copies, one value encoding. */
struct copy_sink {
    struct val_sink sink;
    uint8_t *bytes; /* null while counting */
    uint32_t len;
};

static cn_status copy_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct copy_sink *copy = (struct copy_sink *)sink;
    if (n > PLAN_OBJECT_MAX - copy->len) return CN_ERR_UNSUPPORTED;
    if (copy->bytes != nullptr) memcpy(copy->bytes + copy->len, bytes, n);
    copy->len += n;
    return CN_OK;
}

/* A CONST expression of the encoding that a writer produces. encode(ctx, sink) writes it twice, first to count and then
 * to copy. */
static cn_status const_of(struct sparql_lower *lower, cn_status (*encode)(const void *ctx, struct val_sink *sink),
                          const void *ctx, plan_ref *out)
{
    struct copy_sink sink = {{copy_write}, nullptr, 0};
    CN_TRY(encode(ctx, &sink.sink));
    uint32_t len = sink.len;
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(lower->arena, len == 0 ? 1 : len, &ref));
    CN_TRY(plan_arena_pin(lower->arena, ref, (void **)&sink.bytes));
    sink.len = 0;
    cn_status status = encode(ctx, &sink.sink);
    plan_arena_unpin(lower->arena, ref);
    CN_TRY(status);
    return sparql_expr(lower, PLAN_EXPR_CONST, 0, ref, len, out);
}

static cn_status encode_value(const void *ctx, struct val_sink *sink)
{
    return val_encode(ctx, sink);
}

cn_status sparql_const(struct sparql_lower *lower, const val_ref *value, plan_ref *out)
{
    return const_of(lower, encode_value, value, out);
}

static cn_status decimal_expr(struct sparql_lower *lower, const struct base_src *src, plan_ref *out)
{
    plan_ref held = 0;
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
    uint32_t n = 0;
    lob_loc loc;
    CN_TRY(lang_decimal_bytes(lower->lobs, lower->parse->ctx, src, bytes, &n, &loc));
    if (n != 0) {
        CN_TRY(sparql_rec_new(lower, bytes, n, &held));
        return sparql_expr(lower, PLAN_EXPR_CONST, 0, held, n, out);
    }
    CN_TRY(sparql_rec_new(lower, &loc, sizeof loc, &held));
    return sparql_lob_const(lower, held, loc.lob.len, out);
}

/* Bytes into a fresh arena object. */
static cn_status bytes_new(struct sparql_lower *lower, const uint8_t *bytes, uint32_t len, plan_ref *out)
{
    return sparql_rec_new(lower, bytes, len, out);
}

cn_status sparql_name(struct sparql_lower *lower, const uint8_t *bytes, uint32_t len, plan_ref *out)
{
    plan_ref stored = 0;
    CN_TRY(bytes_new(lower, bytes, len, &stored));
    struct plan_name name = {.len = len, .bytes = stored};
    return sparql_rec_new(lower, &name, sizeof name, out);
}

/* A plan name made of the bytes that a source reads, of any length. Above SPARQL_NAME_MAX, they are a temp large
 * value. */
cn_status sparql_name_src(struct sparql_lower *lower, const struct base_src *src, plan_ref *out)
{
    if (src->len > SPARQL_NAME_MAX) {
        lob_loc loc;
        CN_TRY(lang_name_lob(lower->lobs, lower->parse->ctx, src, &loc));
        plan_ref stored = 0;
        void *ptr = nullptr;
        CN_TRY(plan_arena_alloc(lower->arena, sizeof loc, &stored));
        CN_TRY(plan_arena_pin(lower->arena, stored, &ptr));
        memcpy(ptr, &loc, sizeof loc);
        plan_arena_unpin(lower->arena, stored);
        struct plan_name name = {.len = src->len, .is_lob = 1, .bytes = stored};
        return sparql_rec_new(lower, &name, sizeof name, out);
    }
    for (uint64_t off = 0; off < src->len;) {
        uint32_t n = 0;
        CN_TRY(src->read_at(src, off, lower->text + off, (uint32_t)(src->len - off), &n));
        if (n == 0) return CN_ERR_INTERNAL;
        off += n;
    }
    return sparql_name(lower, lower->text, (uint32_t)src->len, out);
}

cn_status sparql_iri_term(struct sparql_lower *lower, const uint8_t *iri, uint32_t len, plan_ref *out)
{
    const cn_slice bytes = {iri, len};
    const struct base_src src = base_src_slice(&bytes);
    return sparql_text_term(lower, TERM_IRI, 0, &src, out);
}

cn_status sparql_call(struct sparql_lower *lower, uint64_t pos, const char *name, uint32_t len, plan_ref args,
                      plan_ref *out)
{
    plan_ref stored = 0;
    CN_TRY(bytes_new(lower, (const uint8_t *)name, len, &stored));
    return sparql_call_ref(lower, pos, stored, len, args, out);
}

cn_status sparql_call_ref(struct sparql_lower *lower, uint64_t pos, plan_ref name, uint32_t len, plan_ref args,
                          plan_ref *out)
{
    uint64_t argc = 0;
    CN_TRY(sparql_list_count(lower, args, &argc));
    const struct func_entry *entry = nullptr;
    uint32_t id = 0;
    cn_status status = CN_ERR_NOT_FOUND;
    if (lower->binder != nullptr && lower->binder->funcs != nullptr) {
        struct lang_name lookup = {.len = len, .u.inline_bytes = name};
        status = bind_func_lookup(lower->binder, CN_LANG_SPARQL, &lookup, (uint32_t)argc, &entry, &id);
    }
    if (status == CN_ERR_NOT_FOUND) {
        char message[160];
        const char *bytes = nullptr;
        CN_TRY(plan_arena_pin(lower->arena, name, (void **)&bytes));
        (void)snprintf(message, sizeof message, "no SPARQL function %.*s is registered with %u arguments",
                       (int)(len < 100 ? len : 100), bytes, (unsigned)argc);
        plan_arena_unpin(lower->arena, name);
        return sparql_unsupported(lower, pos, message);
    }
    CN_TRY(status);
    CN_TRY(sparql_expr(lower, PLAN_EXPR_CALL, 0, id, 0, out));
    for (uint64_t i = 0; i < argc; i++) {
        plan_ref arg = 0;
        CN_TRY(sparql_list_get(lower, args, i, &arg));
        CN_TRY(sparql_expr_child(lower, *out, arg));
    }
    return CN_OK;
}

cn_status sparql_is_aggregate(struct sparql_lower *lower, plan_ref name, uint32_t len, uint64_t argc, bool *out)
{
    *out = false;
    if (lower->binder == nullptr || lower->binder->funcs == nullptr) return CN_OK;
    const struct func_entry *entry = nullptr;
    uint32_t id = 0;
    struct lang_name lookup = {.len = len, .u.inline_bytes = name};
    cn_status status = bind_func_lookup(lower->binder, CN_LANG_SPARQL, &lookup, (uint32_t)argc, &entry, &id);
    if (status == CN_ERR_NOT_FOUND) return CN_OK;
    CN_TRY(status);
    *out = entry->kind == FUNC_AGGREGATE || entry->kind == FUNC_AGGREGATE_COLLECTING;
    return CN_OK;
}

cn_status sparql_hidden_term(struct sparql_lower *lower, plan_ref *out)
{
    // A name that no SPARQL label can spell, because it starts with a control byte.
    int n = snprintf((char *)lower->text, sizeof lower->text, "\x01%llu", (unsigned long long)++lower->hidden);
    struct sparql_term term = {.kind = TERM_LABEL};
    CN_TRY(sparql_sym_get(lower->syms, SPARQL_SYM_LABEL, lower->text, (uint32_t)n, &term.sym));
    return sparql_rec_new(lower, &term, sizeof term, out);
}

/* A variable's expression, not placed yet. */
static cn_status sparql_var_expr(struct sparql_lower *lower, plan_ref sym, plan_ref *out)
{
    CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, sym, 0, out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags |= EXPR_VAR;
    return sparql_expr_write(lower, *out, &node);
}

/* A blank node column read, not placed yet: placing it adds the column below the operator. */
static cn_status sparql_bnode_expr(struct sparql_lower *lower, plan_ref key, plan_ref *out)
{
    CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, key, 0, out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags |= EXPR_BNODE;
    return sparql_expr_write(lower, *out, &node);
}

cn_status sparql_template_key(struct sparql_lower *lower, plan_ref label, plan_ref *key)
{
    struct sparql_sym sym;
    CN_TRY(sparql_rec_read(lower, label, &sym, sizeof sym));
    struct sparql_sym_text text = {lower->syms, label};
    struct base_src name = sparql_sym_src(&text, sym.len);
    return sparql_sym_get_src(lower->syms, SPARQL_SYM_TEMPLATE_LABEL, &name, key);
}

cn_status sparql_term_expr(struct sparql_lower *lower, plan_ref ref, bool templ, plan_ref *out)
{
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, ref, &term, sizeof term));
    if (term.kind == TERM_CONST || term.kind == TERM_IRI) return sparql_expr_copy(lower, term.expr, out);
    if (term.kind == TERM_VAR || !templ) return sparql_var_expr(lower, term.sym, out);
    // The blank node of a template: one column per label, with a fresh node per solution, read by every position of the
    // label.
    plan_ref key = 0;
    CN_TRY(sparql_template_key(lower, term.sym, &key));
    return sparql_bnode_expr(lower, key, out);
}

/* The IRI of an IRI token, resolved against BASE when one is declared. */
static cn_status iriref_term(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    struct lang_token_source token_text;
    struct base_src ref;
    CN_TRY(sparql_token_src(lower, token, &token_text, &ref));
    // Only a relative IRI is combined with the base (SPARQL 4.1.1.2): an absolute one keeps its dot segments.
    bool absolute = true;
    if (lower->base != 0) CN_TRY(base_iri_absolute(&ref, &absolute));
    if (absolute) return sparql_text_term(lower, TERM_IRI, token->offset, &ref, out);
    struct sparql_term base;
    struct sparql_term_text base_text;
    struct base_src base_src;
    CN_TRY(sparql_rec_read(lower, lower->base, &base, sizeof base));
    CN_TRY(sparql_term_src(lower, &base, &base_text, &base_src));
    return sparql_iri_resolve(lower, token->offset, &base_src, &ref, out);
}

/* A prefixed name: the IRI of the prefix and the local part with its '\' escapes removed. */
static cn_status pname_term(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    struct sparql_text text = {lower->parse->scanner, token->offset};
    struct base_src prefix_name = sparql_text_src(&text, token->c);
    CN_TRY(sparql_trim_prefix(&prefix_name));
    const uint64_t colon = prefix_name.len;
    plan_ref sym_ref = 0;
    CN_TRY(sparql_sym_get_src(lower->syms, SPARQL_SYM_PREFIX, &prefix_name, &sym_ref));
    struct sparql_sym sym;
    struct sparql_term prefix;
    CN_TRY(sparql_rec_read(lower, sym_ref, &sym, sizeof sym));
    CN_TRY(sparql_rec_read(lower, sym.value, &prefix, sizeof prefix));
    struct sparql_term_text prefix_text;
    struct sparql_local local = {
        .scanner = lower->parse->scanner, .pos = token->offset + colon + 1, .len = token->c - colon - 1};
    struct base_src head, tail;
    CN_TRY(sparql_term_src(lower, &prefix, &prefix_text, &head));
    CN_TRY(sparql_local_src(&local, &tail));
    struct sparql_cat cat = {.parts = {{&head, 0, head.len}, {&tail, 0, tail.len}}, .n = 2};
    const struct base_src iri = sparql_cat_src(&cat);
    return sparql_text_term(lower, TERM_IRI, token->offset, &iri, out);
}

static cn_status sym_term(struct sparql_lower *lower, uint8_t kind, uint8_t space, const struct sparql_item *token,
                          uint32_t skip, plan_ref *out)
{
    struct sparql_text text = {lower->parse->scanner, token->offset + skip};
    struct base_src name = sparql_text_src(&text, token->c - skip);
    struct sparql_term term = {.kind = kind};
    CN_TRY(sparql_sym_get_src(lower->syms, space, &name, &term.sym));
    return sparql_rec_new(lower, &term, sizeof term, out);
}

static cn_status const_term(struct sparql_lower *lower, plan_ref expr, plan_ref *out)
{
    struct sparql_term term = {.kind = TERM_CONST, .expr = expr};
    return sparql_rec_new(lower, &term, sizeof term, out);
}

/* "lexical"^^datatype as a STRDT call, or "lexical"@tag as a STRLANG call. The datatype id is the store's, at run
 * time. */
static cn_status literal_call(struct sparql_lower *lower, uint64_t pos, const char *func, plan_ref lexical,
                              plan_ref second, plan_ref *out)
{
    plan_ref args = 0, call = 0;
    CN_TRY(plan_list_append(lower->arena, &args, lexical));
    CN_TRY(plan_list_append(lower->arena, &args, second));
    CN_TRY(sparql_call(lower, pos, func, (uint32_t)strlen(func), args, &call));
    return const_term(lower, call, out);
}

/* A string constant: len bytes from l->text. */
static cn_status string_expr(struct sparql_lower *lower, uint64_t pos, const struct base_src *src, plan_ref *out)
{
    plan_ref ref = 0;
    struct sparql_term term;
    CN_TRY(sparql_text_term(lower, TERM_CONST, pos, src, &ref));
    CN_TRY(sparql_rec_read(lower, ref, &term, sizeof term));
    *out = term.expr;
    return CN_OK;
}

static cn_status text_const(struct sparql_lower *lower, uint32_t len, plan_ref *out)
{
    const cn_slice bytes = {lower->text, len};
    const struct base_src src = base_src_slice(&bytes);
    return string_expr(lower, 0, &src, out);
}

/* Whether l->text[0, len) is the canonical form of an xsd:integer: no '+', no leading zero, no "-0". */
static bool canonical_integer(const uint8_t *bytes, uint32_t len)
{
    uint32_t i = bytes[0] == '-';
    if (i == len || (bytes[i] == '0' && (len - i > 1 || i == 1))) return false;
    for (; i < len; i++)
        if (bytes[i] < '0' || bytes[i] > '9') return false;
    return true;
}

/* STRDT(lexical, type): the exact term of a number that is not canonical, or an integer that does not fit int64. */
static cn_status number_literal(struct sparql_lower *lower, uint64_t pos, plan_ref lexical, const char *type,
                                plan_ref *out)
{
    plan_ref datatype = 0;
    struct sparql_term datatype_term;
    CN_TRY(sparql_iri_term(lower, (const uint8_t *)type, (uint32_t)strlen(type), &datatype));
    CN_TRY(sparql_rec_read(lower, datatype, &datatype_term, sizeof datatype_term));
    return literal_call(lower, pos, "STRDT", lexical, datatype_term.expr, out);
}

/* The canonical integer text in l->text[0, len): an int64 when it fits, else an xsd:integer literal. */
static cn_status integer_term(struct sparql_lower *lower, uint64_t pos, uint32_t len, plan_ref *out)
{
    bool negative = lower->text[0] == '-';
    uint64_t magnitude = 0, max = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    bool fits = true;
    for (uint32_t j = negative ? 1 : 0; j < len && fits; j++)
        fits = !ckd_mul(&magnitude, magnitude, 10) &&
               !ckd_add(&magnitude, magnitude, (uint64_t)(lower->text[j] - '0')) && magnitude <= max;
    plan_ref expr = 0;
    if (fits) {
        val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude};
        CN_TRY(sparql_const(lower, &value, &expr));
        return const_term(lower, expr, out);
    }
    CN_TRY(text_const(lower, len, &expr));
    return number_literal(lower, pos, expr, xsd_integer, out);
}

/* A number token is just the literal of its own text, so an integer or a double is native if and only if its text is
 * canonical. */
static cn_status number_term(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    uint16_t token_kind = token->kind;
    bool integer = token_kind == LANG_TOK_INTEGER || token_kind == SPARQL_T_INTEGER_POSITIVE ||
                   token_kind == SPARQL_T_INTEGER_NEGATIVE;
    struct sparql_text text = {lower->parse->scanner, token->offset};
    const struct base_src src = sparql_text_src(&text, token->c);
    plan_ref expr = 0;
    if (integer && token->c > SPARQL_NAME_MAX) {
        CN_TRY(string_expr(lower, token->offset, &src, &expr));
        return number_literal(lower, token->offset, expr, xsd_integer, out);
    }
    if (integer) {
        uint32_t got = 0;
        CN_TRY(lang_scan_read(lower->parse->scanner, token->offset, lower->text, (uint32_t)token->c, &got));
        if (canonical_integer(lower->text, got)) return integer_term(lower, token->offset, got, out);
        CN_TRY(text_const(lower, got, &expr));
        return number_literal(lower, token->offset, expr, xsd_integer, out);
    }
    if (token_kind == SPARQL_T_DOUBLE || token_kind == SPARQL_T_DOUBLE_POSITIVE ||
        token_kind == SPARQL_T_DOUBLE_NEGATIVE) {
        double value = 0;
        if (val_float_parse(&src, &value) != CN_OK)
            return sparql_fail(lower, CN_ERR_SYNTAX, LANG_DETAIL_FLOATING_POINT_OVERFLOW, token->offset,
                               "the number is outside the range of xsd:double");
        CN_TRY(string_expr(lower, token->offset, &src, &expr));
        return number_literal(lower, token->offset, expr, xsd_double, out);
    }
    cn_status status = decimal_expr(lower, &src, &expr);
    if (status == CN_ERR_ARGUMENT)
        return sparql_unsupported(lower, token->offset, "this decimal is outside the supported range");
    CN_TRY(status);
    return const_term(lower, expr, out);
}

static cn_status term_is(struct sparql_lower *lower, const struct sparql_term *term, const char *iri, bool *out)
{
    size_t len = strlen(iri);
    *out = false;
    if (term->kind != TERM_IRI || term->is_lob || term->len != len) return CN_OK;
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, term->bytes, (void **)&bytes));
    *out = memcmp(bytes, iri, len) == 0;
    plan_arena_unpin(lower->arena, term->bytes);
    return CN_OK;
}

/* String ( LANGTAG | '^^' Iri )? */
static cn_status rdf_literal(struct sparql_lower *lower, uint64_t base, plan_ref *out)
{
    struct sparql_item string, suffix, datatype;
    struct sparql_term text, type_term;
    CN_TRY(sparql_item_get(lower, base, &string));
    CN_TRY(sparql_rec_read(lower, string.a, &text, sizeof text));
    if (lower->n_items == base + 1) {
        *out = string.a;
        return CN_OK;
    }
    CN_TRY(sparql_item_get(lower, base + 1, &suffix));
    if (suffix.kind == SPARQL_T_LANGTAG) {
        // Lower-cased, because tags are the same term whatever their case (N23).
        struct sparql_text tag_text = {lower->parse->scanner, suffix.offset + 1};
        const struct base_src tag_src = sparql_text_src(&tag_text, suffix.c - 1), lower_src = sparql_case_src(&tag_src);
        plan_ref tag = 0;
        CN_TRY(string_expr(lower, suffix.offset, &lower_src, &tag));
        return literal_call(lower, suffix.offset, "STRLANG", text.expr, tag, out);
    }
    CN_TRY(sparql_item_get(lower, base + 2, &datatype));
    CN_TRY(sparql_rec_read(lower, datatype.a, &type_term, sizeof type_term));
    bool is_string = false, is_integer = false, is_boolean = false;
    CN_TRY(term_is(lower, &type_term, xsd_string, &is_string));
    CN_TRY(term_is(lower, &type_term, xsd_integer, &is_integer));
    CN_TRY(term_is(lower, &type_term, xsd_boolean, &is_boolean));
    if (is_string) {
        *out = string.a;
        return CN_OK;
    }
    // Canonical integers that fit, and canonical booleans, are native values. Any other form stays the exact term.
    if ((is_integer || is_boolean) && text.len > 0 && text.len <= 20) {
        uint8_t *bytes = nullptr;
        CN_TRY(plan_arena_pin(lower->arena, text.bytes, (void **)&bytes));
        memcpy(lower->text, bytes, text.len);
        plan_arena_unpin(lower->arena, text.bytes);
        bool is_true = text.len == 4 && memcmp(lower->text, "true", 4) == 0;
        bool is_false = text.len == 5 && memcmp(lower->text, "false", 5) == 0;
        plan_ref expr = 0;
        if (is_boolean && (is_true || is_false)) {
            val_ref value = {.tag = is_true ? FMT_TAG_TRUE : FMT_TAG_FALSE};
            CN_TRY(sparql_const(lower, &value, &expr));
            return const_term(lower, expr, out);
        }
        if (is_integer && canonical_integer(lower->text, (uint32_t)text.len)) {
            plan_ref fitted = 0;
            CN_TRY(integer_term(lower, string.offset, (uint32_t)text.len, &fitted));
            struct sparql_term term;
            struct plan_expr node;
            CN_TRY(sparql_rec_read(lower, fitted, &term, sizeof term));
            CN_TRY(sparql_expr_read(lower, term.expr, &node));
            if (node.kind == PLAN_EXPR_CONST) {
                *out = fitted;
                return CN_OK;
            }
        }
    }
    return literal_call(lower, datatype.offset, "STRDT", text.expr, type_term.expr, out);
}

cn_status sparql_term_exit(struct sparql_lower *lower, uint16_t kind, uint64_t base, struct sparql_item *out)
{
    struct sparql_item first = {0};
    if (lower->n_items > base) CN_TRY(sparql_item_get(lower, base, &first));
    *out = (struct sparql_item){.what = ITEM_TERM, .kind = kind, .offset = first.offset};
    switch (kind) {
    case SPARQL_P_IRI:
        if (first.kind == LANG_TOK_IRI) return iriref_term(lower, &first, &out->a);
        return pname_term(lower, &first, &out->a);
    case SPARQL_P_STRING: {
        struct lang_token_source token_text;
        struct base_src src;
        CN_TRY(sparql_token_src(lower, &first, &token_text, &src));
        return sparql_text_term(lower, TERM_CONST, first.offset, &src, &out->a);
    }
    case SPARQL_P_RDFLITERAL: return rdf_literal(lower, base, &out->a);
    case SPARQL_P_NUMERICLITERAL:
        if (first.what == ITEM_TERM) {
            *out = first;
            out->kind = kind;
            return CN_OK;
        }
        return number_term(lower, &first, &out->a);
    case SPARQL_P_SIGNEDNUMBER: out->flags = ITEM_SIGNED; return number_term(lower, &first, &out->a);
    case SPARQL_P_BOOLEANLITERAL: {
        val_ref value = {.tag = first.kind == SPARQL_T_TRUE ? FMT_TAG_TRUE : FMT_TAG_FALSE};
        plan_ref expr = 0;
        CN_TRY(sparql_const(lower, &value, &expr));
        return const_term(lower, expr, &out->a);
    }
    case SPARQL_P_BLANKNODE:
        if (first.kind == SPARQL_T_ANON) return sparql_hidden_term(lower, &out->a);
        return sym_term(lower, TERM_LABEL, SPARQL_SYM_LABEL, &first, 2, &out->a);
    case SPARQL_P_VAR: return sym_term(lower, TERM_VAR, SPARQL_SYM_VAR, &first, 1, &out->a);
    case SPARQL_P_BASEDECL: {
        struct sparql_item iri;
        CN_TRY(sparql_item_get(lower, base + 1, &iri));
        out->what = ITEM_NONE;
        return iriref_term(lower, &iri, &lower->base);
    }
    case SPARQL_P_PREFIXDECL: {
        struct sparql_item name, iri;
        CN_TRY(sparql_item_get(lower, base + 1, &name));
        CN_TRY(sparql_item_get(lower, base + 2, &iri));
        plan_ref value = 0, sym_ref = 0;
        CN_TRY(iriref_term(lower, &iri, &value));
        struct sparql_text text = {lower->parse->scanner, name.offset};
        struct base_src prefix = sparql_text_src(&text, name.c - 1);
        CN_TRY(sparql_sym_get_src(lower->syms, SPARQL_SYM_PREFIX, &prefix, &sym_ref));
        struct sparql_sym *sym = nullptr;
        CN_TRY(plan_arena_pin(lower->arena, sym_ref, (void **)&sym));
        sym->value = value;
        plan_arena_unpin(lower->arena, sym_ref);
        out->what = ITEM_NONE;
        return CN_OK;
    }
    default: return CN_ERR_INTERNAL;
    }
}
