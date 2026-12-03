/* The unicode61, porter and trigram tokenizers of SQLite FTS5, on streamed text, and their catalog options. */
#include "fts_internal.h"

#include "bt.h"
#include "mem.h"

enum : uint32_t {
    TOKEN_MAX = FMT_INLINE_VALUE_MAX,
    WINDOW_AT = 1024,
    WINDOW_BYTES = 4096,
    EXCEPTIONS_AT = WINDOW_AT + WINDOW_BYTES,
    BUILDER_AT = 32768, /* past the exceptions of the longest option strings */
    CANCEL_EVERY = 1u << 20,
    /* SQLite's default token categories, "L* N* Co", with category 0 (unassigned) as FTS5 sets it. */
    TOKEN_CATEGORIES = 1u << 0 | 0x1Fu << 5 | 7u << 13 | 3u << 30,
};

struct tok_state {
    struct run_ctx *ctx;
    uint8_t *slab;         /* the token, the read window, then the sorted exceptions */
    uint64_t position;     /* tokens emitted from the current text */
    uint64_t since_cancel; /* bytes read since the last cancel check */
    uint64_t ascii[2];     /* ASCII token characters, one bit each */
    uint32_t exceptions;   /* non-ASCII code points whose category's answer is flipped */
    uint32_t token_len;
    uint32_t trigram[3]; /* the last characters read, folded */
    uint32_t trigram_len;
    uint8_t pending[4]; /* a UTF-8 sequence the chunk cut */
    uint8_t pending_len;
    uint8_t kind;
    uint8_t remove_diacritics;
    bool fold;
    bool in_token;
    bool large; /* the token passed an inline value and continues in the builder */
};
static_assert(sizeof(struct tok_state) <= FTS_TOK_BYTES && alignof(struct tok_state) <= 8);

static struct tok_state *state_of(struct fts_tok *tok)
{
    return (struct tok_state *)(void *)tok->state;
}

static uint32_t *exception_list(const struct tok_state *state)
{
    return (uint32_t *)(void *)(state->slab + EXCEPTIONS_AT);
}

static_assert(EXCEPTIONS_AT + FTS_SPEC_MAX * sizeof(uint32_t) <= BUILDER_AT &&
              BUILDER_AT + sizeof(struct val_builder) <= MEM_SLAB_BYTES);
static struct val_builder *token_builder(const struct tok_state *state)
{
    return (struct val_builder *)(void *)(state->slab + BUILDER_AT);
}

/* Length of the UTF-8 sequence a lead byte starts, 0 for a byte that starts none. */
static uint32_t utf8_length(uint8_t lead)
{
    return lead < 0x80 ? 1 : lead < 0xC2 ? 0 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : lead < 0xF5 ? 4 : 0;
}

static uint32_t utf8_write(uint32_t code_point, uint8_t *out)
{
    if (code_point < 0x80) {
        out[0] = (uint8_t)code_point;
        return 1;
    }
    if (code_point < 0x800) {
        out[0] = (uint8_t)(0xC0 | code_point >> 6);
        out[1] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 2;
    }
    if (code_point < 0x10000) {
        out[0] = (uint8_t)(0xE0 | code_point >> 12);
        out[1] = (uint8_t)(0x80 | (code_point >> 6 & 0x3F));
        out[2] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 3;
    }
    out[0] = (uint8_t)(0xF0 | code_point >> 18);
    out[1] = (uint8_t)(0x80 | (code_point >> 12 & 0x3F));
    out[2] = (uint8_t)(0x80 | (code_point >> 6 & 0x3F));
    out[3] = (uint8_t)(0x80 | (code_point & 0x3F));
    return 4;
}

/* The code points of an option string, in order; false at the end. The string was checked as UTF-8. */
static bool next_code_point(cn_slice *text, uint32_t *code_point)
{
    if (text->len == 0) return false;
    size_t len = base_utf8_next(text->ptr, text->len, code_point);
    text->ptr += len;
    text->len -= len;
    return true;
}

