/* GraphQL documents as a whole: their kind, the operation to run, the schema write and the stored descriptor. */
#include "gql_internal.h"

#include "exec.h"
#include "fmt_cursor.h"

cn_status gql_doc_classify(struct gql_parser *parser, uint8_t *kind)
{
    struct gql_node doc;
    CN_TRY(gql_node_get(parser->arena, parser->doc, &doc));
    *kind = 0;
    struct run_ctx *ctx = parser->syntax->scanner->ctx;
    for (plan_ref ref = doc.first; ref != 0;) {
        struct gql_node def;
        CN_TRY(gql_node_get(parser->arena, ref, &def));
        uint8_t this_kind = def.kind >= GQL_SCHEMA ? GQL_DOC_TYPE_SYSTEM : GQL_DOC_EXECUTABLE;
        if (*kind != 0 && this_kind != *kind)
            return gql_error(ctx, CN_ERR_SEMANTIC, CN_DIAG_OTHER, def.offset,
                             "a document holds either type system definitions or executable definitions, not both");
        *kind = this_kind;
        if (def.kind == GQL_OPERATION && (def.flags & GQL_OP_MASK) == GQL_OP_SUBSCRIPTION)
            return gql_error(ctx, CN_ERR_UNSUPPORTED, CN_DIAG_UNSUPPORTED, def.offset,
                             "GraphQL subscriptions are not supported");
        ref = def.next;
    }
    return CN_OK;
}

/* Operation names are unique and an anonymous operation is the only one, whichever operation runs. */
static cn_status operations_check(struct gql_parser *parser, plan_ref first)
{
    struct gql_names names = {.arena = parser->arena, .run = parser->syntax->scanner->ctx};
    struct gql_node def, other;
    uint64_t count = 0;
    plan_ref anonymous = 0;
    for (plan_ref ref = first; ref != 0; ref = def.next) {
        CN_TRY(gql_node_get(parser->arena, ref, &def));
        if (def.kind != GQL_OPERATION) continue;
        count++;
        if (def.name.len == 0 && anonymous == 0) anonymous = ref;
        struct gql_source own = gql_source_span(parser->syntax->scanner, def.name);
        for (plan_ref at = def.next; def.name.len != 0 && at != 0; at = other.next) {
            bool same = false;
            CN_TRY(gql_node_get(parser->arena, at, &other));
            struct gql_source theirs = gql_source_span(parser->syntax->scanner, other.name);
            if (other.kind == GQL_OPERATION && other.name.len == def.name.len)
                CN_TRY(gql_same(&names, &own, &theirs, &same));
            if (same)
                return gql_fail(&names, CN_ERR_SEMANTIC, CN_DIAG_OTHER, other.offset,
                                "There can be only one operation named \"%s\".", &own, nullptr);
        }
    }
    if (anonymous == 0 || count == 1) return CN_OK;
    CN_TRY(gql_node_get(parser->arena, anonymous, &def));
    return gql_error(names.run, CN_ERR_SEMANTIC, CN_DIAG_OTHER, def.offset,
                     "This anonymous operation must be the only defined operation.");
}

cn_status gql_operation_select(struct gql_parser *parser, const uint8_t *name, uint64_t len, plan_ref *operation)
{
    struct gql_node doc;
    CN_TRY(gql_node_get(parser->arena, parser->doc, &doc));
    struct lang_scanner *scanner = parser->syntax->scanner;
    *operation = 0;
    CN_TRY(operations_check(parser, doc.first));
    uint64_t count = 0;
    for (plan_ref ref = doc.first; ref != 0;) {
        struct gql_node def;
        CN_TRY(gql_node_get(parser->arena, ref, &def));
        if (def.kind == GQL_OPERATION) {
            count++;
            bool match = len == 0;
            if (len != 0 && def.name.len == len) {
                // Names are compared in pieces, so an operation name of any length works.
                uint8_t piece[256];
                match = true;
                for (uint64_t done = 0; done < len && match;) {
                    uint64_t n = len - done < sizeof piece ? len - done : sizeof piece, whole = 0;
                    struct gql_span part = {def.name.offset + done, n};
                    CN_TRY(gql_span_text(scanner, part, piece, (uint32_t)n, &whole));
                    match = whole == n && memcmp(piece, name + done, n) == 0;
                    done += n;
                }
            }
            if (match && len != 0) {
                *operation = ref;
                return CN_OK;
            }
            if (match) *operation = ref;
        }
        ref = def.next;
    }
    if (len != 0) return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_UNKNOWN_NAME, 0, "unknown operation name");
    if (count != 1) {
        *operation = 0;
        return gql_error(scanner->ctx, CN_ERR_SEMANTIC, CN_DIAG_OTHER, 0,
                         count == 0 ? "the document has no operation"
                                    : "the document has several operations: name the one to run");
    }
    return CN_OK;
}

struct arena_sink {
    struct val_sink sink;
    uint32_t len;
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 16];
};

static cn_status arena_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct arena_sink *out = (struct arena_sink *)sink;
    if (n > sizeof out->bytes - out->len) return CN_ERR_UNSUPPORTED;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

