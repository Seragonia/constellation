/* RDF terms of the SPARQL text: IRIs resolved against BASE (RFC 3986 5.2) and prefixes, literals typed as N2 asks
 * (int64 when it fits, else an xsd:integer literal), lower-cased language tags, and the records, lists and plan nodes
 * every lowering file builds. */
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
static const char xsd_string[] = XSD "string", xsd_integer[] = XSD "integer", xsd_boolean[] = XSD "boolean";

cn_status sparql_rec_new(struct sparql_lower *lower, const void *rec, uint32_t bytes, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(lower->arena, bytes == 0 ? 1 : bytes, out));
    return sparql_rec_write(lower, *out, rec, bytes);
}

cn_status sparql_rec_read(struct sparql_lower *lower, plan_ref ref, void *rec, uint32_t bytes)
{
    void *ptr = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, ref, &ptr));
    memcpy(rec, ptr, bytes);
    plan_arena_unpin(lower->arena, ref);
    return CN_OK;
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

/* Copies node by node: each copied node's children are copied when it is popped. */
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

/* A CONST expression of the encoding a writer produces; encode(ctx, sink) writes it twice, counting then copying. */
static cn_status const_of(struct sparql_lower *lower, cn_status (*encode)(const void *ctx, struct val_sink *sink),
                          const void *ctx, plan_ref *out)
{
    struct copy_sink sink = {{copy_write}, nullptr, 0};
    CN_TRY(encode(ctx, &sink.sink));
    uint32_t len = sink.len;
    plan_ref ref = 0;
    CN_TRY(plan_arena_alloc(lower->arena, len == 0 ? 1 : len, &ref));
    CN_TRY(plan_arena_pin(lower->arena, ref, (void **)&sink.bytes));
    // cppcheck-suppress unreadVariable ; copy_write reads it through the sink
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

static cn_status encode_decimal(const void *ctx, struct val_sink *sink)
{
    return val_dec_parse(ctx, sink);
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

/* A term of the given kind whose bytes are copied; IRIs and strings also get their constant. */
static cn_status text_term(struct sparql_lower *lower, uint8_t kind, const uint8_t *bytes, uint32_t len, plan_ref *out)
{
    struct sparql_term term = {.kind = kind, .len = len};
    CN_TRY(bytes_new(lower, bytes, len, &term.bytes));
    uint8_t *pinned = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, term.bytes, (void **)&pinned));
    val_ref value = {.tag = kind == TERM_IRI ? FMT_TAG_IRI : FMT_TAG_STRING, .u.s = {pinned, len}};
    cn_status status = sparql_const(lower, &value, &term.expr);
    plan_arena_unpin(lower->arena, term.bytes);
    CN_TRY(status);
    return sparql_rec_new(lower, &term, sizeof term, out);
}

cn_status sparql_iri_term(struct sparql_lower *lower, const uint8_t *iri, uint32_t len, plan_ref *out)
{
    return text_term(lower, TERM_IRI, iri, len, out);
}

