/* Helpers for the lang core tests: an arena over the tmp test space, a Cypher-like table, generated texts, and an
 * expression tree printed as text. */
#ifndef CN_LANG_TEST_H
#define CN_LANG_TEST_H

#include "lang.h"
#include "tmp/tmp_test.h"

enum : uint16_t {
    T_DOTDOT = LANG_TOK_PUNCT,
    T_LE,
    T_GE,
    T_NE,
    T_REGEX,
    T_LPAREN,
    T_RPAREN,
    T_LBRACKET,
    T_RBRACKET,
    T_LBRACE,
    T_RBRACE,
    T_COMMA,
    T_DOT,
    T_COLON,
    T_PLUS,
    T_MINUS,
    T_STAR,
    T_SLASH,
    T_PERCENT,
    T_CARET,
    T_EQ,
    T_LT,
    T_GT,
    T_PIPE
};
enum : uint16_t {
    K_AND = LANG_TOK_KEYWORD,
    K_CONTAINS,
    K_ENDS_WITH,
    K_FALSE,
    K_IS_NOT_NULL,
    K_IS_NULL,
    K_MATCH,
    K_NOT,
    K_NULL,
    K_OR,
    K_STARTS_WITH,
    K_TRUE,
    K_XOR
};

static const struct lang_keyword lang_test_keywords[] = {
    {"AND", K_AND, 1, 0},
    {"CONTAINS", K_CONTAINS, 1, 0},
    {"ENDS WITH", K_ENDS_WITH, 1, 0},
    {"FALSE", K_FALSE, 1, 0},
    {"IS NOT NULL", K_IS_NOT_NULL, 1, 0},
    {"IS NULL", K_IS_NULL, 1, 0},
    {"MATCH", K_MATCH, 0, 0},
    {"NOT", K_NOT, 1, 0},
    {"NULL", K_NULL, 1, 0},
    {"OR", K_OR, 1, 0},
    {"STARTS WITH", K_STARTS_WITH, 1, 0},
    {"TRUE", K_TRUE, 1, 0},
    {"XOR", K_XOR, 1, 0},
};

static const struct lang_punct lang_test_puncts[] = {
    {"..", T_DOTDOT}, {"<=", T_LE},      {">=", T_GE},      {"<>", T_NE},    {"=~", T_REGEX}, {"(", T_LPAREN},
    {")", T_RPAREN},  {"[", T_LBRACKET}, {"]", T_RBRACKET}, {"{", T_LBRACE}, {"}", T_RBRACE}, {",", T_COMMA},
    {".", T_DOT},     {":", T_COLON},    {"+", T_PLUS},     {"-", T_MINUS},  {"*", T_STAR},   {"/", T_SLASH},
    {"%", T_PERCENT}, {"^", T_CARET},    {"=", T_EQ},       {"<", T_LT},     {">", T_GT},     {"|", T_PIPE},
};

#define LANG_TEST_CYPHER_FLAGS                                                                                         \
    (LANG_SCAN_KEYWORDS_FOLD | LANG_SCAN_PAREN_DECIDE | LANG_SCAN_COMMENT_SLASH | LANG_SCAN_QUOTE_SINGLE |             \
     LANG_SCAN_QUOTE_DOUBLE | LANG_SCAN_QUOTE_BACKTICK | LANG_SCAN_NUMBER_HEX | LANG_SCAN_NUMBER_OCTAL_0O |            \
     LANG_SCAN_PARAM_DOLLAR | LANG_SCAN_NO_DOUBLED_QUOTE)

static inline struct lang_scan_table lang_test_table(uint32_t flags, uint8_t ident_class)
{
    return (struct lang_scan_table){.keywords = lang_test_keywords,
                                    .keyword_count = sizeof lang_test_keywords / sizeof lang_test_keywords[0],
                                    .flags = flags,
                                    .puncts = lang_test_puncts,
                                    .punct_count = sizeof lang_test_puncts / sizeof lang_test_puncts[0],
                                    .ident_class = ident_class};
}

