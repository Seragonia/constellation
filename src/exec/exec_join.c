#include "exec_internal.h"
#include "pc.h"

/* Join: each input runs once as a sub-plan into a rewindable spool, sorted on its join key. The merge pairs bound keys,
 * replaying the current group of equal right keys for each left row of that key. Under UNBOUND_COMPATIBLE a nested
 * loop over the spools then pairs every row with an unbound key, so the two paths never give one pair twice. Kinds
 * other than inner mark matches in one bitmap, read by a last pass over the spools. */

enum : uint8_t { PH_LEFT, PH_RIGHT, PH_MERGE, PH_SCAN_RIGHT, PH_LOOP, PH_FINAL_LEFT, PH_FINAL_RIGHT, PH_DONE };
enum : uint8_t { KEY_BOUND, KEY_NEVER, KEY_UNBOUND };
enum : uint32_t { SLAB_LEFT, SLAB_RIGHT, SLAB_GROUP, SLAB_REPLAY, SLAB_PAIR, N_SLABS };
enum : uint32_t { SPOOL_LEFT, SPOOL_RIGHT, SPOOL_GROUP, N_SPOOLS };

struct join_state {
    struct exec_spool spools[N_SPOOLS];
    struct pc_array matched; /* bit 2 x ordinal for a left row, 2 x ordinal + 1 for a right row */
    struct pc_array counts;  /* COUNT: matches per left ordinal */
    struct exec_expr predicate;
    mem_slab slabs[N_SLABS];
    struct exec_cursor left, right, replay;
    plan_ref left_keys, right_keys;
    uint64_t group_ord; /* the right ordinal of the group's first row */
    uint64_t replay_ord;
    uint32_t replay_idx;
    uint32_t n_keys, n_left, mark_col;
    uint8_t phase, kind, rule, mode;
    uint8_t has_predicate, matched_open, counts_open;
    uint8_t spool_open[N_SPOOLS];
    uint8_t group, group_spilled, replaying, replay_from_spool;
    uint8_t right_unbound, left_class, left_classed, inner;
    uint8_t pad_unbound; /* PLAN_MISSING_UNBOUND: the padded side of an unmatched row reads as unbound */
    uint8_t key_loose;  /* the last key_run met a list, a map or a NaN, whose equal keys may hold unequal values */
    uint8_t left_loose; /* key_loose of the left row being paired */
    uint8_t parked;
    uint8_t calling; /* 1 + the spool a pending sub-plan call writes */
    struct run_ctx *run;
    struct tmp_stream tail; /* the key's bytes past the window */
    uint8_t tail_open;
    uint64_t key_len;
    alignas(8) uint8_t key[EXEC_KEY_WINDOW]; /* the group's key in the merge; one column's key in the nested loop */
};
static_assert(sizeof(struct join_state) <= MEM_SLAB_BYTES);
static_assert((size_t)2 * EXEC_COLS_MAX * sizeof(struct exec_col_def) <= MEM_SLAB_BYTES);

struct join_priv {
    mem_slab state;
};

static struct join_state *join_of(exec_op *oper)
{
    return ((struct join_priv *)(void *)oper->priv)->state.ptr;
}

static struct exec_batch *slab_batch(struct join_state *state, uint32_t idx)
{
    return state->slabs[idx].ptr;
}

/* Keys: each key column's val_key, stored in state->key or compared with it as it is made. */

struct key_sink {
    struct val_sink base;
    struct join_state *state;
    uint64_t pos;
    int sign;
};

/* The stored key: its first window in the state slab, the rest in a temp stream, as the sorter keeps long keys. */
static void key_reset(struct join_state *state)
{
    if (state->tail_open) tmp_stream_drop(&state->tail);
    state->tail_open = 0;
    state->key_len = 0;
}