/* An SDL above the inline limit as a temp large value of bytes, written in pieces from the text. */
static cn_status sdl_to_lob(const struct run_ctx *run, const struct base_src *sdl, lob_loc *loc)
{
    struct lob_writer writer;
    struct lob_target target = {.ctx = run};
    uint8_t piece[1024];
    base_wcursor head = {piece, piece + sizeof piece};
    bool written = base_wr_leb128(&head, sdl->len);
    cn_status status = lob_write_begin(&writer, &target, FMT_TAG_BYTES);
    if (status == CN_OK)
        status = written ? lob_write(&writer, (cn_slice){piece, (uint64_t)(head.p - piece)}) : CN_ERR_INTERNAL;
    for (uint64_t off = 0; status == CN_OK && off < sdl->len;) {
        uint32_t n = 0;
        status = sdl->read_at(sdl, off, piece, sizeof piece, &n);
        if (status == CN_OK && n == 0) status = CN_ERR_IO;
        if (status == CN_OK) status = lob_write(&writer, (cn_slice){piece, n});
        off += n;
    }
    if (status == CN_OK) status = lob_write_end(&writer, loc);
    if (status != CN_OK) lob_write_abort(&writer);
    return status;
}

cn_status gql_schema_write(struct plan_arena *arena, const struct run_ctx *run, struct exec_lobs *lobs,
                           const struct base_src *sdl, plan_ref *root)
{
    struct arena_sink value = {.sink = {arena_sink_write}};
    uint8_t tag = FMT_TAG_BYTES;
    if (sdl->len <= FMT_INLINE_VALUE_MAX) {
        CN_TRY(lang_graphql_schema_encode(sdl, &value.sink));
    } else {
        // The constant is a LOB_REF head naming a temp large value of the statement, dropped with its other ones.
        lob_loc loc;
        CN_TRY(sdl_to_lob(run, sdl, &loc));
        cn_status status = lobs != nullptr ? exec_lob_ref(lobs, &loc) : CN_OK;
        base_wcursor out = {value.bytes + 1, value.bytes + sizeof value.bytes};
        if (status == CN_OK && !fmt_lob_write(&loc.lob, FMT_LOB_HEAD, &out)) status = CN_ERR_INTERNAL;
        if (status != CN_OK) {
            if (lobs == nullptr) lob_drop_temp(run, &loc);
            return status;
        }
        value.bytes[0] = FMT_TAG_LOB_REF;
        value.len = (uint32_t)(out.p - value.bytes);
        tag = FMT_TAG_LOB_REF;
    }
    plan_ref bytes = 0, expr = 0, catalog = 0, args = 0;
    CN_TRY(plan_arena_alloc(arena, value.len, &bytes));
    CN_TRY(gql_rec_put(arena, bytes, value.bytes, value.len));
    struct plan_expr text = {.kind = PLAN_EXPR_CONST, .type = {.tags = 1u << tag}, .arg = bytes, .aux = value.len};
    CN_TRY(gql_rec_new(arena, &text, sizeof text, &expr));
    CN_TRY(plan_list_append(arena, &args, expr));
    struct plan_catalog params = {.args = args, .op = PLAN_CATALOG_GRAPHQL_SCHEMA};
    CN_TRY(gql_rec_new(arena, &params, sizeof params, &catalog));
    CN_TRY(plan_node_new(arena, PLAN_OP_CATALOG, root));
    struct plan_node *node = nullptr;
    CN_TRY(plan_node_pin(arena, *root, &node));
    node->params = catalog;
    plan_node_unpin(arena, *root);
    return plan_effect_add(arena, *root, true, PLAN_EFFECT_CATALOG, PLAN_ID_ANY);
}

/* The descriptor is the SDL as one bytes value, or above the inline limit a large value of bytes; encoder and
 * decoder accept exactly the values this passes. */
static bool schema_value_ok(const val_ref *value)
{
    struct fmt_lob lob;
    memcpy(&lob, value->u.raw, sizeof lob);
    return (value->tag == FMT_TAG_BYTES && value->u.s.len > 0) ||
           (value->tag == FMT_TAG_LOB_REF && lob.inner_tag == FMT_TAG_BYTES && lob.len > FMT_INLINE_VALUE_MAX);
}

cn_status lang_graphql_schema_encode(const struct base_src *sdl, struct val_sink *out)
{
    uint8_t text[FMT_INLINE_VALUE_MAX];
    if (sdl->len == 0) return CN_ERR_ARGUMENT;
    // A larger schema is a large value, which only the writer of the database copy can reference.
    if (sdl->len > sizeof text) return CN_ERR_UNSUPPORTED;
    for (uint64_t off = 0; off < sdl->len;) {
        uint32_t n = 0;
        CN_TRY(sdl->read_at(sdl, off, text + off, (uint32_t)(sdl->len - off), &n));
        if (n == 0) return CN_ERR_IO;
        off += n;
    }
    val_ref value = {.tag = FMT_TAG_BYTES, .u.s = {text, sdl->len}};
    if (!schema_value_ok(&value)) return CN_ERR_ARGUMENT;
    return val_encode(&value, out);
}

bool lang_graphql_schema_decode(base_cursor *input, val_ref *sdl)
{
    base_cursor start = *input;
    if (val_decode(input, sdl) && schema_value_ok(sdl)) return true;
    *input = start;
    *sdl = (val_ref){0};
    return false;
}

static cn_status lob_src_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    const struct gql_lob_src *lob = src->ctx;
    *n = 0;
    if (off == src->len) return CN_OK;
    cn_status status = lob_read(lob->pool, lob->map, &lob->loc, lob->head + off, dst, cap, n);
    return status == CN_EOF ? CN_OK : status;
}

cn_status gql_lob_source(struct gql_lob_src *lob, struct base_src *out)
{
    // The content is a LEB128 length then the bytes: the one head size that adds up to the whole.
    uint64_t total = lob->loc.lob.len;
    for (lob->head = 1; lob->head <= 10 && lob->head < total; lob->head++) {
        if (base_leb128_size(total - lob->head) != lob->head) continue;
        *out = (struct base_src){.len = total - lob->head, .read_at = lob_src_read, .ctx = lob};
        return CN_OK;
    }
    return CN_ERR_CORRUPT_PAGE;
}