static const struct lang_op lang_test_op_list[] = {
    {K_OR, 2, 1, 0, 1, {0}, 0},          {K_XOR, 2, 2, 0, 1, {0}, 0},         {K_AND, 2, 3, 0, 1, {0}, 0},
    {K_NOT, 1, 4, 0, 0, {0}, 0},         {T_EQ, 2, 5, 0, 1, {0}, 0},          {T_NE, 2, 5, 0, 1, {0}, 0},
    {T_LT, 2, 5, 0, 1, {0}, 0},          {T_LE, 2, 5, 0, 1, {0}, 0},          {T_GT, 2, 5, 0, 1, {0}, 0},
    {T_GE, 2, 5, 0, 1, {0}, 0},          {K_STARTS_WITH, 2, 6, 0, 0, {0}, 0}, {K_IS_NULL, 3, 6, 0, 0, {0}, 0},
    {K_IS_NOT_NULL, 3, 6, 0, 0, {0}, 0}, {T_PLUS, 2, 7, 0, 0, {0}, 0},        {T_MINUS, 2, 7, 0, 0, {0}, 0},
    {T_STAR, 2, 8, 0, 0, {0}, 0},        {T_SLASH, 2, 8, 0, 0, {0}, 0},       {T_CARET, 2, 9, 1, 0, {0}, 0},
    {T_MINUS, 1, 10, 0, 0, {0}, 0},      {T_PLUS, 1, 10, 0, 0, {0}, 0},
};
static const struct lang_optable lang_test_ops = {lang_test_op_list,
                                                  sizeof lang_test_op_list / sizeof lang_test_op_list[0], 0};

static inline const char *lang_test_op_text(uint16_t token)
{
    switch (token) {
    case K_OR: return "OR";
    case K_XOR: return "XOR";
    case K_AND: return "AND";
    case K_NOT: return "NOT";
    case K_STARTS_WITH: return "STARTS WITH";
    case K_IS_NULL: return "IS NULL";
    case K_IS_NOT_NULL: return "IS NOT NULL";
    case T_EQ: return "=";
    case T_NE: return "<>";
    case T_LT: return "<";
    case T_LE: return "<=";
    case T_GT: return ">";
    case T_GE: return ">=";
    case T_PLUS: return "+";
    case T_MINUS: return "-";
    case T_STAR: return "*";
    case T_SLASH: return "/";
    case T_CARET: return "^";
    default: return "?";
    }
}

/* A text whose byte at off is gen(off, arg); generated so tests need no large buffers. */
struct lang_test_gen {
    uint8_t (*gen)(uint64_t off, uint64_t arg);
    uint64_t arg;
};

static inline cn_status lang_test_gen_read(const struct base_src *src, uint64_t off, uint8_t *dst, uint32_t cap,
                                           uint32_t *n)
{
    const struct lang_test_gen *g = src->ctx;
    uint64_t left = src->len - off;
    *n = left < cap ? (uint32_t)left : cap;
    for (uint32_t i = 0; i < *n; i++) dst[i] = g->gen(off + i, g->arg);
    return CN_OK;
}

static inline struct base_src lang_test_gen_src(const struct lang_test_gen *g, uint64_t len)
{
    return (struct base_src){.len = len, .read_at = lang_test_gen_read, .ctx = (void *)g};
}

struct lang_test_text {
    char text[2048];
    size_t len;
};

static inline void lang_test_put(struct lang_test_text *out, const char *s, size_t n)
{
    if (out->len + n >= sizeof out->text) n = sizeof out->text - 1 - out->len;
    memcpy(out->text + out->len, s, n);
    out->len += n;
    out->text[out->len] = 0;
}

static inline void lang_test_puts(struct lang_test_text *out, const char *s)
{
    lang_test_put(out, s, strlen(s));
}

struct lang_test_frame {
    plan_ref ref;
    uint64_t next;
    uint64_t count;
    struct lang_ast ast;
};

/* The scanner, parser and texts live here, not on the stack: a scanner holds its 4 KB window. Tests keep a static
 * lang_test. */
struct lang_test {
    struct tmp_test base;
    struct plan_arena arena;
    struct lang_scanner scanner;
    struct lang_parser parser;
    struct lang_test_text out[2];
    struct lang_test_frame frames[64];
};

