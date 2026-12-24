/* The parser of fts.query expressions: a streaming lexer and an operator-precedence parser. Its only nesting state is
 * three bits per open group, kept in one word and spilled to the caller's stack when the word is full. */
#include "fts_internal.h"

enum : uint8_t {
    ST_SPACE,
    ST_BARE,
    ST_QUOTED,
    ST_QUOTE_END,
    ST_NEAR_WAIT,
    ST_NEAR_NUMBER,
    ST_NEAR_DIGITS,
    ST_NEAR_CLOSE,
};

/* Precedence, lowest first; bit (prec - 1) of pending marks a waiting operator of that precedence. */
enum : uint8_t { PREC_OR = 1, PREC_AND = 2, PREC_NOT = 3 };
enum : uint32_t { FRAME_BITS = 3, FRAMES_PER_WORD = 21, END = 256 };

static const uint8_t op_kind[] = {[PREC_OR] = FTS_EXPR_OR, [PREC_AND] = FTS_EXPR_AND, [PREC_NOT] = FTS_EXPR_NOT};

static bool is_space(uint32_t next)
{
    return next == ' ' || next == '\t' || next == '\n' || next == '\r' || next == '\v' || next == '\f';
}

/* FTS5's bareword characters. */
static bool is_bare(uint32_t next)
{
    return (next >= 0x80 && next != END) || (next >= '0' && next <= '9') || (next >= 'a' && next <= 'z') ||
           (next >= 'A' && next <= 'Z') || next == '_' || next == 0x1A;
}

static cn_status refuse(struct fts_expr *parser, struct base_error *err, uint64_t position, const char *message)
{
    parser->done = true;
    base_error_set(err, CN_ERR_SYNTAX, 0, message);
    if (err != nullptr) err->position = position;
    return CN_ERR_SYNTAX;
}

static cn_status emit(struct fts_expr *parser, uint8_t kind, uint8_t flags, uint64_t position)
{
    struct fts_expr_event event = {.kind = kind, .flags = flags, .position = position};
    return parser->emit(parser->emit_ctx, &event);
}

static cn_status emit_bytes(struct fts_expr *parser, const uint8_t *bytes, uint64_t len, uint64_t position)
{
    if (len == 0) return CN_OK;
    struct fts_expr_event event = {.kind = FTS_EXPR_TERM_BYTES, .bytes = {bytes, len}, .position = position};
    return parser->emit(parser->emit_ctx, &event);
}

/* Emits every waiting operator of at least prec, highest first, and then puts op on wait unless it is 0. */
static cn_status reduce(struct fts_expr *parser, uint8_t prec, uint8_t oper, uint64_t position)
{
    for (uint8_t level = PREC_NOT; level >= prec && level > 0; level--) {
        if (!(parser->pending & 1u << (level - 1))) continue;
        parser->pending &= (uint8_t)~(1u << (level - 1));
        CN_TRY(emit(parser, op_kind[level], 0, position));
    }
    if (oper != 0) {
        parser->pending |= (uint8_t)(1u << (oper - 1));
        parser->expect_operand = true;
    }
    return CN_OK;
}

/* An operand where an operator was due is joined to the left side with AND, as FTS5 reads "a b". */
static cn_status operand_begin(struct fts_expr *parser, uint64_t position)
{
    if (parser->in_near) {
        parser->phrases++;
        return CN_OK;
    }
    if (!parser->expect_operand) CN_TRY(reduce(parser, PREC_AND, PREC_AND, position));
    parser->expect_operand = false;
    return CN_OK;
}

static cn_status term_begin(struct fts_expr *parser, uint8_t flags)
{
    CN_TRY(operand_begin(parser, parser->start));
    return emit(parser, FTS_EXPR_TERM_BEGIN, flags, parser->start);
}

static cn_status frame_push(struct fts_expr *parser)
{
    if (parser->depth > 0 && parser->depth % FRAMES_PER_WORD == 0) {
        CN_TRY(parser->stack.push(parser->stack.ctx, parser->frames));
        parser->frames = 0;
    }
    parser->frames = parser->frames << FRAME_BITS | parser->pending;
    parser->depth++;
    parser->pending = 0;
    return CN_OK;
}

static cn_status frame_pop(struct fts_expr *parser)
{
    parser->pending = (uint8_t)(parser->frames & 7);
    parser->frames >>= FRAME_BITS;
    parser->depth--;
    if (parser->depth > 0 && parser->depth % FRAMES_PER_WORD == 0) {
        cn_status status = parser->stack.pop(parser->stack.ctx, &parser->frames);
        if (status != CN_OK) return status == CN_EOF ? CN_ERR_INTERNAL : status;
    }
    return CN_OK;
}

