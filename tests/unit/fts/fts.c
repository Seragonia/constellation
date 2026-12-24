/* Full-text pieces against their references: the tokenizers against SQLite FTS5 for any split of the text, BM25 against
 * Python's steps, the catalog codec, and the events and refusals of the query parser. */
#include <string.h>

#include "cn_test.h"
#include "exec.h"
#include "fts_internal.h"
#include "mem.h"

#include "fts_cases.inc"

struct fts_config {
    const char *tokenchars;
    const char *separators;
    uint32_t tokenchars_len;
    uint32_t separators_len;
    uint8_t kind, remove_diacritics, case_sensitive;
};
struct fts_text {
    const char *text;
    uint32_t config;
    uint32_t len;
    uint32_t first;
    uint32_t count;
};
struct fts_token {
    const char *bytes;
    uint32_t len;
    uint64_t pos;
};
struct fts_score {
    uint64_t n, total, df, tf, dl, want;
};

static const struct fts_config configs[] = {FTS_CONFIGS};
static const struct fts_text texts[] = {FTS_TEXTS};
static const struct fts_token tokens[] = {FTS_TOKENS};
static const struct fts_score scores[] = {FTS_SCORES};

static struct fts_tok_spec spec_of(const struct fts_config *config)
{
    return (struct fts_tok_spec){.kind = config->kind,
                                 .remove_diacritics = config->remove_diacritics,
                                 .case_sensitive = config->case_sensitive != 0,
                                 .tokenchars = {(const uint8_t *)config->tokenchars, config->tokenchars_len},
                                 .separators = {(const uint8_t *)config->separators, config->separators_len}};
}

/* Checks each emitted token against the expected list. */
struct token_check {
    const struct fts_text *text;
    uint32_t seen;
    bool wrong;
};

static cn_status check_token(void *ctx, const val_ref *token, uint64_t pos)
{
    struct token_check *check = ctx;
    const struct fts_token *want = &tokens[check->text->first + check->seen];
    if (check->seen >= check->text->count || token->tag != FMT_TAG_STRING || token->u.s.len != want->len ||
        memcmp(token->u.s.ptr, want->bytes, want->len) != 0 || pos != want->pos || pos != check->seen)
        check->wrong = true;
    check->seen++;
    return CN_OK;
}

struct tok_runtime {
    mem_runtime *runtime;
    mem_account account;
    struct base_error error;
    struct run_ctx ctx;
};

static uint64_t no_fixed_bytes(uint32_t, uint32_t, uint32_t, void *)
{
    return 0;
}

static bool tok_runtime_open(struct tok_runtime *run)
{
    *run = (struct tok_runtime){0};
    static const struct mem_terms terms = {.fixed_bytes = no_fixed_bytes};
    if (mem_runtime_init(256ull << 20, 1, MEM_SCOPE_ENGINE, &terms, &run->runtime, &run->error) != CN_OK ||
        mem_account_open(run->runtime, 2, 2, &run->account) != CN_OK)
        return false;
    run->ctx = (struct run_ctx){.runtime = run->runtime, .account = run->account, .error = &run->error};
    return true;
}

static void tok_runtime_close(struct tok_runtime *run)
{
    mem_account_close(run->runtime, run->account);
    mem_runtime_deinit(run->runtime);
}

CN_TEST(u_fts_tokenizer_oracle)
{
    static struct tok_runtime run;
    CN_CHECK(tok_runtime_open(&run));
    for (uint32_t ti = 0; ti < sizeof texts / sizeof texts[0]; ti++) {
        const struct fts_text *text = &texts[ti];
        struct fts_tok_spec spec = spec_of(&configs[text->config]);
        struct fts_tok tok;
        CN_CHECK(fts_tok_open(&tok, &spec, &run.ctx) == CN_OK);
        // The whole text, then pieces of 1 to 7 bytes that cut UTF-8 sequences.
        for (uint32_t piece = 0; piece < 8; piece++) {
            struct token_check check = {.text = text};
            uint32_t offset = 0;
            do {
                uint32_t take = piece == 0 || text->len - offset < piece ? text->len - offset : piece;
                CN_CHECK(fts_tokenize(&tok, (cn_slice){(const uint8_t *)text->text + offset, take},
                                      offset + take == text->len, check_token, &check) == CN_OK);
                offset += take;
            } while (offset < text->len);
            if (check.wrong || check.seen != text->count)
                printf("  text %u piece %u: %u tokens\n", ti, piece, check.seen);
            CN_CHECK(!check.wrong && check.seen == text->count);
        }
        val_ref value = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)text->text, text->len}};
        struct token_check check = {.text = text};
        uint64_t count = 0;
        CN_CHECK(fts_tokenize_value(&tok, &value, check_token, &check, &count) == CN_OK);
        CN_CHECK(!check.wrong && count == text->count);
        fts_tok_close(&tok);
    }
    tok_runtime_close(&run);
}

