/* The GraphQL front end object and the stored schema's descriptor. */
#include "graphql_test.h"

#include "exec.h"

CN_TEST(u_graphql_frontend_table)
{
    const struct lang_frontend *frontend = &lang_graphql_frontend;
    CN_CHECK(frontend->lang == CN_LANG_GRAPHQL && strcmp(frontend->name, "graphql") == 0);
    CN_CHECK(frontend->state_bytes > 0 && frontend->state_bytes <= LANG_FRONTEND_STATE_MAX);
    CN_CHECK(frontend->step != nullptr && frontend->quote_name != nullptr);
    CN_CHECK(frontend->scan.ident_class == LANG_IDENT_ASCII && (frontend->scan.flags & LANG_SCAN_KEYWORDS_FOLD) == 0);
    for (uint32_t i = 0; i < frontend->scan.keyword_count; i++) {
        CN_CHECK(frontend->scan.keywords[i].reserved == 0 && frontend->scan.keywords[i].token == GQL_K_DIRECTIVE + i);
        if (i > 0) CN_CHECK(strcmp(frontend->scan.keywords[i - 1].text, frontend->scan.keywords[i].text) < 0);
    }
    for (uint32_t i = 1; i < frontend->scan.punct_count; i++)
        CN_CHECK(strlen(frontend->scan.puncts[i - 1].text) >= strlen(frontend->scan.puncts[i].text));
    for (uint32_t i = 0; i < frontend->error_count; i++) {
        CN_CHECK(frontend->errors[i].detail > EXEC_DETAIL_NONE && frontend->errors[i].detail < EXEC_DETAIL_COUNT);
        if (i > 0) CN_CHECK(frontend->errors[i - 1].detail < frontend->errors[i].detail);
    }
    CN_CHECK(frontend->production_count == GQL_GRAMMAR_COUNT && frontend->grammar == gql_grammar);
    CN_CHECK(frontend->sem.result_kind == PLAN_RESULT_TREE && frontend->sem.error_scope == PLAN_ERRORS_FIELD);
}

struct bytes_sink {
    struct val_sink sink;
    uint8_t bytes[256];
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

static cn_status quote_text(const char *text, struct bytes_sink *out)
{
    cn_slice bytes = {(const uint8_t *)text, strlen(text)};
    struct base_src src = base_src_slice(&bytes);
    *out = (struct bytes_sink){.sink = {bytes_write}};
    return lang_graphql_frontend.quote_name(&src, &out->sink);
}

CN_TEST(u_graphql_quote_name)
{
    static struct bytes_sink out;
    CN_CHECK(quote_text("_Person2", &out) == CN_OK && out.len == 8 && memcmp(out.bytes, "_Person2", 8) == 0);
    CN_CHECK(quote_text("2x", &out) == CN_ERR_UNSUPPORTED);
    CN_CHECK(quote_text("a-b", &out) == CN_ERR_UNSUPPORTED);
    CN_CHECK(quote_text("", &out) == CN_ERR_UNSUPPORTED);
}