static cn_status key_store(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct join_state *state = ((struct key_sink *)sink)->state;
    if (state->key_len < EXEC_KEY_WINDOW) {
        uint32_t room = EXEC_KEY_WINDOW - (uint32_t)state->key_len;
        uint32_t part = n < room ? n : room;
        memcpy(state->key + state->key_len, bytes, part);
        state->key_len += part;
        bytes += part;
        n -= part;
    }
    if (n == 0) return CN_OK;
    if (!state->tail_open) {
        CN_TRY(tmp_stream_create(state->run, TMP_REWINDABLE, &state->tail));
        state->tail_open = 1;
    }
    CN_TRY(tmp_stream_append(&state->tail, (cn_slice){bytes, n}));
    state->key_len += n;
    return CN_OK;
}

static cn_status key_seal(struct join_state *state)
{
    return state->tail_open ? tmp_stream_seal(&state->tail) : CN_OK;
}

static cn_status key_compare(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_sink *cmp = (struct key_sink *)sink;
    struct join_state *state = cmp->state;
    while (n > 0 && cmp->sign == 0) {
        if (cmp->pos >= state->key_len) {
            cmp->sign = 1;
            break;
        }
        uint8_t chunk[512];
        const uint8_t *ref = chunk;
        uint64_t avail = state->key_len - cmp->pos;
        uint32_t part = avail < n ? (uint32_t)avail : n;
        if (cmp->pos < EXEC_KEY_WINDOW) {
            uint32_t room = EXEC_KEY_WINDOW - (uint32_t)cmp->pos;
            part = part < room ? part : room;
            ref = state->key + cmp->pos;
        } else {
            uint32_t got = 0;
            part = part < sizeof chunk ? part : (uint32_t)sizeof chunk;
            CN_TRY(tmp_stream_read_at(&state->tail, cmp->pos - EXEC_KEY_WINDOW, chunk, part, &got));
            if (got != part) return CN_ERR_INTERNAL;
        }
        int diff = memcmp(bytes, ref, part);
        if (diff != 0) cmp->sign = diff < 0 ? -1 : 1;
        cmp->pos += part;
        bytes += part;
        n -= part;
    }
    return CN_OK;
}

static cn_status key_discard(struct val_sink *, const uint8_t *, uint32_t)
{
    return CN_OK;
}

static int key_sign(const struct key_sink *cmp)
{
    if (cmp->sign != 0) return cmp->sign;
    return cmp->pos < cmp->state->key_len ? -1 : 0;
}

/* Key columns first to end of row into sink; stops at the first key that never matches or is unbound. */
static cn_status key_run(exec_op *oper, plan_ref keys, uint32_t first, uint32_t end, const struct exec_batch *batch,
                         uint32_t row, struct val_sink *sink, uint8_t *cls)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *cls = KEY_BOUND;
    state->key_loose = 0;
    for (uint32_t i = first; i < end; i++) {
        val_ref value;
        CN_TRY(exec_exprs_eval(ctx, keys, i, batch, row, &value));
        bool nan = value.tag == FMT_TAG_FLOAT && value.u.f != value.u.f;
        if (value.tag == FMT_TAG_LIST || value.tag == FMT_TAG_MAP || nan) state->key_loose = 1;
        bool compatible = state->rule == PLAN_UNBOUND_COMPATIBLE;
        if (value.tag == FMT_TAG_UNBOUND) {
            *cls = compatible ? KEY_UNBOUND : KEY_NEVER;
            return CN_OK;
        }
        if (value.tag == FMT_TAG_NULL && !compatible && state->rule != PLAN_SQL_NOT_DISTINCT) {
            *cls = KEY_NEVER;
            return CN_OK;
        }
        cn_status status = val_key(&value, state->mode, ctx->run.pool, sink);
        if (status == CN_ERR_UNSUPPORTED)
            return base_error_set(ctx->run.error, status, 0, "join key over a large value");
        CN_TRY(status);
    }
    return CN_OK;
}

/* Pairs. Right key expressions name right columns after the left ones, so right rows are read through the pair batch,
 * which holds one row of the left columns then the right ones. */