cn_status sparql_call(struct sparql_lower *lower, uint64_t pos, const char *name, uint32_t len, plan_ref args,
                      plan_ref *out)
{
    uint64_t argc = 0;
    CN_TRY(sparql_list_count(lower, args, &argc));
    const struct func_entry *entry = nullptr;
    uint32_t id = 0;
    cn_status status = CN_ERR_NOT_FOUND;
    if (lower->binder != nullptr && lower->binder->funcs != nullptr) {
        plan_ref stored = 0;
        CN_TRY(bytes_new(lower, (const uint8_t *)name, len, &stored));
        struct lang_name lookup = {.len = len, .u.inline_bytes = stored};
        status = bind_func_lookup(lower->binder, CN_LANG_SPARQL, &lookup, (uint32_t)argc, &entry, &id);
    }
    if (status == CN_ERR_NOT_FOUND) {
        char message[160];
        (void)snprintf(message, sizeof message, "the SPARQL function %.*s with %u arguments is not supported yet",
                       (int)(len < 100 ? len : 100), name, (unsigned)argc);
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

cn_status sparql_hidden_term(struct sparql_lower *lower, plan_ref *out)
{
    // A name no SPARQL label can spell: a control byte first.
    int n = snprintf((char *)lower->text, sizeof lower->text, "\x01%llu", (unsigned long long)++lower->hidden);
    struct sparql_term term = {.kind = TERM_LABEL};
    CN_TRY(sparql_sym_get(lower->syms, SPARQL_SYM_LABEL, lower->text, (uint32_t)n, &term.sym));
    return sparql_rec_new(lower, &term, sizeof term, out);
}

cn_status sparql_var_expr(struct sparql_lower *lower, plan_ref sym, plan_ref *out)
{
    CN_TRY(sparql_expr(lower, PLAN_EXPR_COLUMN, 0, sym, 0, out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags |= EXPR_VAR;
    return sparql_expr_write(lower, *out, &node);
}

cn_status sparql_bnode_expr(struct sparql_lower *lower, plan_ref key, plan_ref *out)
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
    uint8_t *name = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, label, (void **)&name));
    cn_status status = sparql_sym_get(lower->syms, SPARQL_SYM_TEMPLATE_LABEL, name + sizeof sym, sym.len, key);
    plan_arena_unpin(lower->arena, label);
    return status;
}

cn_status sparql_term_expr(struct sparql_lower *lower, plan_ref ref, bool templ, plan_ref *out)
{
    struct sparql_term term;
    CN_TRY(sparql_rec_read(lower, ref, &term, sizeof term));
    if (term.kind == TERM_CONST || term.kind == TERM_IRI) return sparql_expr_copy(lower, term.expr, out);
    if (term.kind == TERM_VAR || !templ) return sparql_var_expr(lower, term.sym, out);
    // A template's blank node: one column per label, a fresh node per solution, read by every position of the label.
    plan_ref key = 0;
    CN_TRY(sparql_template_key(lower, term.sym, &key));
    return sparql_bnode_expr(lower, key, out);
}

/* Reads [pos, pos + len) of the text into l->text; CN_ERR_UNSUPPORTED above SPARQL_NAME_MAX bytes. */
static cn_status text_read(struct sparql_lower *lower, uint64_t pos, uint64_t len, const char *what)
{
    if (len > SPARQL_NAME_MAX) {
        char message[96];
        (void)snprintf(message, sizeof message, "%s above 1,000 bytes are not supported yet", what);
        return sparql_unsupported(lower, pos, message);
    }
    uint32_t n = 0;
    return lang_scan_read(lower->parse->scanner, pos, lower->text, (uint32_t)len, &n);
}

/* The content of an IRI or string token, escapes resolved, into an arena object of at most SPARQL_TEXT_MAX bytes. */
static cn_status token_content(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *bytes,
                               uint32_t *len)
{
    struct lang_token term = {
        .kind = token->kind, .flags = (uint16_t)token->n, .offset = token->offset, .len = token->c};
    uint64_t whole = 0;
    CN_TRY(lang_token_text(lower->parse->scanner, &term, nullptr, 0, &whole));
    if (whole > SPARQL_TEXT_MAX)
        return sparql_unsupported(lower, token->offset, "IRIs and strings above 4,000 bytes are not supported yet");
    CN_TRY(plan_arena_alloc(lower->arena, whole == 0 ? 1 : (uint32_t)whole, bytes));
    uint8_t *dst = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, *bytes, (void **)&dst));
    cn_status status = lang_token_text(lower->parse->scanner, &term, dst, (uint32_t)whole, &whole);
    plan_arena_unpin(lower->arena, *bytes);
    *len = (uint32_t)whole;
    return status;
}

