/* Tokens past an inline value come out as temp large values, and a text stored as a large value tokenizes as the same
 * text inline; errors and refusals give every temp page back. */
#include <string.h>

#include "bt.h"
#include "fts.h"
#include "tmp_test.h"

enum : uint32_t { TEXT_MAX = 16384, TOKENS_MAX = 16 };

struct got_token {
    uint32_t at, len;
    uint64_t pos;
    bool large;
};

static struct tmp_test lob_test;
static struct val_builder builder;
static uint8_t text[TEXT_MAX], arena[TEXT_MAX];
static struct got_token got[TOKENS_MAX];
static uint32_t n_got, arena_used, fail_at = UINT32_MAX;

static cn_status keep_token(void *, const val_ref *token, uint64_t pos)
{
    if (n_got == fail_at) return CN_ERR_CANCELLED;
    struct got_token *out = &got[n_got++];
    *out = (struct got_token){.at = arena_used, .pos = pos, .large = token->tag == FMT_TAG_LOB_REF};
    if (!out->large) {
        memcpy(arena + arena_used, token->u.s.ptr, token->u.s.len);
        out->len = (uint32_t)token->u.s.len;
    } else {
        struct val_reader reader;
        CN_TRY(val_reader_open(&reader, token, &lob_test.ctx));
        for (uint32_t read_n = 0;; out->len += read_n) {
            const cn_status status =
                val_reader_read(&reader, arena + arena_used + out->len, TEXT_MAX - arena_used - out->len, &read_n);
            if (status == CN_EOF) break;
            CN_TRY(status);
        }
    }
    arena_used += out->len;
    return CN_OK;
}

static uint32_t append(uint32_t len, const char *piece, uint32_t times)
{
    for (uint32_t i = 0; i < times; i++)
        for (const char *at = piece; *at != 0; at++) text[len++] = (uint8_t)*at;
    return len;
}

/* Token i is times copies of piece, a large value past 1,000 bytes. */
static bool token_is(uint32_t index, const char *piece, uint32_t times)
{
    const struct got_token *token = &got[index];
    uint32_t len = (uint32_t)strlen(piece);
    if (token->pos != index || token->len != len * times || token->large != (token->len > FMT_INLINE_VALUE_MAX))
        return false;
    for (uint32_t i = 0; i < times; i++)
        if (memcmp(arena + token->at + (size_t)i * len, piece, len) != 0) return false;
    return true;
}

static const struct {
    const char *piece;
    uint32_t times;
} want[] = {{"alpha", 1}, {"\xD0\xB6", 700}, {"beta", 1}, {"x", 1000},
            {"y", 1001},  {"gamma", 1},      {"q", 9000}, {"end", 1}};
enum : uint32_t { N_WANT = sizeof want / sizeof want[0] };

static bool tokens_right(void)
{
    if (n_got != N_WANT) return false;
    for (uint32_t i = 0; i < N_WANT; i++)
        if (!token_is(i, want[i].piece, want[i].times)) return false;
    return true;
}

static cn_status large_text(uint32_t len, uint8_t inner_tag, val_ref *out)
{
    cn_status status = val_builder_init(&builder, &lob_test.ctx, inner_tag);
    if (status == CN_OK) status = val_builder_append(&builder, (cn_slice){text, len});
    if (status == CN_OK) status = val_builder_finish(&builder, out);
    val_builder_close(&builder);
    return status == CN_OK && out->tag != FMT_TAG_LOB_REF ? CN_ERR_INTERNAL : status;
}

static void drop(const val_ref *value)
{
    lob_loc loc;
    memcpy(&loc, value->u.raw, sizeof loc);
    lob_drop_temp(&lob_test.ctx, &loc);
}

static void reset(void)
{
    n_got = arena_used = 0;
    fail_at = UINT32_MAX;
}

static void large_body(void *, uint32_t, int *failed)
{
    struct tmp_stats start = tmp_test_stats(&lob_test);
    uint32_t slabs = tmp_test_slabs(&lob_test);
    uint32_t len = 0;
    for (uint32_t i = 0; i < N_WANT; i++) len = append(append(len, want[i].piece, want[i].times), " ", 1);
    const struct fts_tok_spec spec = {.kind = FTS_TOK_UNICODE61, .remove_diacritics = 1};
    struct fts_tok tok;
    CN_CHECK(fts_tok_open(&tok, &spec, &lob_test.ctx) == CN_OK);
    // Inline text in pieces of 97 bytes, then the same text as a large value.
    reset();
    for (uint32_t at = 0; at < len; at += 97) {
        uint32_t take = len - at < 97 ? len - at : 97;
        CN_CHECK(fts_tokenize(&tok, (cn_slice){text + at, take}, at + take == len, keep_token, nullptr) == CN_OK);
    }
    CN_CHECK(tokens_right());
    val_ref value;
    CN_CHECK(large_text(len, FMT_TAG_STRING, &value) == CN_OK);
    reset();
    uint64_t count = 0;
    CN_CHECK(fts_tokenize_value(&tok, &value, keep_token, nullptr, &count) == CN_OK);
    CN_CHECK(count == N_WANT && tokens_right());
    // When the emit of a large token fails, the error comes back and the next text starts clean.
    for (uint32_t stop = 4; stop <= 6; stop += 2) {
        reset();
        fail_at = stop;
        CN_CHECK(fts_tokenize_value(&tok, &value, keep_token, nullptr, &count) == CN_ERR_CANCELLED);
    }
    drop(&value);
    CN_CHECK(large_text(len, FMT_TAG_BYTES, &value) == CN_OK);
    CN_CHECK(fts_tokenize_value(&tok, &value, keep_token, nullptr, &count) == CN_ERR_TYPE);
    drop(&value);
    // Ill-formed UTF-8 inside a large token aborts its writer.
    len = append(append(0, "a", 1500), "\xFF", 1);
    reset();
    CN_CHECK(fts_tokenize(&tok, (cn_slice){text, len}, true, keep_token, nullptr) == CN_ERR_ARGUMENT && n_got == 0);
    reset();
    CN_CHECK(fts_tokenize(&tok, (cn_slice){text, len - 1}, false, keep_token, nullptr) == CN_OK);
    fts_tok_close(&tok);
    CN_CHECK(tmp_test_stats(&lob_test).extents_used == start.extents_used);
    CN_CHECK(tmp_test_slabs(&lob_test) == slabs);
}

CN_TEST(u_fts_large_token)
{
    CN_CHECK(tmp_test_start(&lob_test, 1, 0) == CN_OK);
    lob_test.ctx.runtime = lob_test.base.runtime;
    CN_CHECK(buf_test_run(&lob_test.base, 1, large_body, nullptr));
    tmp_test_stop(&lob_test);
}
