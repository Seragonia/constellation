/* The stored schema: its descriptor, and the Catalog write of a type system document. */
#include "graphql_test.h"

#include "fmt_cursor.h"

struct bytes_sink {
    struct val_sink sink;
    uint8_t bytes[2048];
    uint32_t len;
};

static cn_status bytes_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct bytes_sink *out = (struct bytes_sink *)sink;
    if (n > sizeof out->bytes - out->len) return CN_ERR_ARGUMENT;
    memcpy(out->bytes + out->len, bytes, n);
    out->len += n;
    return CN_OK;
}

static cn_status encode_text(const char *text, uint64_t len, struct bytes_sink *out)
{
    cn_slice bytes = {(const uint8_t *)text, len};
    struct base_src src = base_src_slice(&bytes);
    *out = (struct bytes_sink){.sink = {bytes_write}};
    return lang_graphql_schema_encode(&src, &out->sink);
}

CN_TEST(u_graphql_schema_descriptor)
{
    static char big[FMT_INLINE_VALUE_MAX + 1];
    static struct bytes_sink out;
    const char *sdl = "type Person @node(label: \"Person\") { name: String }";
    CN_CHECK(encode_text(sdl, strlen(sdl), &out) == CN_OK);
    // Trailing bytes stay for the caller, because the decoder reads one value.
    out.bytes[out.len] = 0x55;
    base_cursor input = {out.bytes, out.bytes + out.len + 1};
    val_ref value;
    CN_CHECK(lang_graphql_schema_decode(&input, &value) && input.p == out.bytes + out.len);
    CN_CHECK(value.tag == FMT_TAG_BYTES && value.u.s.len == strlen(sdl) &&
             memcmp(value.u.s.ptr, sdl, value.u.s.len) == 0);

    CN_CHECK(encode_text("", 0, &out) == CN_ERR_ARGUMENT && out.len == 0);
    memset(big, 'a', sizeof big);
    CN_CHECK(encode_text(big, sizeof big, &out) == CN_ERR_UNSUPPORTED && out.len == 0);

    // Values that the encoder never writes: an empty value and another type, each refused with the cursor kept.
    static struct bytes_sink other;
    memset(&other, 0, sizeof other);
    other.sink.write = bytes_write;
    val_ref empty = {.tag = FMT_TAG_BYTES, .u.s = {(const uint8_t *)"", 0}};
    CN_CHECK(val_encode(&empty, &other.sink) == CN_OK);
    input = (base_cursor){other.bytes, other.bytes + other.len};
    CN_CHECK(!lang_graphql_schema_decode(&input, &value) && input.p == other.bytes && value.tag == 0);
    other.len = 0;
    val_ref number = {.tag = FMT_TAG_INTEGER, .u.i = 7};
    CN_CHECK(val_encode(&number, &other.sink) == CN_OK);
    input = (base_cursor){other.bytes, other.bytes + other.len};
    CN_CHECK(!lang_graphql_schema_decode(&input, &value) && input.p == other.bytes);
}

static void schema_write_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    static const char sdl[] = "type Person @node(label: \"Person\") { name: String }";
    cn_slice bytes = {(const uint8_t *)sdl, sizeof sdl - 1};
    struct base_src src = base_src_slice(&bytes);
    plan_ref root = 0, expr_ref = 0;
    CN_CHECK(gql_schema_write(&test->arena, &test->base.ctx, nullptr, &src, &root) == CN_OK && root != 0);
    struct plan_node node;
    struct plan_node *pinned = nullptr;
    CN_CHECK(plan_node_pin(&test->arena, root, &pinned) == CN_OK);
    node = *pinned;
    plan_node_unpin(&test->arena, root);
    CN_CHECK(node.op == PLAN_OP_CATALOG && node.writes.inline_entries[0].kind == PLAN_EFFECT_CATALOG);
    CN_CHECK(node.writes.inline_entries[0].id == PLAN_ID_ANY && node.reads.inline_entries[0].kind == 0);
    struct plan_catalog catalog;
    void *raw = nullptr;
    CN_CHECK(plan_arena_pin(&test->arena, node.params, &raw) == CN_OK);
    memcpy(&catalog, raw, sizeof catalog);
    plan_arena_unpin(&test->arena, node.params);
    uint64_t count = 0;
    CN_CHECK(catalog.op == PLAN_CATALOG_GRAPHQL_SCHEMA && plan_list_count(&test->arena, catalog.args, &count) == CN_OK);
    CN_CHECK(count == 1 && plan_list_get(&test->arena, catalog.args, 0, &expr_ref) == CN_OK);
    struct plan_expr expr;
    CN_CHECK(plan_arena_pin(&test->arena, expr_ref, &raw) == CN_OK);
    memcpy(&expr, raw, sizeof expr);
    plan_arena_unpin(&test->arena, expr_ref);
    CN_CHECK(expr.kind == PLAN_EXPR_CONST && expr.type.tags == 1u << FMT_TAG_BYTES);
    // The constant is the stored descriptor itself, and it decodes back to the SDL.
    static uint8_t encoded[FMT_INLINE_VALUE_MAX + 16];
    CN_CHECK(expr.aux <= sizeof encoded && plan_arena_pin(&test->arena, expr.arg, &raw) == CN_OK);
    memcpy(encoded, raw, expr.aux);
    plan_arena_unpin(&test->arena, expr.arg);
    base_cursor input = {encoded, encoded + expr.aux};
    val_ref value;
    CN_CHECK(lang_graphql_schema_decode(&input, &value) && input.p == input.end);
    CN_CHECK(value.u.s.len == sizeof sdl - 1 && memcmp(value.u.s.ptr, sdl, value.u.s.len) == 0);
}