static cn_status pair_load(exec_op *oper, const struct exec_batch *left, uint32_t left_row,
                           const struct exec_batch *right, uint32_t right_row)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *pair = slab_batch(state, SLAB_PAIR);
    exec_batch_unref(ctx->lobs, pair);
    exec_batch_clear(pair);
    CN_TRY(exec_batch_row_begin(pair));
    if (left != nullptr) CN_TRY(exec_copy_cells(ctx, left, left_row, pair, 0));
    if (right != nullptr) CN_TRY(exec_copy_cells(ctx, right, right_row, pair, state->n_left));
    cn_status status = exec_batch_row_end(ctx, pair);
    return status == CN_PENDING ? CN_ERR_INTERNAL : status;
}

static bool pairs_out(uint8_t kind)
{
    return kind == PLAN_JOIN_INNER || kind == PLAN_JOIN_LEFT || kind == PLAN_JOIN_FULL;
}

/* Whether every key of the loaded pair is equal by val_equal: a NaN, or a list or map with a null item, has the key of
 * its twin and is not equal to it. The left value is copied out of the scratch the right one's evaluation reuses. */
static cn_status pair_equal(exec_op *oper, bool *equal)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const struct exec_batch *pair = slab_batch(state, SLAB_PAIR);
    uint8_t held[FMT_INLINE_VALUE_MAX];
    *equal = true;
    for (uint32_t i = 0; i < state->n_keys && *equal; i++) {
        val_ref left, right;
        int8_t tri = 0;
        CN_TRY(exec_exprs_eval(ctx, state->left_keys, i, pair, 0, &left));
        if (exec_tag_body(left.tag) == EXEC_BODY_BYTES && left.u.s.len > 0) {
            if (left.u.s.len > sizeof held) return CN_ERR_INTERNAL;
            memcpy(held, left.u.s.ptr, left.u.s.len);
            left.u.s.ptr = held;
        }
        CN_TRY(exec_exprs_eval(ctx, state->right_keys, i, pair, 0, &right));
        CN_TRY(val_equal(&left, &right, state->mode, ctx->vals, &tri));
        *equal = tri == 1;
    }
    return CN_OK;
}

/* The loaded pair: tested, marked, and emitted for the kinds that output pairs. CN_PENDING: made again. */
static cn_status pair_take(exec_op *oper, uint64_t left_ord, uint64_t right_ord)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const struct exec_batch *pair = slab_batch(state, SLAB_PAIR);
    if (state->left_loose && state->rule != PLAN_SQL_NOT_DISTINCT) {
        bool equal = false;
        CN_TRY(pair_equal(oper, &equal));
        if (!equal) return CN_OK;
    }
    if (state->has_predicate) {
        int8_t tri = 0;
        CN_TRY(exec_expr_test(&state->predicate, pair, 0, &tri));
        if (tri != 1) return CN_OK;
    }
    if (state->matched_open) {
        CN_TRY(pc_bitmap_set(&state->matched, 2 * left_ord));
        if (state->kind == PLAN_JOIN_FULL) CN_TRY(pc_bitmap_set(&state->matched, 2 * right_ord + 1));
    }
    if (state->counts_open) { /* COUNT never emits here, so a row is counted once */
        uint64_t count = 0;
        CN_TRY(pc_array_get(&state->counts, left_ord, &count));
        if (count == INT64_MAX) return base_error_set(ctx->run.error, CN_ERR_ARGUMENT, 0, "integer overflow");
        count++;
        CN_TRY(pc_array_set(&state->counts, left_ord, &count));
    }
    if (!pairs_out(state->kind)) return CN_OK;
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    CN_TRY(exec_copy_cells(ctx, pair, 0, out, 0));
    return exec_row_end_or_emit(oper, out);
}

/* The group of equal right keys: a batch, and a spool of the batches before it once it outgrows one. */

