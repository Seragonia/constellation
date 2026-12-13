/* The GQL program around the query: session commands, START TRANSACTION, the catalog statements, USE, and COMMIT or
 * ROLLBACK after the body. The query itself is the openCypher parser's in its GQL mode. */
#include "gq_internal.h"

#include <string.h>

struct gq {
    struct lang_parser *p;
    struct gq_program *prog;
};

static cn_status peek(struct gq *g, const struct lang_token **tok)
{
    return lang_parser_peek(g->p, tok);
}

/* A word of the program, any case: GQL's own words are names to the openCypher scanner, some are its keywords. */
static bool is(struct gq *g, const struct lang_token *tok, const char *word)
{
    const size_t n = strlen(word);
    uint8_t text[32];
    uint64_t len = 0;
    if ((tok->kind != LANG_TOK_NAME && tok->kind < LANG_TOK_KEYWORD) || tok->len != n || n > sizeof text) return false;
    if (lang_token_text(g->p->scanner, tok, text, sizeof text, &len) != CN_OK || len != n) return false;
    for (size_t i = 0; i < n; i++)
        if ((text[i] | 0x20) != (word[i] | 0x20)) return false;
    return true;
}

static cn_status accept(struct gq *g, const char *word, bool *taken)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(g, &tok));
    *taken = is(g, tok, word);
    return *taken ? lang_parser_advance(g->p) : CN_OK;
}

static cn_status expect(struct gq *g, const char *word, const char *message)
{
    bool taken = false;
    CN_TRY(accept(g, word, &taken));
    return taken ? CN_OK : lang_parser_error(g->p, message);
}

static cn_status accept_kind(struct gq *g, uint16_t kind, bool *taken)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(g, &tok));
    *taken = tok->kind == kind;
    return *taken ? lang_parser_advance(g->p) : CN_OK;
}

/* A construct the program does not support: CN_ERR_UNSUPPORTED naming it, at the current token. */
static cn_status refuse(struct gq *g, const char *message)
{
    const cn_status status = lang_parser_error(g->p, message);
    if (status != CN_ERR_SYNTAX) return status;
    struct base_error *error = g->p->scanner->ctx->error;
    if (error != nullptr) {
        error->code = CN_ERR_UNSUPPORTED;
        error->diag_kind = CN_DIAG_UNSUPPORTED;
    }
    return CN_ERR_UNSUPPORTED;
}

static bool is_name(const struct lang_token *tok)
{
    return tok->kind == LANG_TOK_NAME || tok->kind == LANG_TOK_QUOTED_NAME ||
           (tok->kind >= LANG_TOK_KEYWORD && !(tok->flags & LANG_TOKF_RESERVED));
}

/* A graph or schema name in the root schema: name or /name. A deeper path names a schema other than the root. */
static cn_status catalog_name(struct gq *g, plan_ref *leaf)
{
    const struct lang_token *tok = nullptr;
    bool slash = false;
    CN_TRY(accept_kind(g, CY_P_SLASH, &slash));
    CN_TRY(peek(g, &tok));
    if (!is_name(tok)) return lang_parser_error(g->p, "expected a graph name");
    CN_TRY(lang_ast_new(g->p, LANG_AST_NAME, 0, tok, leaf));
    CN_TRY(lang_parser_advance(g->p));
    CN_TRY(peek(g, &tok));
    if (tok->kind == CY_P_SLASH) return refuse(g, "schemas other than the root schema / (GC01) are not supported");
    return CN_OK;
}