CN_TEST(u_graphql_schema_write)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, schema_write_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}

/* An SDL above the inline limit: the constant of the write is the LOB_REF head of a temp large value that holds the
 * whole text, and the validator of the descriptor accepts a large value of bytes only. */
static void schema_large_body(void *arg, uint32_t, int *failed)
{
    struct plan_test *test = arg;
    enum : uint32_t { SDL_BYTES = 5000 };
    static char sdl[SDL_BYTES], back[SDL_BYTES];
    static const char head[] = "type Person @node { name: String }\n";
    memcpy(sdl, head, sizeof head - 1);
    memset(sdl + sizeof head - 1, ' ', SDL_BYTES - (sizeof head - 1));
    cn_slice bytes = {(const uint8_t *)sdl, SDL_BYTES};
    struct base_src src = base_src_slice(&bytes);
    plan_ref root = 0, expr_ref = 0;
    CN_CHECK(gql_schema_write(&test->arena, &test->base.ctx, nullptr, &src, &root) == CN_OK);
    struct plan_node node;
    struct plan_catalog catalog;
    struct plan_expr expr;
    static uint8_t encoded[64];
    CN_CHECK(plan_arena_read(&test->arena, root, &node, sizeof node) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, node.params, &catalog, sizeof catalog) == CN_OK);
    CN_CHECK(plan_list_get(&test->arena, catalog.args, 0, &expr_ref) == CN_OK);
    CN_CHECK(plan_arena_read(&test->arena, expr_ref, &expr, sizeof expr) == CN_OK);
    CN_CHECK(expr.type.tags == 1u << FMT_TAG_LOB_REF && expr.aux <= sizeof encoded);
    CN_CHECK(plan_arena_read(&test->arena, expr.arg, encoded, (uint32_t)expr.aux) == CN_OK);
    base_cursor input = {encoded, encoded + expr.aux};
    val_ref value;
    CN_CHECK(lang_graphql_schema_decode(&input, &value) && value.tag == FMT_TAG_LOB_REF);
    static struct gql_lob_src lob;
    lob = (struct gql_lob_src){.pool = test->base.ctx.pool};
    memcpy(&lob.loc.lob, value.u.raw, sizeof lob.loc.lob);
    lob.loc.file = tmp_space_slot(test->base.ctx.temp);
    lob.loc.lease = buf_file_lease(test->base.ctx.pool, lob.loc.file);
    // Content: LEB128 length, then bytes.
    CN_CHECK(lob.loc.lob.len == SDL_BYTES + base_leb128_size(SDL_BYTES) && lob.loc.lob.inner_tag == FMT_TAG_BYTES);
    struct base_src read;
    CN_CHECK(gql_lob_source(&lob, &read) == CN_OK && read.len == SDL_BYTES);
    for (uint64_t off = 0; off < SDL_BYTES;) {
        uint32_t n = 0;
        CN_CHECK(read.read_at(&read, off, (uint8_t *)back + off, (uint32_t)(SDL_BYTES - off), &n) == CN_OK && n > 0);
        off += n;
    }
    CN_CHECK(memcmp(back, sdl, SDL_BYTES) == 0);
    lob_drop_temp(&test->base.ctx, &lob.loc);

    // A database large value of bytes passes. One of strings, or one at the inline size, does not.
    struct fmt_lob stored = {.root = {.page_id = 5}, .len = SDL_BYTES, .depth = 1, .inner_tag = FMT_TAG_BYTES};
    for (int i = 0; i < 3; i++) {
        if (i == 1) stored.inner_tag = FMT_TAG_STRING;
        if (i == 2) stored = (struct fmt_lob){.root = {.page_id = 5}, .len = 1000, .inner_tag = FMT_TAG_BYTES};
        base_wcursor out = {encoded + 1, encoded + sizeof encoded};
        encoded[0] = FMT_TAG_LOB_REF;
        CN_CHECK(fmt_lob_write(&stored, FMT_LOB_HEAD, &out));
        input = (base_cursor){encoded, out.p};
        CN_CHECK(lang_graphql_schema_decode(&input, &value) == (i == 0));
    }
}

CN_TEST(u_graphql_schema_large)
{
    struct plan_test test;
    CN_CHECK(plan_test_start(&test, 0) == CN_OK);
    CN_CHECK(buf_test_run(&test.base.base, 1, schema_large_body, &test));
    CN_CHECK(plan_test_close(&test));
    plan_test_stop(&test);
}