static cn_status count_token(void *ctx, const val_ref *, uint64_t)
{
    (*(uint32_t *)ctx)++;
    return CN_OK;
}

CN_TEST(u_fts_tokenizer_refuse)
{
    // Ill-formed UTF-8, whole or cut at the end, is refused, and the tokenizer then takes the next text.
    static struct tok_runtime run;
    CN_CHECK(tok_runtime_open(&run));
    struct fts_tok_spec spec = {.kind = FTS_TOK_UNICODE61};
    struct fts_tok tok;
    CN_CHECK(fts_tok_open(&tok, &spec, &run.ctx) == CN_OK);
    static const char *const bad[] = {"ab\xC0\x80", "ab\xED\xA0\x80", "\xF5\x80\x80\x80", "abc\xE2\x82", "\x80"};
    uint32_t n = 0;
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CN_CHECK(fts_tokenize(&tok, (cn_slice){(const uint8_t *)bad[i], strlen(bad[i])}, true, count_token, &n) ==
                 CN_ERR_ARGUMENT);
    n = 0;
    CN_CHECK(fts_tokenize(&tok, (cn_slice){(const uint8_t *)"one two", 7}, true, count_token, &n) == CN_OK && n == 2);
    val_ref number = {.tag = FMT_TAG_INTEGER};
    uint64_t count = 0;
    CN_CHECK(fts_tokenize_value(&tok, &number, count_token, &n, &count) == CN_ERR_TYPE);
    fts_tok_close(&tok);
    tok_runtime_close(&run);
}

CN_TEST(u_fts_score_formula)
{
    for (uint32_t i = 0; i < sizeof scores / sizeof scores[0]; i++) {
        const struct fts_score *one = &scores[i];
        double got = fts_bm25(one->n, one->total, fts_bm25_idf(one->n, one->df), one->tf, one->dl);
        uint64_t bits;
        memcpy(&bits, &got, sizeof bits);
        CN_CHECK(bits == one->want);
    }
}