/* A graph expression: a name, CURRENT_GRAPH (the graph in use), HOME_GRAPH (the default graph). */
static cn_status graph_expression(struct gq *g, uint8_t *which, plan_ref *leaf)
{
    const struct lang_token *tok = nullptr;
    *leaf = 0;
    CN_TRY(peek(g, &tok));
    if (is(g, tok, "CURRENT_GRAPH") || is(g, tok, "CURRENT_PROPERTY_GRAPH")) {
        *which = GQ_GRAPH_SESSION;
        return lang_parser_advance(g->p);
    }
    if (is(g, tok, "HOME_GRAPH") || is(g, tok, "HOME_PROPERTY_GRAPH")) {
        *which = GQ_GRAPH_HOME;
        return lang_parser_advance(g->p);
    }
    if (tok->kind == LANG_TOK_PARAMETER || tok->kind == CY_P_LPAREN || is(g, tok, "VARIABLE"))
        return refuse(g, "a graph given by an expression or a parameter is not supported: name the graph");
    *which = GQ_GRAPH_NAMED;
    return catalog_name(g, leaf);
}

/* The session graph name for the api: the bytes of the name in the text, without the backticks of a quoted name. */
static cn_status session_name(struct gq *g, plan_ref leaf)
{
    struct lang_ast *node = nullptr;
    CN_TRY(plan_arena_pin(g->p->arena, leaf, (void **)&node));
    const struct lang_ast name = *node;
    plan_arena_unpin(g->p->arena, leaf);
    const uint64_t kind = name.token >> 16;
    uint64_t off = name.offset, len = name.len;
    if (kind == LANG_TOK_QUOTED_NAME) {
        const struct lang_token tok = {.kind = LANG_TOK_QUOTED_NAME, .offset = name.offset, .len = name.len};
        uint64_t unquoted = 0;
        CN_TRY(lang_token_text(g->p->scanner, &tok, nullptr, 0, &unquoted));
        if (unquoted + 2 != len) return refuse(g, "a session graph name with a backtick in it is not supported");
        off++;
        len -= 2;
    }
    if (len > UINT8_MAX || off > UINT32_MAX) return refuse(g, "a session graph name above 255 bytes is not supported");
    g->prog->actions.name_off = (uint32_t)off;
    g->prog->actions.name_len = (uint8_t)len;
    return CN_OK;
}