/* RFC 3986 5.2.4: removes "." and ".." segments of path[0, len) in place. */
static uint32_t remove_dots(uint8_t *path, uint32_t len)
{
    uint32_t read_at = 0, out = 0;
    while (read_at < len) {
        uint32_t rest = len - read_at;
        const uint8_t *segment = path + read_at;
        if (rest >= 3 && memcmp(segment, "../", 3) == 0) {
            read_at += 3;
        } else if ((rest >= 2 && memcmp(segment, "./", 2) == 0) || (rest >= 3 && memcmp(segment, "/./", 3) == 0)) {
            read_at += 2;
        } else if (rest == 2 && memcmp(segment, "/.", 2) == 0) {
            read_at += 1;
            path[read_at] = '/';
        } else if ((rest >= 4 && memcmp(segment, "/../", 4) == 0) || (rest == 3 && memcmp(segment, "/..", 3) == 0)) {
            read_at += rest == 3 ? 2 : 3;
            if (rest == 3) path[read_at] = '/';
            while (out > 0) {
                out--;
                if (path[out] == '/') break;
            }
        } else if ((rest == 1 && segment[0] == '.') || (rest == 2 && memcmp(segment, "..", 2) == 0)) {
            read_at = len;
        } else {
            do {
                path[out++] = path[read_at++];
            } while (read_at < len && path[read_at] != '/');
        }
    }
    return out;
}

/* The parts of a reference: scheme ends before scheme_end (0 when none), authority in [auth, path), the path up to
 * query, the query up to fragment (each 'len' when absent). */
struct iri_parts {
    uint32_t scheme_end, auth, path, query, fragment;
    bool has_auth;
};

static struct iri_parts iri_split(const uint8_t *iri, uint32_t len)
{
    struct iri_parts parts = {.query = len, .fragment = len};
    uint32_t i = 0;
    while (i < len && iri[i] != ':' && iri[i] != '/' && iri[i] != '?' && iri[i] != '#') i++;
    if (i > 0 && i < len && iri[i] == ':')
        parts.scheme_end = ++i;
    else
        i = 0;
    parts.auth = parts.path = i;
    if (len - i >= 2 && iri[i] == '/' && iri[i + 1] == '/') {
        parts.has_auth = true;
        parts.auth = i + 2;
        for (i += 2; i < len && iri[i] != '/' && iri[i] != '?' && iri[i] != '#';) i++;
        parts.path = i;
    }
    for (; i < len && iri[i] != '?' && iri[i] != '#';) i++;
    parts.query = i;
    for (; i < len && iri[i] != '#';) i++;
    parts.fragment = i;
    if (parts.query < len && iri[parts.query] != '?') parts.query = parts.fragment;
    return parts;
}

/* RFC 3986 5.2.2 into out (SPARQL_TEXT_MAX bytes); false when the result is longer. */
static bool iri_resolve(const uint8_t *base, uint32_t base_len, const uint8_t *ref, uint32_t ref_len, uint8_t *out,
                        uint32_t *out_len)
{
    struct iri_parts ref_parts = iri_split(ref, ref_len), base_parts = iri_split(base, base_len);
    uint32_t n = 0;
#define PUT(src, from, to)                                                                                             \
    do {                                                                                                               \
        if ((to) - (from) > SPARQL_TEXT_MAX - n) return false;                                                         \
        memcpy(out + n, (src) + (from), (to) - (from));                                                                \
        n += (to) - (from);                                                                                            \
    } while (0)
    uint32_t path_start;
    if (ref_parts.scheme_end != 0) {
        PUT(ref, 0, ref_parts.path);
        path_start = n;
        PUT(ref, ref_parts.path, ref_parts.query);
        n = path_start + remove_dots(out + path_start, n - path_start);
        PUT(ref, ref_parts.query, ref_len);
    } else {
        PUT(base, 0, base_parts.scheme_end);
        if (ref_parts.has_auth) {
            PUT(ref, 0, ref_parts.path);
            path_start = n;
            PUT(ref, ref_parts.path, ref_parts.query);
            n = path_start + remove_dots(out + path_start, n - path_start);
        } else {
            PUT(base, base_parts.scheme_end, base_parts.path);
            path_start = n;
            if (ref_parts.path == ref_parts.query) {
                PUT(base, base_parts.path, base_parts.query);
                if (ref_parts.query == ref_parts.fragment) PUT(base, base_parts.query, base_parts.fragment);
            } else if (ref[ref_parts.path] == '/') {
                PUT(ref, ref_parts.path, ref_parts.query);
                n = path_start + remove_dots(out + path_start, n - path_start);
            } else {
                // Merge: the base path up to its last '/', or "/" when the base has an authority and no path.
                uint32_t slash = base_parts.query;
                while (slash > base_parts.path && base[slash - 1] != '/') slash--;
                if (base_parts.has_auth && base_parts.path == base_parts.query)
                    PUT((const uint8_t *)"/", 0, 1);
                else
                    PUT(base, base_parts.path, slash);
                PUT(ref, ref_parts.path, ref_parts.query);
                n = path_start + remove_dots(out + path_start, n - path_start);
            }
        }
        PUT(ref, ref_parts.query, ref_len);
    }
#undef PUT
    *out_len = n;
    return true;
}

