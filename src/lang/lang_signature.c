/* Registration signatures in the procedure-signature syntax of openCypher and its TCK:
 * ns.name(a :: INTEGER, b = 1 :: FLOAT?) :: STRING?  and  ns.name(a :: INTEGER) :: (x :: STRING?, y :: INTEGER). */
#include "exec.h"
#include "lang.h"

enum : uint16_t {
    SIG_COLONS = LANG_TOK_PUNCT,
    SIG_LPAREN,
    SIG_RPAREN,
    SIG_COMMA,
    SIG_DOT,
    SIG_EQ,
    SIG_QUESTION,
    SIG_LT,
    SIG_GT,
    SIG_MINUS
};

static const struct lang_punct sig_puncts[] = {
    {"::", SIG_COLONS}, {"(", SIG_LPAREN},   {")", SIG_RPAREN}, {",", SIG_COMMA}, {".", SIG_DOT},
    {"=", SIG_EQ},      {"?", SIG_QUESTION}, {"<", SIG_LT},     {">", SIG_GT},    {"-", SIG_MINUS},
};

#define TAG(t) (1u << (t))

static const struct {
    const char *name;
    uint32_t tags;
} sig_types[] = {
    {"ANY", PLAN_TYPE_ANY_TAGS},
    {"BOOLEAN", TAG(FMT_TAG_FALSE) | TAG(FMT_TAG_TRUE)},
    {"DATE", TAG(FMT_TAG_DATE)},
    {"DATETIME", TAG(FMT_TAG_DATETIME)},
    {"DURATION", TAG(FMT_TAG_DURATION)},
    {"FLOAT", TAG(FMT_TAG_FLOAT)},
    {"INTEGER", TAG(FMT_TAG_INTEGER)},
    {"LIST", TAG(FMT_TAG_LIST)},
    {"LOCALDATETIME", TAG(FMT_TAG_LOCAL_DATETIME)},
    {"LOCALTIME", TAG(FMT_TAG_LOCAL_TIME)},
    {"MAP", TAG(FMT_TAG_MAP)},
    {"NODE", TAG(FMT_TAG_NODE)},
    {"NUMBER", TAG(FMT_TAG_INTEGER) | TAG(FMT_TAG_FLOAT)},
    {"PATH", TAG(FMT_TAG_PATH)},
    {"RELATIONSHIP", TAG(FMT_TAG_RELATIONSHIP)},
    {"STRING", TAG(FMT_TAG_STRING)},
    {"TIME", TAG(FMT_TAG_TIME)},
};

/* A signature is a short contiguous text, so it is tokenized in place instead of through a scanner window. */
struct sig {
    const uint8_t *bytes;
    uint64_t len;
    uint64_t pos;
    struct base_error *error;
    struct lang_token tok;
};

static cn_status sig_fail(struct sig *sig, cn_status code, uint64_t pos, const char *message)
{
    (void)base_error_set(sig->error, code, LANG_DETAIL_UNEXPECTED_SYNTAX, message);
    if (sig->error != nullptr) {
        sig->error->position = pos;
        sig->error->phase = CN_PHASE_COMPILE;
    }
    return code;
}

static cn_status sig_error(struct sig *sig, const char *message)
{
    return sig_fail(sig, CN_ERR_SYNTAX, sig->tok.offset, message);
}

/* The code point at pos, or 0 at the end; *n is its length. */
static cn_status sig_cp(struct sig *sig, uint64_t pos, uint32_t *code_point, size_t *n)
{
    *code_point = 0;
    *n = 0;
    if (pos >= sig->len) return CN_OK;
    *n = base_utf8_next(sig->bytes + pos, (size_t)(sig->len - pos), code_point);
    if (*n == 0) return sig_fail(sig, CN_ERR_SYNTAX, pos, "invalid UTF-8 in the signature");
    return CN_OK;
}