/* SESSION SET ..., SESSION RESET ..., SESSION CLOSE: their last effect on the session graph is the program's. */
static cn_status session(struct gq *g)
{
    const struct lang_token *tok = nullptr;
    bool taken = false;
    for (;;) {
        CN_TRY(accept(g, "SESSION", &taken));
        if (!taken) return CN_OK;
        CN_TRY(peek(g, &tok));
        if (tok->kind == CY_KW_SET) {
            CN_TRY(lang_parser_advance(g->p));
            CN_TRY(peek(g, &tok));
            if (is(g, tok, "SCHEMA")) {
                CN_TRY(lang_parser_advance(g->p));
                CN_TRY(accept_kind(g, CY_P_SLASH, &taken));
                if (!taken) CN_TRY(accept(g, "HOME_SCHEMA", &taken));
                if (!taken) CN_TRY(accept(g, "CURRENT_SCHEMA", &taken));
                if (!taken) CN_TRY(accept_kind(g, CY_P_DOT, &taken));
                if (!taken) return refuse(g, "schemas other than the root schema / (GC01) are not supported");
                continue;
            }
            if (is(g, tok, "TIME")) return refuse(g, "SESSION SET TIME ZONE (GS15) is not supported");
            if (is(g, tok, "VALUE") || is(g, tok, "BINDING") || tok->kind == LANG_TOK_PARAMETER)
                return refuse(g, "session parameters (GS03 to GS08) are not supported");
            CN_TRY(accept(g, "PROPERTY", &taken));
            CN_TRY(peek(g, &tok));
            if (taken || !is(g, tok, "TABLE")) CN_TRY(expect(g, "GRAPH", "expected SCHEMA, GRAPH or TIME ZONE"));
            CN_TRY(peek(g, &tok));
            if (tok->kind == LANG_TOK_PARAMETER) return refuse(g, "session parameters (GS03 to GS08) are not supported");
            uint8_t which = 0;
            plan_ref leaf = 0;
            CN_TRY(graph_expression(g, &which, &leaf));
            if (which == GQ_GRAPH_HOME) g->prog->actions.session = LANG_SESSION_RESET_GRAPH;
            if (which == GQ_GRAPH_NAMED) {
                g->prog->actions.session = LANG_SESSION_SET_GRAPH;
                g->prog->use = GQ_GRAPH_NAMED;
                g->prog->root = leaf;
                CN_TRY(session_name(g, leaf));
            }
            continue;
        }
        if (is(g, tok, "CLOSE")) {
            CN_TRY(lang_parser_advance(g->p));
            g->prog->actions.session = LANG_SESSION_CLOSE;
            g->prog->use = GQ_GRAPH_SESSION;
            return CN_OK;
        }
        CN_TRY(expect(g, "RESET", "expected SET, RESET or CLOSE"));
        // RESET of all, the graph or the schema puts the session graph back; parameters and time zone are never set.
        CN_TRY(peek(g, &tok));
        bool graph = tok->kind == LANG_TOK_END || tok->kind == CY_P_SEMICOLON || is(g, tok, "SESSION");
        if (tok->kind == CY_KW_ALL) {
            CN_TRY(lang_parser_advance(g->p));
            CN_TRY(peek(g, &tok));
            graph = is(g, tok, "CHARACTERISTICS");
            if (!graph) CN_TRY(expect(g, "PARAMETERS", "expected PARAMETERS or CHARACTERISTICS"));
            else CN_TRY(lang_parser_advance(g->p));
        } else if (is(g, tok, "CHARACTERISTICS") || is(g, tok, "SCHEMA")) {
            graph = true;
            CN_TRY(lang_parser_advance(g->p));
        } else if (is(g, tok, "PARAMETERS")) {
            CN_TRY(lang_parser_advance(g->p));
        } else if (is(g, tok, "TIME")) {
            CN_TRY(lang_parser_advance(g->p));
            CN_TRY(expect(g, "ZONE", "expected ZONE"));
        } else if (is(g, tok, "PROPERTY") || is(g, tok, "GRAPH")) {
            CN_TRY(accept(g, "PROPERTY", &taken));
            CN_TRY(expect(g, "GRAPH", "expected GRAPH"));
            graph = true;
        } else if (!graph) {
            return refuse(g, "session parameters (GS03 to GS08) are not supported");
        }
        if (graph) {
            g->prog->actions.session = LANG_SESSION_RESET_GRAPH;
            g->prog->use = GQ_GRAPH_SESSION;
            g->prog->root = 0;
        }
    }
}

static cn_status start_transaction(struct gq *g)
{
    bool taken = false, comma = true;
    CN_TRY(accept(g, "START", &taken));
    if (!taken) return CN_OK;
    CN_TRY(expect(g, "TRANSACTION", "expected TRANSACTION"));
    g->prog->actions.begin = LANG_TXN_READ_WRITE;
    for (bool first = true; comma; first = false) {
        const struct lang_token *tok = nullptr;
        CN_TRY(peek(g, &tok));
        if (!is(g, tok, "READ")) {
            if (!first) return lang_parser_error(g->p, "expected READ ONLY or READ WRITE");
            break;
        }
        CN_TRY(lang_parser_advance(g->p));
        CN_TRY(accept(g, "ONLY", &taken));
        if (!taken) CN_TRY(expect(g, "WRITE", "expected ONLY or WRITE"));
        g->prog->actions.begin = taken ? LANG_TXN_READ_ONLY : LANG_TXN_READ_WRITE;
        CN_TRY(accept_kind(g, CY_P_COMMA, &comma));
    }
    return CN_OK;
}

static cn_status if_exists(struct gq *g, bool with_not, uint32_t *flags)
{
    bool taken = false;
    CN_TRY(accept(g, "IF", &taken));
    if (!taken) return CN_OK;
    if (with_not) CN_TRY(accept_kind(g, CY_KW_NOT, &taken));
    if (with_not && !taken) return lang_parser_error(g->p, "expected NOT EXISTS");
    CN_TRY(accept_kind(g, CY_KW_EXISTS, &taken));
    if (!taken) return lang_parser_error(g->p, "expected EXISTS");
    *flags |= CY_SCHEMA_IF;
    return CN_OK;
}