static bool head_is(const struct fts_expr *parser, const char *word)
{
    size_t len = strlen(word);
    return parser->word_len == len && memcmp(parser->head, word, len) == 0;
}

/* A whole bareword of at most four bytes: a keyword, the start of NEAR, or a term (*term set). */
static cn_status short_word(struct fts_expr *parser, struct base_error *err, bool *term)
{
    *term = false;
    uint8_t oper = head_is(parser, "AND")   ? PREC_AND
                   : head_is(parser, "OR")  ? PREC_OR
                   : head_is(parser, "NOT") ? PREC_NOT
                                            : 0;
    if (oper != 0 && parser->in_near) return refuse(parser, err, parser->start, "fts.query: NEAR takes phrases only");
    if (oper != 0) {
        parser->state = ST_SPACE;
        if (oper == PREC_NOT && parser->expect_operand) {
            // There is one waiting operator per precedence, so a NOT that would wait behind another NOT is refused.
            if (parser->pending & 1u << (PREC_NOT - 1))
                return refuse(parser, err, parser->start, "fts.query: expected a term");
            CN_TRY(emit(parser, FTS_EXPR_ALL, 0, parser->start));
            parser->expect_operand = false;
        }
        if (parser->expect_operand) return refuse(parser, err, parser->start, "fts.query: expected a term");
        return reduce(parser, oper, oper, parser->start);
    }
    if (head_is(parser, "NEAR") && !parser->in_near) {
        parser->state = ST_NEAR_WAIT;
        parser->near_space = false;
        return CN_OK;
    }
    *term = true;
    CN_TRY(term_begin(parser, 0));
    return emit_bytes(parser, parser->head, parser->word_len, parser->start);
}

/* The character after a term: a star makes the term a prefix and is consumed; anything else is read again. */
static cn_status term_end(struct fts_expr *parser, uint32_t next, bool *taken)
{
    *taken = next == '*';
    parser->state = ST_SPACE;
    return emit(parser, FTS_EXPR_TERM_END, *taken ? FTS_EXPR_PREFIX : 0, parser->start);
}

static cn_status near_close(struct fts_expr *parser, uint64_t position, struct base_error *err)
{
    if (parser->phrases < 2) return refuse(parser, err, position, "fts.query: NEAR needs two phrases or more");
    struct fts_expr_event event = {
        .kind = FTS_EXPR_NEAR_END, .number = parser->number, .count = parser->phrases, .position = parser->start};
    parser->in_near = false;
    parser->state = ST_SPACE;
    return parser->emit(parser->emit_ctx, &event);
}

static cn_status at_end(struct fts_expr *parser, uint64_t position, struct base_error *err)
{
    if (parser->in_near) return refuse(parser, err, position, "fts.query: NEAR is not closed");
    if (parser->expect_operand) return refuse(parser, err, position, "fts.query: expected a term");
    if (parser->depth > 0) return refuse(parser, err, position, "fts.query: unbalanced parenthesis");
    parser->done = true;
    return reduce(parser, PREC_OR, 0, position);
}

static cn_status space_char(struct fts_expr *parser, uint32_t next, uint64_t position, struct base_error *err)
{
    if (next == END) return at_end(parser, position, err);
    if (is_space(next)) return CN_OK;
    parser->start = position;
    if (is_bare(next)) {
        parser->state = ST_BARE;
        parser->word_len = 1;
        parser->head[0] = (uint8_t)next;
        return CN_OK;
    }
    if (next == '"') {
        parser->state = ST_QUOTED;
        return term_begin(parser, FTS_EXPR_QUOTED);
    }
    if (next == '(' && !parser->in_near) {
        if (!parser->expect_operand) CN_TRY(reduce(parser, PREC_AND, PREC_AND, position));
        parser->expect_operand = true;
        return frame_push(parser);
    }
    if (next == ')' && parser->in_near) {
        parser->number = FTS_NEAR_DEFAULT;
        return near_close(parser, position, err);
    }
    if (next == ')') {
        if (parser->depth == 0) return refuse(parser, err, position, "fts.query: unbalanced parenthesis");
        if (parser->expect_operand) return refuse(parser, err, position, "fts.query: expected a term");
        CN_TRY(reduce(parser, PREC_OR, 0, position));
        return frame_pop(parser);
    }
    if (next == ',' && parser->in_near) {
        parser->state = ST_NEAR_NUMBER;
        return CN_OK;
    }
    return refuse(parser, err, position, "fts.query: unexpected character");
}