static cn_status group_spill(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *group = slab_batch(state, SLAB_GROUP);
    if (!state->spool_open[SPOOL_GROUP]) {
        CN_TRY(exec_spool_open(&state->spools[SPOOL_GROUP], ctx, TMP_REWINDABLE));
        state->spool_open[SPOOL_GROUP] = 1;
    }
    CN_TRY(exec_spool_write(&state->spools[SPOOL_GROUP], group));
    exec_batch_clear(group); /* its references moved into the spool */
    state->group_spilled = 1;
    return CN_OK;
}

static cn_status group_add(exec_op *oper, const struct exec_batch *right, uint32_t row)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *group = slab_batch(state, SLAB_GROUP);
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        cn_status status = exec_batch_row_begin(group);
        if (status == CN_OK) status = exec_copy_cells(ctx, right, row, group, 0);
        if (status == CN_OK) status = exec_batch_row_end(ctx, group);
        if (status != CN_PENDING) return status;
        CN_TRY(group_spill(oper));
    }
    return CN_ERR_INTERNAL;
}

static void group_drop(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    struct exec_batch *group = slab_batch(state, SLAB_GROUP);
    exec_batch_unref(exec_op_ctx(oper)->lobs, group);
    exec_batch_clear(group);
    if (state->spool_open[SPOOL_GROUP]) exec_spool_close(&state->spools[SPOOL_GROUP]);
    state->spool_open[SPOOL_GROUP] = 0;
    state->group = 0;
    state->group_spilled = 0;
}

/* The right row's key class, its key stored when store is set and compared with the stored key otherwise. */
static cn_status right_key(exec_op *oper, uint32_t row, bool store, uint8_t *cls, int *sign)
{
    struct join_state *state = join_of(oper);
    CN_TRY(pair_load(oper, nullptr, 0, state->right.batch, row));
    struct key_sink sink = {{store ? key_store : key_compare}, state, 0, 0};
    if (store) key_reset(state);
    CN_TRY(key_run(oper, state->right_keys, 0, state->n_keys, slab_batch(state, SLAB_PAIR), 0, &sink.base, cls));
    if (store) CN_TRY(key_seal(state));
    *sign = key_sign(&sink);
    return CN_OK;
}

/* Reads the next run of right rows with one bound key into the group: CN_EOF when no bound right row is left. */
static cn_status group_form(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    uint32_t row = 0;
    uint8_t cls = KEY_NEVER;
    int sign = 0;
    while (cls != KEY_BOUND) {
        CN_TRY(exec_cursor_get(&state->right, &row));
        CN_TRY(right_key(oper, row, true, &cls, &sign));
        if (cls != KEY_BOUND) exec_cursor_next(&state->right);
    }
    state->group = 1;
    state->group_ord = state->right.ord;
    for (;;) {
        CN_TRY(group_add(oper, state->right.batch, row));
        exec_cursor_next(&state->right);
        cn_status status = exec_cursor_get(&state->right, &row);
        if (status == CN_EOF) break;
        CN_TRY(status);
        CN_TRY(right_key(oper, row, false, &cls, &sign));
        if (cls != KEY_BOUND || sign != 0) break;
    }
    if (state->group_spilled) CN_TRY(exec_spool_seal(&state->spools[SPOOL_GROUP]));
    return CN_OK;
}

static cn_status replay_start(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    state->replaying = 1;
    state->replay_ord = state->group_ord;
    state->replay_idx = 0;
    state->replay_from_spool = state->group_spilled;
    return state->group_spilled ? exec_cursor_rewind(&state->replay) : CN_OK;
}

/* Pairs the current left row with each row of the group; CN_OK at the group's end. */
static cn_status replay(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    struct exec_batch *group = slab_batch(state, SLAB_GROUP);
    uint32_t left_row = 0;
    CN_TRY(exec_cursor_get(&state->left, &left_row));
    for (;;) {
        const struct exec_batch *batch = group;
        uint32_t row = 0;
        if (state->replay_from_spool) {
            cn_status status = exec_cursor_get(&state->replay, &row);
            if (status == CN_EOF) {
                state->replay_from_spool = 0;
                continue;
            }
            CN_TRY(status);
            batch = state->replay.batch;
        } else {
            if (state->replay_idx >= exec_live_count(group)) return CN_OK;
            row = exec_live_row(group, state->replay_idx);
        }
        CN_TRY(pair_load(oper, state->left.batch, left_row, batch, row));
        CN_TRY(pair_take(oper, state->left.ord, state->replay_ord));
        if (state->replay_from_spool)
            exec_cursor_next(&state->replay);
        else
            state->replay_idx++;
        state->replay_ord++;
    }
}