/* After CREATE [OR REPLACE] [PROPERTY] GRAPH [IF NOT EXISTS] name: the open graph type ANY, or LIKE a graph; a closed
 * type and a copy are refused. */
static cn_status graph_type(struct gq *g, plan_ref *like)
{
    const struct lang_token *tok = nullptr;
    bool taken = false;
    *like = 0;
    CN_TRY(accept_kind(g, CY_P_COLON, &taken));
    if (taken) CN_TRY(accept_kind(g, CY_P_COLON, &taken));
    if (!taken) CN_TRY(accept(g, "TYPED", &taken));
    CN_TRY(peek(g, &tok));
    if (tok->kind == CY_KW_ANY) {
        CN_TRY(lang_parser_advance(g->p));
        CN_TRY(accept(g, "PROPERTY", &taken));
        CN_TRY(peek(g, &tok));
        if (taken || is(g, tok, "GRAPH")) CN_TRY(expect(g, "GRAPH", "expected GRAPH"));
    } else if (is(g, tok, "LIKE") && !taken) {
        CN_TRY(lang_parser_advance(g->p));
        uint8_t which = 0;
        CN_TRY(graph_expression(g, &which, like));
        if (which != GQ_GRAPH_NAMED) return refuse(g, "LIKE takes the name of a graph");
    } else {
        return refuse(g, "closed graph types (GG02) and inline graph types (GG03) are not supported: use ANY");
    }
    CN_TRY(peek(g, &tok));
    if (tok->kind == CY_KW_AS) return refuse(g, "AS COPY OF (GG05) is not supported");
    return CN_OK;
}

/* One catalog statement after its CREATE or DROP: a CY_AST_SCHEMA node of a property graph operation. */
static cn_status catalog_statement(struct gq *g, bool create, plan_ref *out)
{
    const struct lang_token *tok = nullptr;
    uint32_t flags = 0;
    bool taken = false;
    uint64_t offset = 0;
    CN_TRY(peek(g, &tok));
    offset = tok->offset;
    if (create && tok->kind == CY_KW_OR) {
        CN_TRY(lang_parser_advance(g->p));
        CN_TRY(expect(g, "REPLACE", "expected REPLACE"));
        flags |= CY_FLAG_GQL_REPLACE;
        CN_TRY(peek(g, &tok));
    }
    if (is(g, tok, "SCHEMA")) return refuse(g, "schemas other than the root schema / (GC01) are not supported");
    CN_TRY(accept(g, "PROPERTY", &taken));
    CN_TRY(expect(g, "GRAPH", create ? "expected GRAPH or SCHEMA after CREATE: INSERT writes nodes and edges"
                                     : "expected GRAPH or SCHEMA after DROP"));
    CN_TRY(peek(g, &tok));
    if (is(g, tok, "TYPE")) return refuse(g, "graph types (GG02) are not supported");
    if (!(flags & CY_FLAG_GQL_REPLACE)) CN_TRY(if_exists(g, create, &flags));
    plan_ref name = 0, like = 0, node = 0;
    CN_TRY(catalog_name(g, &name));
    if (create) CN_TRY(graph_type(g, &like));
    const uint16_t op = create ? PLAN_CATALOG_CREATE_PROPERTY_GRAPH : PLAN_CATALOG_DROP_PROPERTY_GRAPH;
    const struct lang_token head = {.kind = LANG_TOK_NAME, .offset = offset, .len = 0};
    CN_TRY(lang_ast_new(g->p, CY_AST_SCHEMA, op, &head, &node));
    struct lang_ast *pinned = nullptr;
    CN_TRY(plan_arena_pin(g->p->arena, node, (void **)&pinned));
    pinned->flags = flags;
    plan_arena_unpin(g->p->arena, node);
    CN_TRY(lang_ast_child_add(g->p, node, name));
    CN_TRY(lang_ast_child_add(g->p, node, like));
    *out = node;
    return CN_OK;
}