/* An IRI token's IRI, resolved against BASE when one is declared. */
static cn_status iriref_term(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    plan_ref bytes = 0;
    uint32_t len = 0;
    CN_TRY(token_content(lower, token, &bytes, &len));
    struct sparql_term base = {0};
    if (lower->base != 0) CN_TRY(sparql_rec_read(lower, lower->base, &base, sizeof base));
    plan_ref joined = 0;
    CN_TRY(plan_arena_alloc(lower->arena, SPARQL_TEXT_MAX, &joined));
    uint8_t *ref = nullptr, *dst = nullptr, *base_bytes = nullptr;
    uint32_t n = len;
    CN_TRY(plan_arena_pin(lower->arena, bytes, (void **)&ref));
    cn_status status = plan_arena_pin(lower->arena, joined, (void **)&dst);
    if (status == CN_OK && base.bytes != 0) status = plan_arena_pin(lower->arena, base.bytes, (void **)&base_bytes);
    bool fits = true;
    if (status == CN_OK) {
        if (base_bytes != nullptr)
            fits = iri_resolve(base_bytes, base.len, ref, len, dst, &n);
        else
            memcpy(dst, ref, len);
        if (fits) status = sparql_iri_term(lower, dst, n, out);
    }
    if (base_bytes != nullptr) plan_arena_unpin(lower->arena, base.bytes);
    if (dst != nullptr) plan_arena_unpin(lower->arena, joined);
    plan_arena_unpin(lower->arena, bytes);
    if (status == CN_OK && !fits)
        return sparql_unsupported(lower, token->offset, "IRIs above 4,000 bytes are not supported yet");
    return status;
}

/* A prefixed name: the prefix's IRI and the local part with its '\' escapes removed. */
static cn_status pname_term(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    CN_TRY(text_read(lower, token->offset, token->c, "prefixed names"));
    uint32_t len = (uint32_t)token->c, colon = 0;
    while (lower->text[colon] != ':') colon++;
    plan_ref sym_ref = 0;
    CN_TRY(sparql_sym_get(lower->syms, SPARQL_SYM_PREFIX, lower->text, colon, &sym_ref));
    CN_TRY(text_read(lower, token->offset, token->c, "prefixed names"));
    struct sparql_sym sym;
    struct sparql_term prefix;
    CN_TRY(sparql_rec_read(lower, sym_ref, &sym, sizeof sym));
    CN_TRY(sparql_rec_read(lower, sym.value, &prefix, sizeof prefix));
    uint32_t local = 0;
    for (uint32_t i = colon + 1; i < len; i++) {
        if (lower->text[i] == '\\') i++;
        lower->text[local++] = lower->text[i];
    }
    if (prefix.len + local > SPARQL_TEXT_MAX)
        return sparql_unsupported(lower, token->offset, "IRIs above 4,000 bytes are not supported yet");
    plan_ref joined = 0;
    uint8_t *dst = nullptr, *head = nullptr;
    CN_TRY(plan_arena_alloc(lower->arena, prefix.len + local == 0 ? 1 : prefix.len + local, &joined));
    CN_TRY(plan_arena_pin(lower->arena, joined, (void **)&dst));
    cn_status status = plan_arena_pin(lower->arena, prefix.bytes, (void **)&head);
    if (status == CN_OK) {
        memcpy(dst, head, prefix.len);
        memcpy(dst + prefix.len, lower->text, local);
        plan_arena_unpin(lower->arena, prefix.bytes);
        status = sparql_iri_term(lower, dst, prefix.len + local, out);
    }
    plan_arena_unpin(lower->arena, joined);
    return status;
}