/* The merge over bound keys; CN_EOF when either side has no row left to pair. */
static cn_status merge(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    for (;;) {
        if (state->replaying) {
            CN_TRY(replay(oper));
            state->replaying = 0;
            exec_cursor_next(&state->left);
        }
        uint32_t row = 0;
        CN_TRY(exec_cursor_get(&state->left, &row));
        if (!state->group) CN_TRY(group_form(oper));
        struct key_sink cmp = {{key_compare}, state, 0, 0};
        uint8_t cls = KEY_BOUND;
        CN_TRY(key_run(oper, state->left_keys, 0, state->n_keys, state->left.batch, row, &cmp.base, &cls));
        int sign = key_sign(&cmp);
        if (cls != KEY_BOUND || sign < 0) {
            exec_cursor_next(&state->left);
        } else if (sign > 0) {
            group_drop(oper);
        } else {
            state->left_loose = state->key_loose;
            CN_TRY(replay_start(oper));
        }
    }
}

/* Whether any right row has an unbound key; CN_EOF when known. */
static cn_status scan_right(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    while (!state->right_unbound) {
        uint32_t row = 0;
        uint8_t cls = KEY_BOUND;
        int sign = 0;
        CN_TRY(exec_cursor_get(&state->right, &row));
        CN_TRY(right_key(oper, row, true, &cls, &sign));
        state->right_unbound = cls == KEY_UNBOUND;
        exec_cursor_next(&state->right);
    }
    return CN_EOF;
}

/* Whether the loaded pair belongs to the nested loop (some key unbound) and its keys are compatible. */
static cn_status pair_compatible(exec_op *oper, bool *take)
{
    struct join_state *state = join_of(oper);
    const struct exec_batch *pair = slab_batch(state, SLAB_PAIR);
    bool right_unbound = false;
    *take = false;
    for (uint32_t i = 0; i < state->n_keys; i++) {
        struct key_sink store = {{key_store}, state, 0, 0};
        struct key_sink cmp = {{key_compare}, state, 0, 0};
        uint8_t left_cls = KEY_BOUND;
        uint8_t right_cls = KEY_BOUND;
        key_reset(state);
        CN_TRY(key_run(oper, state->left_keys, i, i + 1, pair, 0, &store.base, &left_cls));
        CN_TRY(key_seal(state));
        CN_TRY(key_run(oper, state->right_keys, i, i + 1, pair, 0, &cmp.base, &right_cls));
        right_unbound = right_unbound || right_cls == KEY_UNBOUND;
        if (left_cls == KEY_BOUND && right_cls == KEY_BOUND && key_sign(&cmp) != 0) return CN_OK;
    }
    *take = state->left_class == KEY_UNBOUND || right_unbound;
    return CN_OK;
}

/* Left rows with an unbound key against every right row, and bound left rows against right rows with one. */
static cn_status loop(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    for (;;) {
        uint32_t left_row = 0;
        CN_TRY(exec_cursor_get(&state->left, &left_row));
        if (!state->left_classed) {
            struct key_sink discard = {{key_discard}, state, 0, 0};
            CN_TRY(key_run(oper, state->left_keys, 0, state->n_keys, state->left.batch, left_row, &discard.base,
                           &state->left_class));
            state->left_loose = state->key_loose;
            state->left_classed = 1;
            state->inner = state->left_class == KEY_UNBOUND || state->right_unbound;
            if (state->inner) CN_TRY(exec_cursor_rewind(&state->right));
        }
        while (state->inner) {
            uint32_t right_row = 0;
            cn_status status = exec_cursor_get(&state->right, &right_row);
            if (status == CN_EOF) break;
            CN_TRY(status);
            bool take = false;
            CN_TRY(pair_load(oper, state->left.batch, left_row, state->right.batch, right_row));
            CN_TRY(pair_compatible(oper, &take));
            if (take) CN_TRY(pair_take(oper, state->left.ord, state->right.ord));
            exec_cursor_next(&state->right);
        }
        state->inner = 0;
        state->left_classed = 0;
        exec_cursor_next(&state->left);
    }
}

