/* The LL(1) parse: a table-driven loop over a stack of grammar symbols in the arena. It builds one syntax node per
 * named production and one leaf per token. There is no recursion; the stack grows with the nesting, on arena pages. */
#include "sparql_internal.h"

#include <stdio.h>

void sparql_parse_open(struct sparql_parse *parse, struct lang_scanner *scanner, struct plan_arena *arena)
{
    *parse = (struct sparql_parse){.scanner = scanner, .arena = arena, .ctx = scanner->ctx};
    parse->reader.scanner = scanner;
}

void sparql_parse_close(struct sparql_parse *parse)
{
    if (parse->frames_open) pc_stack_close(&parse->frames);
    parse->frames_open = false;
}

static cn_status push(struct sparql_parse *parse, uint16_t symbol, plan_ref node)
{
    struct sparql_frame frame = {.symbol = symbol, .node = node};
    return pc_stack_push(&parse->frames, &frame);
}

static cn_status node_new(struct sparql_parse *parse, uint16_t kind, const struct lang_token *token, plan_ref *out)
{
    CN_TRY(plan_arena_alloc(parse->arena, sizeof(struct lang_ast), out));
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(parse->arena, *out, (void **)&ast));
    ast->kind = kind;
    ast->offset = token->offset;
    ast->len = token->len;
    ast->token = (uint64_t)token->kind << 16 | token->flags;
    plan_arena_unpin(parse->arena, *out);
    return CN_OK;
}

static cn_status child_add(struct sparql_parse *parse, plan_ref parent, plan_ref child)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(parse->arena, parent, (void **)&ast));
    cn_status status = plan_list_append(parse->arena, &ast->children, child);
    plan_arena_unpin(parse->arena, parent);
    return status;
}

/* Ends a node at the last matched token. An empty production ends where it starts. */
static cn_status node_close(struct sparql_parse *parse, plan_ref node)
{
    struct lang_ast *ast = nullptr;
    CN_TRY(plan_arena_pin(parse->arena, node, (void **)&ast));
    ast->len = parse->last_end > ast->offset ? parse->last_end - ast->offset : 0;
    plan_arena_unpin(parse->arena, node);
    return CN_OK;
}

static const struct sparql_entry *predict(uint16_t symbol, uint16_t terminal)
{
    const struct sparql_nt *nonterminal = &sparql_nts[symbol - SPARQL_NT_BASE];
    uint32_t low = nonterminal->first_entry, high = (uint32_t)nonterminal->first_entry + nonterminal->entry_count;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (sparql_entries[mid].terminal == terminal) return &sparql_entries[mid];
        if (sparql_entries[mid].terminal < terminal)
            low = mid + 1;
        else
            high = mid;
    }
    return nullptr;
}

enum : uint32_t { EXPECTED_MAX = 5 };

/* "unexpected X; expected A, B": the expected kinds listed are the first five in token order. */
static cn_status syntax_error(struct sparql_parse *parse, uint16_t symbol)
{
    char message[256];
    int len = snprintf(message, sizeof message, "unexpected %s; expected ", sparql_terminal_name(parse->look.kind));
    if (symbol < SPARQL_NT_BASE) {
        (void)snprintf(message + len, sizeof message - (size_t)len, "%s", sparql_terminal_name(symbol));
    } else {
        const struct sparql_nt *nonterminal = &sparql_nts[symbol - SPARQL_NT_BASE];
        for (uint32_t i = 0;
             i < nonterminal->entry_count && i < EXPECTED_MAX && len > 0 && (size_t)len < sizeof message; i++) {
            const char *name = sparql_terminal_name(sparql_entries[nonterminal->first_entry + i].terminal);
            len += snprintf(message + len, sizeof message - (size_t)len, "%s%s", i ? ", " : "", name);
        }
    }
    return sparql_syntax_error(parse->scanner, LANG_DETAIL_UNEXPECTED_SYNTAX, parse->look.offset, message);
}

static cn_status parse_start(struct sparql_parse *parse)
{
    CN_TRY(pc_stack_open(&parse->frames, parse->ctx, sizeof(struct sparql_frame)));
    parse->frames_open = true;
    parse->started = true;
    CN_TRY(push(parse, LANG_TOK_END, 0));
    return push(parse, SPARQL_NT_BASE, 0); /* Request, the first production */
}

cn_status sparql_parse_step(struct sparql_parse *parse)
{
    if (!parse->started) CN_TRY(parse_start(parse));
    for (uint32_t tokens = 0;;) {
        if (!parse->have_look) {
            if (tokens == SPARQL_TURN_TOKENS) return LANG_YIELD;
            CN_TRY(sparql_scan_next(parse, &parse->look));
            parse->have_look = true;
            tokens++;
        }
        struct sparql_frame frame;
        CN_TRY(pc_stack_pop(&parse->frames, &frame));
        if (frame.symbol == SPARQL_CLOSE) {
            CN_TRY(node_close(parse, parse->parent));
            parse->parent = frame.node;
        } else if (frame.symbol < SPARQL_NT_BASE) {
            if (frame.symbol != parse->look.kind) return syntax_error(parse, frame.symbol);
            if (frame.symbol == LANG_TOK_END) return CN_OK;
            plan_ref leaf = 0;
            CN_TRY(node_new(parse, LANG_AST_LITERAL, &parse->look, &leaf));
            CN_TRY(child_add(parse, parse->parent, leaf));
            parse->last_end = parse->look.offset + parse->look.len;
            parse->have_look = false;
        } else {
            const struct sparql_entry *entry = predict(frame.symbol, parse->look.kind);
            if (entry == nullptr) return syntax_error(parse, frame.symbol);
            uint16_t node_kind = sparql_nts[frame.symbol - SPARQL_NT_BASE].node_kind;
            if (node_kind != 0) {
                plan_ref node = 0;
                struct lang_token token = {.offset = parse->look.offset};
                CN_TRY(node_new(parse, node_kind, &token, &node));
                if (parse->parent != 0)
                    CN_TRY(child_add(parse, parse->parent, node));
                else
                    parse->root = node;
                CN_TRY(push(parse, SPARQL_CLOSE, parse->parent));
                parse->parent = node;
            }
            const struct sparql_rule *rule = &sparql_rules[entry->production];
            for (uint32_t i = rule->rhs_len; i > 0; i--) CN_TRY(push(parse, sparql_rhs[rule->rhs_start + i - 1], 0));
        }
    }
}