CN_TEST(u_fts_spec_codec)
{
    static uint8_t out[FTS_SPEC_MAX + 1];
    uint32_t len = 0;
    struct fts_tok_spec back;
    for (uint32_t i = 0; i < sizeof configs / sizeof configs[0]; i++) {
        struct fts_tok_spec spec = spec_of(&configs[i]);
        CN_CHECK(fts_spec_encode(&spec, out, &len) == CN_OK);
        CN_CHECK(fts_spec_decode((cn_slice){out, len}, &back) == CN_OK);
        CN_CHECK(back.kind == spec.kind && back.remove_diacritics == spec.remove_diacritics &&
                 back.case_sensitive == spec.case_sensitive && back.tokenchars.len == spec.tokenchars.len &&
                 back.separators.len == spec.separators.len &&
                 memcmp(back.tokenchars.ptr, spec.tokenchars.ptr, spec.tokenchars.len) == 0);
        // Every cut of the bytes is refused, and so is a trailing byte.
        for (uint32_t cut = 0; cut < len; cut++)
            CN_CHECK(fts_spec_decode((cn_slice){out, cut}, &back) == CN_ERR_CORRUPT_PAGE);
        out[len] = 0;
        CN_CHECK(fts_spec_decode((cn_slice){out, len + 1}, &back) == CN_ERR_CORRUPT_PAGE);
    }
    static const uint8_t ok[] = {FTS_TOKENIZER_VERSION, FTS_FORMAT_VERSION, FTS_TOK_PORTER, 2, 0, 1, '-', 1, '.'};
    CN_CHECK(fts_spec_decode((cn_slice){ok, sizeof ok}, &back) == CN_OK && back.tokenchars.ptr[0] == '-');
    // Unknown kinds and options, diacritics or characters on a trigram, case sensitivity on words, a character in both
    // lists, ill-formed UTF-8 and a zero character.
    static const struct fts_tok_spec bad[] = {
        {.kind = 0},
        {.kind = 4},
        {.kind = FTS_TOK_UNICODE61, .remove_diacritics = 3},
        {.kind = FTS_TOK_UNICODE61, .case_sensitive = true},
        {.kind = FTS_TOK_TRIGRAM, .remove_diacritics = 1},
        {.kind = FTS_TOK_TRIGRAM, .tokenchars = {(const uint8_t *)"-", 1}},
        {.kind = FTS_TOK_UNICODE61, .tokenchars = {(const uint8_t *)"a-", 2}, .separators = {(const uint8_t *)"-", 1}},
        {.kind = FTS_TOK_UNICODE61, .tokenchars = {(const uint8_t *)"\xC3", 1}},
        {.kind = FTS_TOK_UNICODE61, .separators = {(const uint8_t *)"\0", 1}},
    };
    for (uint32_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CN_CHECK(fts_spec_encode(&bad[i], out, &len) == CN_ERR_ARGUMENT);
    static const uint8_t corrupt[][6] = {
        {1, 1, FTS_TOK_TRIGRAM, 0, 2, 0}, {1, 1, FTS_TOK_UNICODE61, 0, 0, 5}, {1, 1, 9, 0, 0, 0}};
    for (uint32_t i = 0; i < 3; i++) CN_CHECK(fts_spec_decode((cn_slice){corrupt[i], 6}, &back) == CN_ERR_CORRUPT_PAGE);
}

/* Options of another tokenizer version or index format version are refused by the search, the build and the decoder
 * alike, before anything is allocated. */
CN_TEST(u_fts_version_refuse)
{
    static uint8_t bytes[FTS_SPEC_MAX];
    uint32_t len = 0;
    const struct fts_tok_spec spec = {.kind = FTS_TOK_UNICODE61};
    CN_CHECK(fts_spec_encode(&spec, bytes, &len) == CN_OK && bytes[0] == FTS_TOKENIZER_VERSION &&
             bytes[1] == FTS_FORMAT_VERSION);
    static struct exec_ctx none;
    static struct fts_query query;
    static struct fts_build build;
    const val_ref text = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"a", 1}};
    for (uint32_t at = 0; at < 2; at++) {
        bytes[at]++;
        const struct cat_index index = {.id = 1, .graph = 1, .spec = {bytes, len}, .index_kind = CAT_INDEX_FTS};
        struct fts_tok_spec back;
        struct base_error err = {0};
        CN_CHECK(fts_spec_decode(index.spec, &back) == CN_ERR_INDEX_VERSION);
        CN_CHECK(fts_query_open(&query, &none, &index, &text, true, false, 0, &err) == CN_ERR_INDEX_VERSION);
        CN_CHECK(fts_query_open(&query, &none, &index, &text, false, false, 0, &err) == CN_ERR_INDEX_VERSION);
        CN_CHECK(fts_build_open(&build, &none, &index) == CN_ERR_INDEX_VERSION);
        fts_build_close(&build);
        // A version that is cut short is damage, not another version.
        CN_CHECK(fts_spec_decode((cn_slice){bytes, 1}, &back) == CN_ERR_CORRUPT_PAGE);
        bytes[at]--;
    }
}

/* The events of a parse as text, separated by spaces: T[bytes] with Q for quoted and * for a prefix, N( and
 * N)distance/phrases, ALL, AND, OR, NOT. */
struct parse_out {
    char text[512];
    uint32_t len;
    uint64_t words[8];
    uint32_t depth;
    uint64_t first_position;
};