/* The last pass: left rows by their mark, and for FULL the unmatched right rows. */
static cn_status final_pass(exec_op *oper, bool right_side)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_cursor *cur = right_side ? &state->right : &state->left;
    for (;;) {
        uint32_t row = 0;
        CN_TRY(exec_cursor_get(cur, &row));
        bool matched = false;
        uint64_t count = 0;
        if (state->counts_open)
            CN_TRY(pc_array_get(&state->counts, cur->ord, &count));
        else
            CN_TRY(pc_bitmap_test(&state->matched, 2 * cur->ord + (right_side ? 1 : 0), &matched));
        bool keep = state->kind == PLAN_JOIN_SEMI    ? matched
                    : state->kind == PLAN_JOIN_MARK  ? true
                    : state->kind == PLAN_JOIN_COUNT ? true
                                                     : !matched;
        if (keep) {
            struct exec_batch *out = exec_out(oper);
            CN_TRY(exec_row_begin_or_emit(oper, out));
            CN_TRY(exec_copy_cells(ctx, cur->batch, row, out, right_side ? state->n_left : 0));
            bool padded = state->kind == PLAN_JOIN_LEFT || state->kind == PLAN_JOIN_FULL;
            if (padded && state->pad_unbound)
                exec_batch_pad_unbound(out, right_side ? 0 : state->n_left, right_side ? state->n_left : out->n_cols);
            if (state->kind == PLAN_JOIN_MARK)
                CN_TRY(exec_batch_cell_set(ctx, out, state->mark_col,
                                           &(val_ref){.tag = matched ? FMT_TAG_TRUE : FMT_TAG_FALSE}));
            if (state->kind == PLAN_JOIN_COUNT)
                CN_TRY(exec_batch_cell_set(ctx, out, state->mark_col,
                                           &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)count}));
            CN_TRY(exec_row_end_or_emit(oper, out));
        }
        exec_cursor_next(cur);
    }
}

static cn_status spool_start(exec_op *oper, uint32_t idx)
{
    struct join_state *state = join_of(oper);
    CN_TRY(exec_spool_open(&state->spools[idx], exec_op_ctx(oper), TMP_REWINDABLE));
    state->spool_open[idx] = 1;
    return CN_OK;
}

/* Moves on to phase, set up for its first call. */
static cn_status phase_enter(exec_op *oper, uint8_t phase)
{
    struct join_state *state = join_of(oper);
    if (phase == PH_FINAL_LEFT && state->kind == PLAN_JOIN_INNER) phase = PH_DONE;
    if (phase == PH_FINAL_RIGHT && state->kind != PLAN_JOIN_FULL) phase = PH_DONE;
    state->phase = phase;
    if (state->group) group_drop(oper);
    switch (phase) {
    case PH_SCAN_RIGHT:
    case PH_FINAL_RIGHT: return exec_cursor_rewind(&state->right);
    case PH_LOOP:
    case PH_FINAL_LEFT: return exec_cursor_rewind(&state->left);
    default: return CN_OK;
    }
}