static cn_status sym_term(struct sparql_lower *lower, uint8_t kind, uint8_t space, const struct sparql_item *token,
                          uint32_t skip, plan_ref *out)
{
    CN_TRY(text_read(lower, token->offset + skip, token->c - skip, "names"));
    struct sparql_term term = {.kind = kind};
    CN_TRY(sparql_sym_get(lower->syms, space, lower->text, (uint32_t)(token->c - skip), &term.sym));
    return sparql_rec_new(lower, &term, sizeof term, out);
}

static cn_status const_term(struct sparql_lower *lower, plan_ref expr, plan_ref *out)
{
    struct sparql_term term = {.kind = TERM_CONST, .expr = expr};
    return sparql_rec_new(lower, &term, sizeof term, out);
}

/* "lexical"^^datatype as a STRDT call, or "lexical"@tag as STRLANG: the datatype id is the store's, at run time. */
static cn_status literal_call(struct sparql_lower *lower, uint64_t pos, const char *func, plan_ref lexical,
                              plan_ref second, plan_ref *out)
{
    plan_ref args = 0, call = 0;
    CN_TRY(plan_list_append(lower->arena, &args, lexical));
    CN_TRY(plan_list_append(lower->arena, &args, second));
    CN_TRY(sparql_call(lower, pos, func, (uint32_t)strlen(func), args, &call));
    return const_term(lower, call, out);
}

/* A string constant of len bytes of l->text. */
static cn_status text_const(struct sparql_lower *lower, uint32_t len, plan_ref *out)
{
    val_ref value = {.tag = FMT_TAG_STRING, .u.s = {lower->text, len}};
    return sparql_const(lower, &value, out);
}

/* The integer text in l->text[0, len) (an optional sign, then digits): int64 when it fits, else an xsd:integer
 * literal of its canonical digits. */
static cn_status integer_term(struct sparql_lower *lower, uint64_t pos, uint32_t len, plan_ref *out)
{
    uint32_t i = 0;
    bool negative = lower->text[0] == '-';
    if (lower->text[0] == '-' || lower->text[0] == '+') i++;
    while (i + 1 < len && lower->text[i] == '0') i++;
    uint64_t magnitude = 0, max = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    bool fits = true;
    for (uint32_t j = i; j < len && fits; j++)
        fits = !ckd_mul(&magnitude, magnitude, 10) &&
               !ckd_add(&magnitude, magnitude, (uint64_t)(lower->text[j] - '0')) && magnitude <= max;
    plan_ref expr = 0;
    if (fits) {
        val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude};
        CN_TRY(sparql_const(lower, &value, &expr));
        return const_term(lower, expr, out);
    }
    uint32_t n = 0;
    if (negative) lower->text[n++] = '-';
    memmove(lower->text + n, lower->text + i, len - i);
    plan_ref lexical = 0, datatype = 0;
    struct sparql_term datatype_term;
    CN_TRY(text_const(lower, n + len - i, &lexical));
    CN_TRY(sparql_iri_term(lower, (const uint8_t *)xsd_integer, sizeof xsd_integer - 1, &datatype));
    CN_TRY(sparql_rec_read(lower, datatype, &datatype_term, sizeof datatype_term));
    return literal_call(lower, pos, "STRDT", lexical, datatype_term.expr, out);
}

/* Writes [pos, pos + len) of the text into a lob writer, in pieces through l->text. */
static cn_status lob_copy(struct sparql_lower *lower, struct lob_writer *writer, uint64_t pos, uint64_t len)
{
    for (uint64_t off = 0; off < len;) {
        uint32_t want = len - off < SPARQL_NAME_MAX ? (uint32_t)(len - off) : SPARQL_NAME_MAX, got = 0;
        CN_TRY(lang_scan_read(lower->parse->scanner, pos + off, lower->text, want, &got));
        if (got == 0) return CN_ERR_IO;
        CN_TRY(lob_write(writer, (cn_slice){lower->text, got}));
        off += got;
    }
    return CN_OK;
}