static bool contains(cn_slice text, uint32_t code_point)
{
    for (uint32_t other = 0; next_code_point(&text, &other);)
        if (other == code_point) return true;
    return false;
}

static bool option_valid(cn_slice text)
{
    if (base_utf8_check(text.ptr, text.len) != text.len) return false;
    return !contains(text, 0);
}

/* The one validator of tokenizer options, for the catalog codec and the tokenizer. */
static cn_status spec_check(const struct fts_tok_spec *spec)
{
    uint64_t chars = spec->tokenchars.len, separators_len = spec->separators.len;
    uint64_t heads = 3 + base_leb128_size(chars) + base_leb128_size(separators_len);
    if (chars > FTS_SPEC_MAX || separators_len > FTS_SPEC_MAX - chars || heads > FTS_SPEC_MAX - chars - separators_len)
        return CN_ERR_ARGUMENT;
    bool words = spec->kind == FTS_TOK_UNICODE61 || spec->kind == FTS_TOK_PORTER;
    if (!words && spec->kind != FTS_TOK_TRIGRAM) return CN_ERR_ARGUMENT;
    if (words && (spec->remove_diacritics > 2 || spec->case_sensitive)) return CN_ERR_ARGUMENT;
    if (!words && (spec->remove_diacritics != 0 || spec->tokenchars.len != 0 || spec->separators.len != 0))
        return CN_ERR_ARGUMENT;
    if (!option_valid(spec->tokenchars) || !option_valid(spec->separators)) return CN_ERR_ARGUMENT;
    cn_slice separators = spec->separators;
    for (uint32_t code_point = 0; next_code_point(&separators, &code_point);)
        if (contains(spec->tokenchars, code_point)) return CN_ERR_ARGUMENT;
    return CN_OK;
}

cn_status fts_spec_encode(const struct fts_tok_spec *spec, uint8_t out[FTS_SPEC_MAX], uint32_t *len)
{
    *len = 0;
    CN_TRY(spec_check(spec));
    base_wcursor cur = {out, out + FTS_SPEC_MAX};
    if (!base_wr_u8(&cur, FTS_TOKENIZER_VERSION) || !base_wr_u8(&cur, FTS_FORMAT_VERSION) ||
        !base_wr_u8(&cur, spec->kind) || !base_wr_u8(&cur, spec->remove_diacritics) ||
        !base_wr_u8(&cur, spec->case_sensitive) || !base_wr_leb128(&cur, spec->tokenchars.len) ||
        !base_wr_bytes(&cur, spec->tokenchars.ptr, spec->tokenchars.len) ||
        !base_wr_leb128(&cur, spec->separators.len) || !base_wr_bytes(&cur, spec->separators.ptr, spec->separators.len))
        return CN_ERR_ARGUMENT;
    *len = (uint32_t)(cur.p - out);
    return CN_OK;
}

cn_status fts_spec_decode(cn_slice bytes, struct fts_tok_spec *out)
{
    *out = (struct fts_tok_spec){0};
    struct fts_tok_spec spec = {0};
    base_cursor cur = {bytes.ptr, bytes.ptr + bytes.len};
    uint8_t case_sensitive = 0;
    uint64_t chars_len = 0, separators_len = 0;
    const uint8_t *chars = nullptr, *separators = nullptr;
    uint8_t tokenizer = 0, format = 0;
    if (bytes.len > FTS_SPEC_MAX || !base_rd_u8(&cur, &tokenizer) || !base_rd_u8(&cur, &format))
        return CN_ERR_CORRUPT_PAGE;
    // Another version's options may have another layout, so they are not read.
    if (tokenizer != FTS_TOKENIZER_VERSION || format != FTS_FORMAT_VERSION) return CN_ERR_INDEX_VERSION;
    if (!base_rd_u8(&cur, &spec.kind) || !base_rd_u8(&cur, &spec.remove_diacritics) ||
        !base_rd_u8(&cur, &case_sensitive) || case_sensitive > 1 || !base_rd_leb128(&cur, &chars_len) ||
        !base_rd_bytes(&cur, chars_len, &chars) || !base_rd_leb128(&cur, &separators_len) ||
        !base_rd_bytes(&cur, separators_len, &separators) || cur.p != cur.end)
        return CN_ERR_CORRUPT_PAGE;
    spec.case_sensitive = case_sensitive == 1;
    spec.tokenchars = (cn_slice){chars, chars_len};
    spec.separators = (cn_slice){separators, separators_len};
    if (spec_check(&spec) != CN_OK) return CN_ERR_CORRUPT_PAGE;
    *out = spec;
    return CN_OK;
}