static inline cn_status lang_test_start(struct lang_test *t)
{
    memset(t, 0, sizeof *t);
    CN_TRY(tmp_test_start(&t->base, 1, 0));
    t->base.ctx.runtime = t->base.base.runtime;
    return plan_arena_open(&t->arena, &t->base.ctx);
}

static inline void lang_test_close_body(void *arg, uint32_t, int *)
{
    plan_arena_close(&((struct lang_test *)arg)->arena);
}

/* Closes the arena on a worker and stops; false when an extent is still in use. */
static inline bool lang_test_stop(struct lang_test *t)
{
    bool ok = buf_test_run(&t->base.base, 1, lang_test_close_body, t) && tmp_test_balanced(&t->base, 0);
    tmp_test_stop(&t->base);
    return ok;
}

/* Prints a tree: leaves as their text, (l op r), (op x), (x op), chains as [a op b op c], other nodes as {k: ...}. */
static inline cn_status lang_test_render(struct lang_test *t, plan_ref root, struct lang_test_text *out)
{
    struct plan_arena *arena = &t->arena;
    struct lang_scanner *s = &t->scanner;
    struct lang_test_frame *stack = t->frames;
    uint32_t depth = 0;
    out->len = 0;
    out->text[0] = 0;
    stack[depth++] = (struct lang_test_frame){.ref = root};
    bool entered = false;
    while (depth > 0) {
        struct lang_test_frame *f = &stack[depth - 1];
        if (!entered) {
            if (f->ref == 0) {
                lang_test_puts(out, "_");
                depth--;
                entered = true;
                continue;
            }
            struct lang_ast *ast = nullptr;
            CN_TRY(plan_arena_pin(arena, f->ref, (void **)&ast));
            f->ast = *ast;
            plan_arena_unpin(arena, f->ref);
            CN_TRY(plan_list_count(arena, f->ast.children, &f->count));
            f->next = 0;
            if (f->count == 0) {
                if (f->ast.kind == LANG_AST_OPERATOR) {
                    lang_test_puts(out, lang_test_op_text(f->ast.op));
                } else {
                    char leaf[256];
                    uint32_t n = 0;
                    CN_TRY(lang_scan_read(s, f->ast.offset, (uint8_t *)leaf,
                                          f->ast.len < 255 ? (uint32_t)f->ast.len : 255, &n));
                    if (f->ast.kind >= LANG_AST_FRONTEND)
                        lang_test_puts(out, "{}");
                    else
                        lang_test_put(out, leaf, n);
                }
                depth--;
                entered = true;
                continue;
            }
            bool postfix = (f->ast.flags & LANG_AST_POSTFIX) != 0;
            if (f->ast.kind == LANG_AST_CHAIN)
                lang_test_puts(out, "[");
            else if (f->ast.kind >= LANG_AST_FRONTEND)
                lang_test_puts(out, "{");
            else
                lang_test_puts(out, "(");
            if (f->ast.kind == LANG_AST_UNARY && !postfix) {
                lang_test_puts(out, lang_test_op_text(f->ast.op));
                lang_test_puts(out, " ");
            }
        } else if (f->next < f->count) {
            if (f->ast.kind == LANG_AST_BINARY) {
                lang_test_puts(out, " ");
                lang_test_puts(out, lang_test_op_text(f->ast.op));
                lang_test_puts(out, " ");
            } else if (f->ast.kind == LANG_AST_CHAIN) {
                lang_test_puts(out, " ");
            } else {
                lang_test_puts(out, ",");
            }
        }
        if (f->next < f->count) {
            plan_ref child = 0;
            CN_TRY(plan_list_get(arena, f->ast.children, f->next++, &child));
            if (depth == 64) return CN_ERR_INTERNAL;
            stack[depth++] = (struct lang_test_frame){.ref = child};
            entered = false;
            continue;
        }
        if (f->ast.kind == LANG_AST_UNARY && (f->ast.flags & LANG_AST_POSTFIX) != 0) {
            lang_test_puts(out, " ");
            lang_test_puts(out, lang_test_op_text(f->ast.op));
        }
        lang_test_puts(out, f->ast.kind == LANG_AST_CHAIN ? "]" : f->ast.kind >= LANG_AST_FRONTEND ? "}" : ")");
        depth--;
        entered = true;
    }
    return CN_OK;
}

#endif