/* A string constant of the digits [pos, pos + len), after a '-' when negative, as a temp large value the statement
 * counts in its exec_lobs, so it is freed with the statement. */
static cn_status large_digits(struct sparql_lower *lower, uint64_t pos, uint64_t len, bool negative, plan_ref *out)
{
    if (lower->lobs == nullptr)
        return sparql_unsupported(lower, pos, "an integer of this length needs a statement to hold it");
    struct lob_writer writer;
    struct lob_target target = {.ctx = lower->binder->ctx};
    lob_loc loc;
    uint8_t head[10];
    base_wcursor cur = {head, head + sizeof head};
    bool head_ok = base_wr_leb128(&cur, len + (negative ? 1 : 0)); /* 04: a string's content starts with its length */
    cn_status status = head_ok ? lob_write_begin(&writer, &target, FMT_TAG_STRING) : CN_ERR_INTERNAL;
    if (status == CN_OK) status = lob_write(&writer, (cn_slice){head, (uint64_t)(cur.p - head)});
    if (status == CN_OK && negative) status = lob_write(&writer, (cn_slice){(const uint8_t *)"-", 1});
    if (status == CN_OK) status = lob_copy(lower, &writer, pos, len);
    if (status == CN_OK) status = lob_write_end(&writer, &loc);
    if (status != CN_OK) {
        lob_write_abort(&writer);
        return status;
    }
    status = exec_lob_ref(lower->lobs, &loc);
    if (status != CN_OK) {
        lob_drop_temp(lower->binder->ctx, &loc);
        return status;
    }
    plan_ref held = 0;
    CN_TRY(sparql_rec_new(lower, &loc, sizeof loc, &held));
    CN_TRY(sparql_expr(lower, PLAN_EXPR_CONST, 0, held, len + (negative ? 1 : 0), out));
    struct plan_expr node;
    CN_TRY(sparql_expr_read(lower, *out, &node));
    node.flags = PLAN_EXPR_CONST_LOB;
    return sparql_expr_write(lower, *out, &node);
}

/* An integer token longer than l->text: its sign and leading zeros are dropped as integer_term does; the digits that
 * remain go to integer_term when they fit l->text, else to an xsd:integer literal held as a large value. */
static cn_status long_integer(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    uint64_t start = 0, len = token->c;
    bool negative = false;
    while (start + 1 < len) {
        uint32_t want = len - start < SPARQL_NAME_MAX ? (uint32_t)(len - start) : SPARQL_NAME_MAX, got = 0;
        CN_TRY(lang_scan_read(lower->parse->scanner, token->offset + start, lower->text, want, &got));
        if (got == 0) return CN_ERR_IO;
        uint32_t skip = 0;
        if (start == 0 && (lower->text[0] == '-' || lower->text[0] == '+')) {
            negative = lower->text[0] == '-';
            skip = 1;
        }
        while (skip < got && start + skip + 1 < len && lower->text[skip] == '0') skip++;
        start += skip;
        if (skip < got) break;
    }
    uint64_t digits = len - start;
    if (digits < SPARQL_NAME_MAX) {
        uint32_t sign = negative ? 1 : 0, got = 0;
        lower->text[0] = '-';
        CN_TRY(
            lang_scan_read(lower->parse->scanner, token->offset + start, lower->text + sign, (uint32_t)digits, &got));
        return integer_term(lower, token->offset, sign + got, out);
    }
    plan_ref lexical = 0, datatype = 0;
    struct sparql_term datatype_term;
    CN_TRY(large_digits(lower, token->offset + start, digits, negative, &lexical));
    CN_TRY(sparql_iri_term(lower, (const uint8_t *)xsd_integer, sizeof xsd_integer - 1, &datatype));
    CN_TRY(sparql_rec_read(lower, datatype, &datatype_term, sizeof datatype_term));
    return literal_call(lower, token->offset, "STRDT", lexical, datatype_term.expr, out);
}