static bool category_is_token(uint32_t code_point)
{
    return TOKEN_CATEGORIES >> fts_unicode_category(code_point) & 1;
}

static bool is_exception(const struct tok_state *state, uint32_t code_point)
{
    const uint32_t *list = exception_list(state);
    uint32_t low = 0, high = state->exceptions;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (list[mid] == code_point) return true;
        if (list[mid] < code_point)
            low = mid + 1;
        else
            high = mid;
    }
    return false;
}

/* SQLite's rule: an ASCII option character sets its bit; another flips its category's answer unless the category
 * already gives it or it is a combining mark. */
static void add_exceptions(struct tok_state *state, cn_slice text, bool token)
{
    uint32_t *list = exception_list(state);
    for (uint32_t code_point = 0; next_code_point(&text, &code_point);) {
        if (code_point < 128) {
            uint64_t bit = 1ull << (code_point & 63);
            state->ascii[code_point >> 6] =
                token ? state->ascii[code_point >> 6] | bit : state->ascii[code_point >> 6] & ~bit;
            continue;
        }
        if (category_is_token(code_point) == token || fts_unicode_is_diacritic(code_point) ||
            is_exception(state, code_point))
            continue;
        uint32_t slot = state->exceptions;
        while (slot > 0 && list[slot - 1] > code_point) {
            list[slot] = list[slot - 1];
            slot--;
        }
        list[slot] = code_point;
        state->exceptions++;
    }
}

cn_status fts_tok_open(struct fts_tok *tok, const struct fts_tok_spec *spec, struct run_ctx *ctx)
{
    memset(tok, 0, sizeof *tok);
    CN_TRY(spec_check(spec));
    struct tok_state *state = state_of(tok);
    mem_slab slab = {nullptr};
    CN_TRY(mem_slab_get(ctx->runtime, ctx->account, &slab));
    *state = (struct tok_state){.ctx = ctx,
                                .slab = slab.ptr,
                                .kind = spec->kind,
                                .remove_diacritics = spec->remove_diacritics,
                                .fold = !spec->case_sensitive};
    for (uint32_t code_point = 1; code_point < 128; code_point++)
        if (category_is_token(code_point)) state->ascii[code_point >> 6] |= 1ull << (code_point & 63);
    add_exceptions(state, spec->tokenchars, true);
    add_exceptions(state, spec->separators, false);
    return CN_OK;
}

/* Ready for a new text, also after an error. */
static void text_reset(struct tok_state *state)
{
    state->position = 0;
    state->since_cancel = 0;
    state->token_len = 0;
    state->trigram_len = 0;
    state->pending_len = 0;
    state->in_token = false;
    if (state->large) val_builder_close(token_builder(state));
    state->large = false;
}

void fts_tok_close(struct fts_tok *tok)
{
    struct tok_state *state = state_of(tok);
    if (state->slab != nullptr) {
        text_reset(state);
        mem_slab_put(state->ctx->runtime, state->ctx->account, (mem_slab){state->slab});
    }
    memset(tok, 0, sizeof *tok);
}

static cn_status emit_token(struct tok_state *state, const uint8_t *bytes, uint32_t len, fts_emit_fn *emit,
                            void *emit_ctx)
{
    val_ref token = {.tag = FMT_TAG_STRING, .u.s = {bytes, len}};
    CN_TRY(emit(emit_ctx, &token, state->position));
    state->position++;
    return CN_OK;
}

