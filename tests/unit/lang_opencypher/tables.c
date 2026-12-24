/* u_cypher_tables: the keyword, punctuation and error tables keep the order that the scanner and lang_error_find rely
 * on, and quote_name round-trips backticks. */
#include "cypher_test.h"

#include "exec.h"

CN_TEST(u_cypher_tables)
{
    for (uint32_t i = 0; i < cy_keyword_count; i++) {
        CN_CHECK(cy_keywords[i].token == LANG_TOK_KEYWORD + i);
        if (i > 0) CN_CHECK(strcmp(cy_keywords[i - 1].text, cy_keywords[i].text) < 0);
    }
    bool single = false;
    for (uint32_t i = 0; i < cy_punct_count; i++) {
        size_t len = strlen(cy_puncts[i].text);
        if (len == 1) single = true;
        CN_CHECK(!single || len == 1); // longest first
        for (uint32_t j = 0; j < i; j++) CN_CHECK(cy_puncts[j].kind != cy_puncts[i].kind);
    }
    for (uint32_t i = 1; i < cy_error_count; i++) {
        const struct lang_error_map *before = &cy_errors[i - 1], *row = &cy_errors[i];
        CN_CHECK(before->detail < row->detail ||
                 (before->detail == row->detail && strcmp(before->func, row->func) < 0));
    }
    const struct lang_frontend tables = {.errors = cy_errors, .error_count = CY_ERROR_COUNT};
    const struct lang_error_map *row = lang_error_find(&tables, EXEC_DETAIL_DIV_ZERO, "");
    CN_CHECK(row != nullptr && strcmp(row->language_code, "ArithmeticError.DivisionByZero") == 0);
    row = lang_error_find(&tables, EXEC_DETAIL_ARG_TYPE, "range");
    CN_CHECK(row != nullptr && strcmp(row->language_code, "ArgumentError.InvalidArgumentType") == 0);
}

struct text_sink {
    struct val_sink sink;
    uint8_t bytes[64];
    uint32_t len;
};

static cn_status text_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct text_sink *text = (struct text_sink *)sink;
    if (text->len + n > sizeof text->bytes) return CN_ERR_ARGUMENT;
    memcpy(text->bytes + text->len, bytes, n);
    text->len += n;
    return CN_OK;
}

CN_TEST(u_cypher_quote_name)
{
    static const char *const cases[][2] = {{"a", "`a`"}, {"a`b", "`a``b`"}, {"", "``"}, {"``", "``````"}};
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        cn_slice bytes = {(const uint8_t *)cases[i][0], strlen(cases[i][0])};
        struct base_src src = base_src_slice(&bytes);
        struct text_sink out = {.sink = {.write = text_write}};
        CN_CHECK(cy_quote_name(&src, &out.sink) == CN_OK);
        CN_CHECK(out.len == strlen(cases[i][1]) && memcmp(out.bytes, cases[i][1], out.len) == 0);
    }
}