static cn_status number_term(struct sparql_lower *lower, const struct sparql_item *token, plan_ref *out)
{
    uint16_t token_kind = token->kind;
    bool integer = token_kind == LANG_TOK_INTEGER || token_kind == SPARQL_T_INTEGER_POSITIVE ||
                   token_kind == SPARQL_T_INTEGER_NEGATIVE;
    if (integer && token->c > SPARQL_NAME_MAX) return long_integer(lower, token, out);
    CN_TRY(text_read(lower, token->offset, token->c, "number literals"));
    uint32_t len = (uint32_t)token->c;
    if (integer) return integer_term(lower, token->offset, len, out);
    cn_slice text = {lower->text, len};
    struct base_src src = base_src_slice(&text);
    plan_ref expr = 0;
    if (token_kind == SPARQL_T_DOUBLE || token_kind == SPARQL_T_DOUBLE_POSITIVE ||
        token_kind == SPARQL_T_DOUBLE_NEGATIVE) {
        val_ref value = {.tag = FMT_TAG_FLOAT};
        if (val_float_parse(&src, &value.u.f) != CN_OK)
            return sparql_fail(lower, CN_ERR_SYNTAX, LANG_DETAIL_FLOATING_POINT_OVERFLOW, token->offset,
                               "the number is outside the range of xsd:double");
        CN_TRY(sparql_const(lower, &value, &expr));
    } else if (const_of(lower, encode_decimal, &src, &expr) != CN_OK) {
        return sparql_unsupported(lower, token->offset, "this decimal is outside the supported range");
    }
    return const_term(lower, expr, out);
}

/* Lower-cases a language tag (N23: tags are one term whatever their case). */
static void sparql_case(uint8_t *bytes, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (bytes[i] >= 'A' && bytes[i] <= 'Z') bytes[i] = (uint8_t)(bytes[i] + 32);
}

static cn_status term_is(struct sparql_lower *lower, const struct sparql_term *term, const char *iri, bool *out)
{
    size_t len = strlen(iri);
    *out = false;
    if (term->kind != TERM_IRI || term->len != len) return CN_OK;
    uint8_t *bytes = nullptr;
    CN_TRY(plan_arena_pin(lower->arena, term->bytes, (void **)&bytes));
    *out = memcmp(bytes, iri, len) == 0;
    plan_arena_unpin(lower->arena, term->bytes);
    return CN_OK;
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
        CN_TRY(text_read(lower, suffix.offset + 1, suffix.c - 1, "language tags"));
        sparql_case(lower->text, (uint32_t)suffix.c - 1);
        plan_ref tag = 0;
        CN_TRY(text_const(lower, (uint32_t)suffix.c - 1, &tag));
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
    // Canonical integers that fit and canonical booleans are native values; any other form stays the exact term.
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
        if (is_integer && canonical_integer(lower->text, text.len)) {
            plan_ref fitted = 0;
            CN_TRY(integer_term(lower, string.offset, text.len, &fitted));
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
        struct sparql_term term = {.kind = TERM_CONST};
        CN_TRY(token_content(lower, &first, &term.bytes, &term.len));
        uint8_t *bytes = nullptr;
        CN_TRY(plan_arena_pin(lower->arena, term.bytes, (void **)&bytes));
        val_ref value = {.tag = FMT_TAG_STRING, .u.s = {bytes, term.len}};
        cn_status status = sparql_const(lower, &value, &term.expr);
        plan_arena_unpin(lower->arena, term.bytes);
        CN_TRY(status);
        return sparql_rec_new(lower, &term, sizeof term, &out->a);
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
        CN_TRY(text_read(lower, name.offset, name.c - 1, "prefixes"));
        CN_TRY(sparql_sym_get(lower->syms, SPARQL_SYM_PREFIX, lower->text, (uint32_t)name.c - 1, &sym_ref));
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