/* A token past an inline value goes on in a builder, the buffer being its next piece. */
static cn_status token_spill(struct tok_state *state)
{
    if (!state->large) {
        state->large = true;
        CN_TRY(val_builder_init(token_builder(state), state->ctx, FMT_TAG_STRING));
    }
    CN_TRY(val_builder_append(token_builder(state), (cn_slice){state->slab, state->token_len}));
    state->token_len = 0;
    return CN_OK;
}

static cn_status emit_large(struct tok_state *state, fts_emit_fn *emit, void *emit_ctx)
{
    val_ref token;
    cn_status status = token_spill(state);
    if (status == CN_OK) status = val_builder_finish(token_builder(state), &token);
    if (status != CN_OK) return status;
    status = emit(emit_ctx, &token, state->position);
    if (token.tag == FMT_TAG_LOB_REF) lob_drop_temp(state->ctx, (const lob_loc *)(const void *)token.u.raw);
    val_builder_close(token_builder(state));
    state->large = false;
    if (status == CN_OK) state->position++;
    return status;
}

static cn_status word_end(struct tok_state *state, fts_emit_fn *emit, void *emit_ctx)
{
    state->in_token = false;
    if (state->large) return emit_large(state, emit, emit_ctx);
    uint32_t len = state->token_len;
    if (state->kind != FTS_TOK_PORTER || len < FTS_PORTER_MIN || len > FTS_PORTER_MAX)
        return emit_token(state, state->slab, len, emit, emit_ctx);
    uint8_t stem[FTS_PORTER_MAX + 1];
    memcpy(stem, state->slab, len);
    fts_porter_stem(stem, &len);
    return emit_token(state, stem, len, emit, emit_ctx);
}

static cn_status word_char(struct tok_state *state, uint32_t code_point, fts_emit_fn *emit, void *emit_ctx)
{
    bool token = code_point < 128 ? state->ascii[code_point >> 6] >> (code_point & 63) & 1
                                  : category_is_token(code_point) != is_exception(state, code_point);
    if (!state->in_token) {
        if (!token) return CN_OK;
        state->in_token = true;
        state->token_len = 0;
    } else if (!token && (code_point < 128 || !fts_unicode_is_diacritic(code_point))) {
        return word_end(state, emit, emit_ctx);
    }
    uint32_t folded =
        code_point < 128 ? fts_unicode_fold(code_point, 0) : fts_unicode_fold(code_point, state->remove_diacritics);
    if (folded == 0) return CN_OK;
    uint8_t bytes[4];
    uint32_t len = utf8_write(folded, bytes);
    if (len > TOKEN_MAX - state->token_len) CN_TRY(token_spill(state));
    memcpy(state->slab + state->token_len, bytes, len);
    state->token_len += len;
    return CN_OK;
}

static cn_status trigram_char(struct tok_state *state, uint32_t code_point, fts_emit_fn *emit, void *emit_ctx)
{
    uint32_t folded = state->fold ? fts_unicode_fold(code_point, 0) : code_point;
    if (folded == 0) return CN_OK;
    if (state->trigram_len == 3) {
        state->trigram[0] = state->trigram[1];
        state->trigram[1] = state->trigram[2];
        state->trigram_len = 2;
    }
    state->trigram[state->trigram_len++] = folded;
    if (state->trigram_len < 3) return CN_OK;
    uint8_t bytes[12];
    uint32_t len = 0;
    for (uint32_t i = 0; i < 3; i++) len += utf8_write(state->trigram[i], bytes + len);
    return emit_token(state, bytes, len, emit, emit_ctx);
}

static cn_status code_point_in(struct tok_state *state, uint32_t code_point, bool multibyte, fts_emit_fn *emit,
                               void *emit_ctx)
{
    // FTS5 reads U+FFFE and U+FFFF as U+FFFD.
    if (multibyte && (code_point & ~1u) == 0xFFFE) code_point = 0xFFFD;
    if (state->kind == FTS_TOK_TRIGRAM) return trigram_char(state, code_point, emit, emit_ctx);
    return word_char(state, code_point, emit, emit_ctx);
}