static cn_status near_char(struct fts_expr *parser, uint32_t next, uint64_t position, struct base_error *err,
                           bool *taken)
{
    bool digit = next >= '0' && next <= '9';
    switch (parser->state) {
    case ST_NEAR_NUMBER:
        if (is_space(next)) return CN_OK;
        if (!digit) return refuse(parser, err, position, "fts.query: expected a NEAR distance");
        parser->start = position;
        parser->number = next - '0';
        parser->state = ST_NEAR_DIGITS;
        return CN_OK;
    case ST_NEAR_DIGITS:
        if (digit) {
            if (ckd_mul(&parser->number, parser->number, 10u) || ckd_add(&parser->number, parser->number, next - '0'))
                return refuse(parser, err, parser->start, "fts.query: NEAR distance is too large");
            return CN_OK;
        }
        parser->state = ST_NEAR_CLOSE;
        [[fallthrough]];
    default:
        if (is_space(next)) return CN_OK;
        if (next != ')') return refuse(parser, err, position, "fts.query: expected ')' after the NEAR distance");
        return near_close(parser, position, err);
    case ST_NEAR_WAIT:
        if (is_space(next)) {
            parser->near_space = true;
            return CN_OK;
        }
        if (next == '(') {
            CN_TRY(operand_begin(parser, parser->start));
            CN_TRY(emit(parser, FTS_EXPR_NEAR_BEGIN, 0, parser->start));
            parser->in_near = true;
            parser->phrases = 0;
            parser->state = ST_SPACE;
            return CN_OK;
        }
        CN_TRY(term_begin(parser, 0));
        CN_TRY(emit_bytes(parser, parser->head, parser->word_len, parser->start));
        return term_end(parser, parser->near_space ? 0 : next, taken);
    }
}

cn_status fts_expr_feed(struct fts_expr *parser, cn_slice chunk, bool last, struct base_error *err)
{
    CN_ASSERT(!parser->done);
    // A run of term bytes inside the chunk, [run, i), emitted at once.
    uint64_t run = 0;
    bool in_run = parser->state == ST_QUOTED || (parser->state == ST_BARE && parser->word_len > 4);
    for (uint64_t i = 0; i <= chunk.len; i++) {
        if (i == chunk.len && !last) break;
        uint32_t next = i == chunk.len ? END : chunk.ptr[i];
        uint64_t position = parser->offset + i;
        bool taken = true;
        cn_status status = CN_OK;
        switch (parser->state) {
        case ST_SPACE:
            status = space_char(parser, next, position, err);
            in_run = parser->state == ST_QUOTED;
            run = i + 1;
            break;
        case ST_BARE:
            if (is_bare(next)) {
                if (++parser->word_len <= 4) {
                    parser->head[parser->word_len - 1] = (uint8_t)next;
                } else if (!in_run) {
                    status = term_begin(parser, 0);
                    if (status == CN_OK) status = emit_bytes(parser, parser->head, 4, parser->start);
                    in_run = true;
                    run = i;
                }
                break;
            }
            bool term = true;
            if (in_run) {
                status = emit_bytes(parser, chunk.ptr + run, i - run, parser->offset + run);
                in_run = false;
            } else {
                status = short_word(parser, err, &term);
            }
            if (status == CN_OK && term)
                status = term_end(parser, next, &taken);
            else
                taken = false;
            break;
        case ST_QUOTED:
            if (next == END) {
                status = refuse(parser, err, parser->start, "fts.query: the phrase is not closed");
            } else if (next == '"') {
                status = emit_bytes(parser, chunk.ptr + run, i - run, parser->offset + run);
                parser->state = ST_QUOTE_END;
                in_run = false;
            }
            break;
        case ST_QUOTE_END:
            if (next == '"') {
                parser->state = ST_QUOTED;
                in_run = true;
                run = i;
            } else {
                status = term_end(parser, next, &taken);
            }
            break;
        default: status = near_char(parser, next, position, err, &taken); break;
        }
        if (status != CN_OK) {
            parser->done = true;
            return status;
        }
        if (!taken) i--;
    }
    if (in_run && !parser->done) CN_TRY(emit_bytes(parser, chunk.ptr + run, chunk.len - run, parser->offset + run));
    parser->offset += chunk.len;
    return CN_OK;
}

void fts_expr_init(struct fts_expr *parser, const struct fts_expr_stack *stack, fts_expr_emit_fn *emit_fn,
                   void *emit_ctx)
{
    *parser = (struct fts_expr){.stack = *stack, .emit = emit_fn, .emit_ctx = emit_ctx, .expect_operand = true};
}