static void put(struct parse_out *out, const char *text, size_t len)
{
    CN_ASSERT(out->len + len < sizeof out->text);
    memcpy(out->text + out->len, text, len);
    out->len += (uint32_t)len;
    out->text[out->len] = 0;
}

static cn_status record(void *ctx, const struct fts_expr_event *event)
{
    struct parse_out *out = ctx;
    static const char *const names[] = {
        [FTS_EXPR_ALL] = "ALL", [FTS_EXPR_AND] = "AND", [FTS_EXPR_OR] = "OR", [FTS_EXPR_NOT] = "NOT"};
    char number[48] = {0};
    if (out->len > 0 && event->kind != FTS_EXPR_TERM_BYTES && event->kind != FTS_EXPR_TERM_END) put(out, " ", 1);
    switch (event->kind) {
    case FTS_EXPR_TERM_BEGIN: put(out, event->flags & FTS_EXPR_QUOTED ? "Q[" : "T[", 2); break;
    case FTS_EXPR_TERM_BYTES: put(out, (const char *)event->bytes.ptr, event->bytes.len); break;
    case FTS_EXPR_TERM_END:
        put(out, (event->flags & FTS_EXPR_PREFIX) != 0 ? "*]" : "]", (event->flags & FTS_EXPR_PREFIX) != 0 ? 2 : 1);
        break;
    case FTS_EXPR_NEAR_BEGIN: put(out, "N(", 2); break;
    case FTS_EXPR_NEAR_END:
        put(out, number,
            (size_t)snprintf(number, sizeof number, "N)%llu/%llu", (unsigned long long)event->number,
                             (unsigned long long)event->count));
        break;
    default: put(out, names[event->kind], strlen(names[event->kind])); break;
    }
    return CN_OK;
}

static cn_status push_word(void *ctx, uint64_t word)
{
    struct parse_out *out = ctx;
    if (out->depth == 8) return CN_ERR_MEMORY_LIMIT;
    out->words[out->depth++] = word;
    return CN_OK;
}

static cn_status pop_word(void *ctx, uint64_t *word)
{
    struct parse_out *out = ctx;
    if (out->depth == 0) return CN_EOF;
    *word = out->words[--out->depth];
    return CN_OK;
}

/* Parses text in pieces of piece bytes (0 for the whole text at once). */
static cn_status parse(const char *text, uint32_t piece, struct parse_out *out, struct base_error *err)
{
    *out = (struct parse_out){0};
    struct fts_expr parser;
    fts_expr_init(&parser, &(struct fts_expr_stack){push_word, pop_word, out}, record, out);
    size_t len = strlen(text), offset = 0;
    cn_status status;
    do {
        size_t take = piece == 0 || len - offset < piece ? len - offset : piece;
        status = fts_expr_feed(&parser, (cn_slice){(const uint8_t *)text + offset, take}, offset + take == len, err);
        offset += take;
    } while (status == CN_OK && offset < len);
    return status;
}