static cn_status sig_next(struct sig *sig)
{
    uint32_t code_point = 0;
    size_t n = 0;
    for (;;) {
        CN_TRY(sig_cp(sig, sig->pos, &code_point, &n));
        if (n == 0 || !base_ucd_is_space(code_point)) break;
        sig->pos += n;
    }
    sig->tok = (struct lang_token){.offset = sig->pos};
    uint64_t start = sig->pos;
    if (n == 0) {
        sig->tok.kind = LANG_TOK_END;
        return CN_OK;
    }
    if (code_point == '_' || base_ucd_is_xid_start(code_point)) {
        sig->tok.kind = LANG_TOK_NAME;
        while (n != 0 && base_ucd_is_xid_continue(code_point)) {
            sig->pos += n;
            CN_TRY(sig_cp(sig, sig->pos, &code_point, &n));
        }
    } else if (code_point == '`' || code_point == '\'' || code_point == '"') {
        sig->tok.kind = code_point == '`' ? LANG_TOK_QUOTED_NAME : LANG_TOK_STRING;
        uint8_t quote = (uint8_t)code_point;
        for (sig->pos++;; sig->pos++) {
            if (sig->pos >= sig->len) return sig_fail(sig, CN_ERR_SYNTAX, start, "unterminated quote");
            if (sig->bytes[sig->pos] == '\\' && quote != '`') {
                sig->pos++;
                continue;
            }
            if (sig->bytes[sig->pos] == quote) break;
        }
        sig->pos++;
    } else if (code_point >= '0' && code_point <= '9') {
        sig->tok.kind = LANG_TOK_INTEGER;
        while (sig->pos < sig->len && (base_ucd_is_xid_continue(sig->bytes[sig->pos]) || sig->bytes[sig->pos] == '.')) {
            if (sig->bytes[sig->pos] == '.') sig->tok.kind = LANG_TOK_FLOAT;
            sig->pos++;
        }
    } else {
        for (size_t i = 0; i < sizeof sig_puncts / sizeof sig_puncts[0] && sig->tok.kind == 0; i++) {
            size_t len = strlen(sig_puncts[i].text);
            if (sig->len - sig->pos >= len && memcmp(sig->bytes + sig->pos, sig_puncts[i].text, len) == 0) {
                sig->tok.kind = sig_puncts[i].kind;
                sig->pos += len;
            }
        }
        if (sig->tok.kind == 0) return sig_fail(sig, CN_ERR_SYNTAX, start, "unexpected character in the signature");
    }
    sig->tok.len = sig->pos - start;
    return CN_OK;
}

static cn_status sig_expect(struct sig *sig, uint16_t kind, const char *message)
{
    if (sig->tok.kind != kind) return sig_error(sig, message);
    return sig_next(sig);
}

static bool sig_word(const struct sig *sig, const char *word)
{
    size_t n = strlen(word);
    if (sig->tok.kind != LANG_TOK_NAME || sig->tok.len != n) return false;
    for (size_t i = 0; i < n; i++) {
        uint8_t chr = sig->bytes[sig->tok.offset + i];
        if ((chr >= 'a' && chr <= 'z' ? chr - 32 : chr) != (uint8_t)word[i]) return false;
    }
    return true;
}

/* A type: a name, LIST OF type or LIST<type>, then ? for nullable. The element type of a list is checked, not kept. */
static cn_status sig_type(struct sig *sig, uint32_t *tags)
{
    uint32_t depth = 0;
    *tags = 0;
    for (;;) {
        uint32_t found = 0;
        for (size_t i = 0; i < sizeof sig_types / sizeof sig_types[0] && found == 0; i++)
            if (sig_word(sig, sig_types[i].name)) found = sig_types[i].tags;
        if (found == 0) return sig_fail(sig, CN_ERR_ARGUMENT, sig->tok.offset, "unknown type name");
        if (*tags == 0) *tags = found;
        bool list = sig_word(sig, "LIST");
        CN_TRY(sig_next(sig));
        if (!list) break;
        if (sig_word(sig, "OF")) {
            CN_TRY(sig_next(sig));
        } else {
            CN_TRY(sig_expect(sig, SIG_LT, "expected OF or < after LIST"));
            depth++;
        }
    }
    for (; depth > 0; depth--) CN_TRY(sig_expect(sig, SIG_GT, "expected >"));
    if (sig->tok.kind == SIG_QUESTION) {
        *tags |= TAG(FMT_TAG_NULL);
        CN_TRY(sig_next(sig));
    }
    return CN_OK;
}

static bool sig_is_name(const struct sig *sig)
{
    return sig->tok.kind == LANG_TOK_NAME || sig->tok.kind == LANG_TOK_QUOTED_NAME;
}

/* A default value: an optional minus and a single literal token. */
static cn_status sig_default(struct sig *sig)
{
    if (sig->tok.kind == SIG_MINUS) CN_TRY(sig_next(sig));
    bool literal = sig->tok.kind == LANG_TOK_INTEGER || sig->tok.kind == LANG_TOK_FLOAT ||
                   sig->tok.kind == LANG_TOK_STRING || sig_word(sig, "TRUE") || sig_word(sig, "FALSE") ||
                   sig_word(sig, "NULL");
    if (!literal) return sig_error(sig, "expected a literal default value");
    return sig_next(sig);
}