/* Completes a sequence the last chunk cut with the first bytes of this one; *used is what it took. */
static cn_status pending_in(struct tok_state *state, cn_slice chunk, fts_emit_fn *emit, void *emit_ctx, uint64_t *used)
{
    uint32_t need = utf8_length(state->pending[0]);
    *used = 0;
    while (state->pending_len < need && *used < chunk.len) state->pending[state->pending_len++] = chunk.ptr[(*used)++];
    if (state->pending_len < need) return CN_OK;
    uint32_t code_point = 0;
    if (base_utf8_next(state->pending, need, &code_point) != need) return CN_ERR_ARGUMENT;
    state->pending_len = 0;
    return code_point_in(state, code_point, true, emit, emit_ctx);
}

static cn_status chunk_in(struct tok_state *state, cn_slice chunk, fts_emit_fn *emit, void *emit_ctx)
{
    uint64_t i = 0;
    if (state->pending_len > 0) CN_TRY(pending_in(state, chunk, emit, emit_ctx, &i));
    while (i < chunk.len) {
        if (state->since_cancel++ == CANCEL_EVERY) {
            state->since_cancel = 0;
            const _Atomic(uint32_t) *cancel = state->ctx->cancel;
            if (cancel != nullptr && atomic_load_explicit(cancel, memory_order_relaxed) != 0) return CN_ERR_CANCELLED;
        }
        uint8_t lead = chunk.ptr[i];
        if (lead < 0x80) {
            CN_TRY(code_point_in(state, lead, false, emit, emit_ctx));
            i++;
            continue;
        }
        uint32_t need = utf8_length(lead);
        if (need != 0 && chunk.len - i < need) {
            memcpy(state->pending, chunk.ptr + i, chunk.len - i);
            state->pending_len = (uint8_t)(chunk.len - i);
            return CN_OK;
        }
        uint32_t code_point = 0;
        size_t len = base_utf8_next(chunk.ptr + i, chunk.len - i, &code_point);
        if (len == 0) return CN_ERR_ARGUMENT;
        CN_TRY(code_point_in(state, code_point, true, emit, emit_ctx));
        i += len;
    }
    return CN_OK;
}

static cn_status tokenize(struct tok_state *state, cn_slice chunk, bool last, fts_emit_fn *emit, void *emit_ctx,
                          uint64_t *count)
{
    CN_TRY(chunk_in(state, chunk, emit, emit_ctx));
    if (!last) return CN_OK;
    // A sequence cut at the end is checked whole, so the error is the same as for a sequence cut in the middle.
    if (state->pending_len > 0) return CN_ERR_ARGUMENT;
    if (state->in_token) CN_TRY(word_end(state, emit, emit_ctx));
    *count = state->position;
    text_reset(state);
    return CN_OK;
}

cn_status fts_tokenize(struct fts_tok *tok, cn_slice chunk, bool last, fts_emit_fn *emit, void *emit_ctx)
{
    struct tok_state *state = state_of(tok);
    uint64_t count = 0;
    cn_status status = tokenize(state, chunk, last, emit, emit_ctx, &count);
    if (status != CN_OK) text_reset(state);
    return status;
}

cn_status fts_tokenize_value(struct fts_tok *tok, const val_ref *text, fts_emit_fn *emit, void *emit_ctx,
                             uint64_t *count)
{
    *count = 0;
    struct tok_state *state = state_of(tok);
    lob_loc loc;
    memcpy(&loc, text->u.raw, sizeof loc);
    if (text->tag == FMT_TAG_LOB_REF ? loc.lob.inner_tag != FMT_TAG_STRING : text->tag != FMT_TAG_STRING)
        return CN_ERR_TYPE;
    struct val_reader reader;
    cn_status status = val_reader_open(&reader, text, state->ctx);
    uint8_t *window = state->slab + WINDOW_AT;
    while (status == CN_OK) {
        uint32_t got = 0;
        status = val_reader_read(&reader, window, WINDOW_BYTES, &got);
        bool last = status == CN_EOF;
        if (status != CN_OK && !last) break;
        status = tokenize(state, (cn_slice){window, got}, last, emit, emit_ctx, count);
        if (last && status == CN_OK) return CN_OK;
    }
    text_reset(state);
    return status;
}