CN_TEST(u_fts_query_parse)
{
    static const struct {
        const char *text, *events;
    } cases[] = {
        {"alpha", "T[alpha]"},
        {"a b", "T[a] T[b] AND"},
        {"a OR b AND c", "T[a] T[b] T[c] AND OR"},
        {"a AND b OR c", "T[a] T[b] AND T[c] OR"},
        {"a NOT b AND c", "T[a] T[b] NOT T[c] AND"},
        {"a OR b NOT c", "T[a] T[b] T[c] NOT OR"},
        {"(a OR b) c", "T[a] T[b] OR T[c] AND"},
        {"a (b OR c)", "T[a] T[b] T[c] OR AND"},
        {"NOT a", "ALL T[a] NOT"},
        {"a AND NOT b", "T[a] ALL T[b] NOT AND"},
        {"NOT a NOT b", "ALL T[a] NOT T[b] NOT"},
        {"\"new york\" city", "Q[new york] T[city] AND"},
        {"\"say \"\"hi\"\"\"", "Q[say \"hi\"]"},
        {"pre* x", "T[pre*] T[x] AND"},
        {"\"pre fix\"*", "Q[pre fix*]"},
        {"NEAR(a b)", "N( T[a] T[b] N)10/2"},
        {"NEAR(a \"b c\" d, 3)", "N( T[a] Q[b c] T[d] N)3/3"},
        {"x NEAR(a b,0) y", "T[x] N( T[a] T[b] N)0/2 AND T[y] AND"},
        {"NEAR a", "T[NEAR] T[a] AND"},
        {"NEAR", "T[NEAR]"},
        {"near(a b)", "T[near] T[a] T[b] AND AND"},
        {"ANDROID or NOTE", "T[ANDROID] T[or] AND T[NOTE] AND"},
        {"caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC", "T[caf\xC3\xA9] T[\xE6\x97\xA5\xE6\x9C\xAC] AND"},
        {"((((((((((((((((((((((((a))))))))))))))))))))))))", "T[a]"},
        {"  a\t\nb  ", "T[a] T[b] AND"},
        {"", nullptr},
    };
    static const struct {
        const char *text, *message;
        uint64_t position;
    } refusals[] = {
        {"", "fts.query: expected a term", 0},
        {"a AND", "fts.query: expected a term", 5},
        {"OR a", "fts.query: expected a term", 0},
        {"a OR OR b", "fts.query: expected a term", 5},
        {"a NOT NOT b", "fts.query: expected a term", 6},
        {"(a", "fts.query: unbalanced parenthesis", 2},
        {"a)", "fts.query: unbalanced parenthesis", 1},
        {"()", "fts.query: expected a term", 1},
        {"\"open", "fts.query: the phrase is not closed", 0},
        {"a + b", "fts.query: unexpected character", 2},
        {"a * b", "fts.query: unexpected character", 2},
        {"NEAR(a)", "fts.query: NEAR needs two phrases or more", 6},
        {"NEAR(a b", "fts.query: NEAR is not closed", 8},
        {"NEAR(a AND b)", "fts.query: NEAR takes phrases only", 7},
        {"NEAR(a b, x)", "fts.query: expected a NEAR distance", 10},
        {"NEAR(a b, 3 4)", "fts.query: expected ')' after the NEAR distance", 12},
        {"NEAR(a b, 99999999999999999999)", "fts.query: NEAR distance is too large", 10},
        {"NEAR(a (b))", "fts.query: unexpected character", 7},
    };
    struct parse_out whole, split;
    struct base_error err;
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0] && cases[i].events != nullptr; i++)
        for (uint32_t piece = 0; piece < 5; piece++) {
            CN_CHECK(parse(cases[i].text, piece, piece == 0 ? &whole : &split, &err) == CN_OK);
            if (piece == 0 && strcmp(whole.text, cases[i].events) != 0)
                printf("  %s -> %s\n", cases[i].text, whole.text);
            CN_CHECK(strcmp((piece == 0 ? &whole : &split)->text, cases[i].events) == 0);
        }
    for (uint32_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++)
        for (uint32_t piece = 0; piece < 4; piece++) {
            err = (struct base_error){0};
            CN_CHECK(parse(refusals[i].text, piece, &whole, &err) == CN_ERR_SYNTAX);
            if (strcmp(err.message, refusals[i].message) != 0 || err.position != refusals[i].position)
                printf("  %s -> %s at %llu\n", refusals[i].text, err.message, (unsigned long long)err.position);
            CN_CHECK(strcmp(err.message, refusals[i].message) == 0 && err.position == refusals[i].position);
        }
    // 21 groups fit in the parser's word. Deeper ones spill to the stack, which can refuse.
    char deep[2 * 200 + 2];
    for (uint32_t depth = 20; depth <= 200; depth += 30) {
        memset(deep, '(', depth);
        deep[depth] = 'a';
        memset(deep + depth + 1, ')', depth);
        deep[2 * depth + 1] = 0;
        cn_status status = parse(deep, 3, &whole, &err);
        CN_CHECK(depth <= 21 * 9 ? status == CN_OK && strcmp(whole.text, "T[a]") == 0 && whole.depth == 0
                                 : status == CN_ERR_MEMORY_LIMIT);
    }
}