/* The catalog statements in a row; a data statement after them is refused. */
static cn_status catalog(struct gq *g)
{
    const struct lang_token *tok = nullptr;
    CN_TRY(peek(g, &tok));
    if (tok->kind != CY_KW_CREATE && tok->kind != CY_KW_DROP) return CN_OK;
    const struct lang_token head = *tok;
    CN_TRY(lang_ast_new(g->p, CY_AST_QUERY, 0, &head, &g->prog->root));
    g->prog->body = GQ_BODY_CATALOG;
    while (tok->kind == CY_KW_CREATE || tok->kind == CY_KW_DROP) {
        plan_ref statement = 0;
        const bool create = tok->kind == CY_KW_CREATE;
        CN_TRY(lang_parser_advance(g->p));
        CN_TRY(catalog_statement(g, create, &statement));
        CN_TRY(lang_ast_child_add(g->p, g->prog->root, statement));
        CN_TRY(peek(g, &tok));
    }
    if (tok->kind == LANG_TOK_END || tok->kind == CY_P_SEMICOLON || is(g, tok, "COMMIT") || is(g, tok, "ROLLBACK"))
        return CN_OK;
    return refuse(g, "catalog and data statements in one program are not supported: run them one after the other");
}

static bool program_ends(struct gq *g, const struct lang_token *tok)
{
    return tok->kind == LANG_TOK_END || tok->kind == CY_P_SEMICOLON || is(g, tok, "COMMIT") || is(g, tok, "ROLLBACK");
}

cn_status gq_prologue(struct lang_parser *parser, struct gq_program *program)
{
    struct gq g = {parser, program};
    const struct lang_token *tok = nullptr;
    bool taken = false;
    CN_TRY(peek(&g, &tok));
    if (is(&g, tok, "SESSION")) {
        CN_TRY(session(&g));
        program->body = GQ_BODY_NONE;
        return CN_OK;
    }
    CN_TRY(start_transaction(&g));
    CN_TRY(peek(&g, &tok));
    if (program_ends(&g, tok)) {
        const bool empty = tok->kind == LANG_TOK_END || tok->kind == CY_P_SEMICOLON;
        return empty && program->actions.begin == 0 ? lang_parser_error(parser, "expected a statement") : CN_OK;
    }
    CN_TRY(accept(&g, "AT", &taken));
    if (taken) {
        CN_TRY(accept_kind(&g, CY_P_SLASH, &taken));
        if (!taken) CN_TRY(accept(&g, "HOME_SCHEMA", &taken));
        if (!taken) CN_TRY(accept(&g, "CURRENT_SCHEMA", &taken));
        if (!taken) return refuse(&g, "schemas other than the root schema / (GC01) are not supported");
    }
    CN_TRY(catalog(&g));
    if (program->body == GQ_BODY_CATALOG) return CN_OK;
    CN_TRY(accept(&g, "USE", &taken));
    if (taken) CN_TRY(graph_expression(&g, &program->use, &program->root));
    program->body = GQ_BODY_QUERY;
    return CN_OK;
}

cn_status gq_epilogue(struct lang_parser *parser, struct gq_program *program)
{
    struct gq g = {parser, program};
    bool taken = false;
    CN_TRY(accept(&g, "COMMIT", &taken));
    if (taken) program->actions.end = LANG_TXN_COMMIT;
    if (!taken) CN_TRY(accept(&g, "ROLLBACK", &taken));
    if (taken && program->actions.end == 0) program->actions.end = LANG_TXN_ROLLBACK;
    CN_TRY(accept(&g, "SESSION", &taken));
    if (taken) {
        CN_TRY(expect(&g, "CLOSE", "expected CLOSE"));
        program->actions.session = LANG_SESSION_CLOSE;
    }
    const struct lang_token *tok = nullptr;
    CN_TRY(accept_kind(&g, CY_P_SEMICOLON, &taken));
    CN_TRY(peek(&g, &tok));
    return tok->kind == LANG_TOK_END ? CN_OK : lang_parser_error(parser, "expected the end of the program");
}