static cn_status join_finish(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    struct exec_spool *arg = exec_op_arg(oper);
    state->calling = 0;
    for (;;) {
        cn_status status = CN_EOF;
        uint8_t next = PH_DONE;
        switch (state->phase) {
        case PH_LEFT:
            CN_TRY(spool_start(oper, SPOOL_LEFT));
            state->phase = PH_RIGHT;
            state->calling = SPOOL_LEFT + 1;
            return exec_subplan_call(oper, 0, arg, &state->spools[SPOOL_LEFT]);
        case PH_RIGHT:
            CN_TRY(spool_start(oper, SPOOL_RIGHT));
            if (arg != nullptr) CN_TRY(exec_spool_rewind(arg));
            state->phase = PH_MERGE;
            state->calling = SPOOL_RIGHT + 1;
            return exec_subplan_call(oper, 1, arg, &state->spools[SPOOL_RIGHT]);
        case PH_MERGE:
            status = merge(oper);
            next = state->rule == PLAN_UNBOUND_COMPATIBLE ? PH_SCAN_RIGHT : PH_FINAL_LEFT;
            break;
        case PH_SCAN_RIGHT:
            status = scan_right(oper);
            next = PH_LOOP;
            break;
        case PH_LOOP:
            status = loop(oper);
            next = PH_FINAL_LEFT;
            break;
        case PH_FINAL_LEFT:
            status = final_pass(oper, false);
            next = PH_FINAL_RIGHT;
            break;
        case PH_FINAL_RIGHT: status = final_pass(oper, true); break;
        default: return CN_EOF;
        }
        if (status != CN_EOF) return status;
        CN_TRY(phase_enter(oper, next));
    }
}

/* The batch slabs, the group and pair layouts laid out with the replay slab as scratch, and the cursors on them. */
static cn_status slabs_take(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct plan_node node;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    for (uint32_t i = 0; i < N_SLABS; i++) CN_TRY(exec_op_slab(oper, &state->slabs[i]));
    struct exec_col_def(*defs)[EXEC_COLS_MAX] = state->slabs[SLAB_REPLAY].ptr;
    uint32_t n_side[2] = {0};
    for (uint32_t side = 0; side < 2; side++) {
        plan_ref child = 0;
        CN_TRY(plan_list_get(ctx->arena, node.children, side, &child));
        CN_TRY(exec_out_defs(ctx, child, defs[side], &n_side[side]));
    }
    uint32_t n_pair = n_side[0] + n_side[1];
    if (n_pair > EXEC_SCHEMA_COLS_MAX)
        return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "more than 65,535 columns in one row");
    state->n_left = n_side[0];
    CN_TRY(exec_batch_init(slab_batch(state, SLAB_GROUP), defs[1], n_side[1], 0, 0));
    /* The pair's physical columns: the left ones, then the right ones up to the direct count of the pair. */
    uint32_t direct = n_pair > EXEC_COLS_MAX ? EXEC_COLS_MAX - 1 : n_pair;
    if (n_side[0] < direct) memcpy(defs[0] + n_side[0], defs[1], (direct - n_side[0]) * sizeof defs[1][0]);
    CN_TRY(exec_batch_init(slab_batch(state, SLAB_PAIR), defs[0], n_pair, 0, 0));
    state->left.batch = slab_batch(state, SLAB_LEFT);
    state->right.batch = slab_batch(state, SLAB_RIGHT);
    state->replay.batch = slab_batch(state, SLAB_REPLAY);
    return CN_OK;
}