static cn_status sig_parse(struct sig *sig, struct func_entry *entry, struct func_column *outputs, uint16_t output_cap,
                           struct func_column *args, uint16_t arg_cap)
{
    CN_TRY(sig_next(sig));
    if (!sig_is_name(sig)) return sig_error(sig, "expected a name");
    uint64_t name_start = sig->tok.offset, name_end = 0;
    for (;;) {
        name_end = sig->tok.offset + sig->tok.len;
        CN_TRY(sig_next(sig));
        if (sig->tok.kind != SIG_DOT) break;
        CN_TRY(sig_next(sig));
        if (!sig_is_name(sig)) return sig_error(sig, "expected a name after .");
    }
    entry->name = (const char *)sig->bytes + name_start;
    entry->name_len = (uint32_t)(name_end - name_start);
    CN_TRY(sig_expect(sig, SIG_LPAREN, "expected ("));
    uint32_t argc = 0, required = 0;
    bool defaults = false;
    while (sig->tok.kind != SIG_RPAREN) {
        if (argc > 0) CN_TRY(sig_expect(sig, SIG_COMMA, "expected , or )"));
        if (!sig_is_name(sig)) return sig_error(sig, "expected an argument name");
        if (args != nullptr && argc >= arg_cap) return sig_error(sig, "more arguments than the caller has room for");
        if (args != nullptr)
            args[argc] = (struct func_column){(const char *)sig->bytes + sig->tok.offset, (uint32_t)sig->tok.len, 0};
        CN_TRY(sig_next(sig));
        bool has_default = sig->tok.kind == SIG_EQ;
        if (has_default) {
            CN_TRY(sig_next(sig));
            CN_TRY(sig_default(sig));
        }
        if (!has_default && defaults) return sig_error(sig, "an argument without a default follows one with a default");
        defaults = defaults || has_default;
        CN_TRY(sig_expect(sig, SIG_COLONS, "expected ::"));
        uint32_t tags = 0;
        CN_TRY(sig_type(sig, &tags));
        if (argc >= UINT16_MAX) return sig_error(sig, "too many arguments");
        entry->arg_types[argc < 8 ? argc : 7] = tags;
        if (args != nullptr) args[argc].types = tags;
        argc++;
        if (!has_default) required++;
    }
    CN_TRY(sig_next(sig));
    entry->argc_min = (uint16_t)required;
    entry->argc_max = (uint16_t)argc;
    CN_TRY(sig_expect(sig, SIG_COLONS, "expected :: and the result"));
    uint16_t n_outputs = 0;
    if (sig->tok.kind == SIG_LPAREN) {
        CN_TRY(sig_next(sig));
        while (sig->tok.kind != SIG_RPAREN) {
            if (n_outputs > 0) CN_TRY(sig_expect(sig, SIG_COMMA, "expected , or )"));
            if (!sig_is_name(sig)) return sig_error(sig, "expected an output name");
            if (n_outputs >= output_cap) return sig_error(sig, "more outputs than the caller has room for");
            struct func_column *col = &outputs[n_outputs];
            col->name = (const char *)sig->bytes + sig->tok.offset;
            col->name_len = (uint32_t)sig->tok.len;
            CN_TRY(sig_next(sig));
            CN_TRY(sig_expect(sig, SIG_COLONS, "expected ::"));
            CN_TRY(sig_type(sig, &col->types));
            n_outputs++;
        }
        CN_TRY(sig_next(sig));
    } else if (sig_word(sig, "VOID")) {
        CN_TRY(sig_next(sig));
    } else {
        CN_TRY(sig_type(sig, &entry->result_types));
    }
    entry->n_outputs = n_outputs;
    if (sig->tok.kind != LANG_TOK_END) return sig_error(sig, "unexpected text after the signature");
    return CN_OK;
}

cn_status lang_signature_parse(const struct base_src *text, struct func_entry *entry, struct base_error *err)
{
    // Names point into the text, so only a contiguous slice will do.
    static const cn_slice empty = {nullptr, 0};
    if (text->read_at != base_src_slice(&empty).read_at)
        return base_error_set(err, CN_ERR_ARGUMENT, 0, "a signature must be contiguous text");
    struct func_column *outputs = (struct func_column *)entry->outputs;
    uint16_t output_cap = entry->n_outputs;
    struct func_column *args = (struct func_column *)entry->args;
    uint16_t arg_cap = entry->argc_max;
    entry->n_outputs = 0;
    struct sig sig = {.bytes = text->ctx, .len = text->len, .error = err};
    return sig_parse(&sig, entry, outputs, output_cap, args, arg_cap);
}