static cn_status join_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_join params;
    struct plan_sem sem;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    if (node.join_kind < PLAN_JOIN_INNER || node.join_kind > PLAN_JOIN_CROSS) return CN_ERR_INTERNAL;
    struct join_priv *priv = (struct join_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct join_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->kind = node.join_kind == PLAN_JOIN_CROSS ? PLAN_JOIN_INNER : node.join_kind;
    state->rule = params.missing_rule;
    state->mode = sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER;
    state->pad_unbound = sem.missing == PLAN_MISSING_UNBOUND;
    state->mark_col = params.mark_col;
    state->run = &ctx->run;
    state->left.spool = &state->spools[SPOOL_LEFT];
    state->right.spool = &state->spools[SPOOL_RIGHT];
    state->replay.spool = &state->spools[SPOOL_GROUP];
    CN_TRY(slabs_take(oper));
    uint32_t n_right = 0;
    CN_TRY(exec_exprs_open(ctx, params.left_keys, &state->left_keys, &state->n_keys));
    CN_TRY(exec_exprs_open(ctx, params.right_keys, &state->right_keys, &n_right));
    if (n_right != state->n_keys) return CN_ERR_INTERNAL;
    if (params.predicate != 0) {
        CN_TRY(exec_expr_open(&state->predicate, ctx, params.predicate));
        state->has_predicate = 1;
    }
    if (state->kind == PLAN_JOIN_COUNT) {
        CN_TRY(pc_array_open(&state->counts, &ctx->run, sizeof(uint64_t), 0));
        state->counts_open = 1;
    } else if (state->kind != PLAN_JOIN_INNER) {
        CN_TRY(pc_array_open(&state->matched, &ctx->run, sizeof(uint64_t), 0));
        state->matched_open = 1;
    }
    return CN_OK;
}

/* Parked, the join keeps its state slab, which holds the spools a running sub-plan may be writing, and gives back
 * every batch: rows of the group move to its spool and each cursor reads its spool again up to its row. */
static cn_status join_park(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    if (state == nullptr || state->parked) return CN_OK;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    if (state->replaying) {
        state->replay.ord = state->replay_ord - state->group_ord;
        state->replay_from_spool = 1;
        state->replay.stale = 1;
    }
    for (uint32_t i = 0; i < N_SPOOLS; i++)
        if (state->spool_open[i] && state->calling != i + 1) exec_spool_park(&state->spools[i]);
    if (slab_batch(state, SLAB_GROUP)->rows > 0) {
        CN_TRY(group_spill(oper));
        CN_TRY(exec_spool_seal(&state->spools[SPOOL_GROUP]));
    }
    state->left.stale = state->left.stale || state->left.loaded;
    state->right.stale = state->right.stale || state->right.loaded;
    state->replay.stale = state->replay.stale || state->replay.loaded;
    if (state->matched_open) CN_TRY(pc_array_park(&state->matched));
    if (state->counts_open) CN_TRY(pc_array_park(&state->counts));
    exec_batch_unref(ctx->lobs, slab_batch(state, SLAB_PAIR));
    for (uint32_t i = 0; i < N_SLABS; i++) {
        exec_op_slab_put(oper, state->slabs[i]);
        state->slabs[i] = (mem_slab){0};
    }
    state->parked = 1;
    return CN_OK;
}

static cn_status join_unpark(exec_op *oper)
{
    struct join_state *state = join_of(oper);
    if (!state->parked) return CN_OK;
    CN_TRY(slabs_take(oper));
    if (state->matched_open) CN_TRY(pc_array_unpark(&state->matched, 1));
    if (state->counts_open) CN_TRY(pc_array_unpark(&state->counts, 1));
    state->parked = 0;
    return CN_OK;
}

static void join_close(exec_op *oper)
{
    struct join_priv *priv = (struct join_priv *)(void *)oper->priv;
    struct join_state *state = priv->state.ptr;
    if (state == nullptr) return;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (uint32_t i = 0; i < N_SPOOLS; i++)
        if (state->spool_open[i]) exec_spool_close(&state->spools[i]);
    if (state->matched_open) pc_array_close(&state->matched);
    if (state->counts_open) pc_array_close(&state->counts);
    if (state->has_predicate) exec_expr_close(&state->predicate);
    key_reset(state);
    for (uint32_t i = 0; i < N_SLABS; i++) {
        if (state->slabs[i].ptr == nullptr) continue;
        if (i == SLAB_GROUP || i == SLAB_PAIR) exec_batch_unref(ctx->lobs, slab_batch(state, i));
        exec_op_slab_put(oper, state->slabs[i]);
    }
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

static cn_status join_push(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

const exec_vtab exec_join_vtab = {join_open,   join_push,      join_finish, join_park,
                                  join_unpark, exec_no_shrink, join_close};
