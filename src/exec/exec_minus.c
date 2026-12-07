#include "exec_internal.h"
#include "sort.h"

/* Minus (SPARQL MINUS). The right side is spooled, then split: a right row whose shared variables are all bound goes
 * into one sorter as a record of its key with the side tag SIDE_RIGHT; a right row with an unbound shared variable goes
 * to a small spool. The left side is spooled too. A left row with all shared variables bound is tested against the
 * small spool, and a survivor goes into the same sorter as a record of its key with SIDE_LEFT and its whole row. The
 * tag sorts a right record before the left ones of its key, so one pass over the sorted records removes every left row
 * whose key a right row holds. Left rows with an unbound shared variable are tested in input order against the whole
 * right spool. Output: the surviving left rows with all shared variables bound, in key order (duplicates in input
 * order), then the surviving left rows with an unbound shared variable, in input order. With no shared variable the
 * right side is never read and the left rows come out in input order. */

enum : uint8_t {
    PH_LEFT,
    PH_RIGHT,
    PH_SPLIT_RIGHT_START,
    PH_SPLIT_RIGHT,
    PH_SPLIT_LEFT_START,
    PH_SPLIT_LEFT,
    PH_FINISH,
    PH_BOUND,
    PH_UNBOUND_START,
    PH_UNBOUND,
    PH_DONE,
};
enum : uint32_t { SPOOL_LEFT, SPOOL_RIGHT, SPOOL_SMALL, N_SPOOLS };
/* The batch slabs are shared by phases that never run together: LEFT is the left cursor and the small spool's writer
 * (split right), RIGHT is the right cursor and the small spool's cursor (split left). RECORD holds the sorter record
 * being built: the worker's decode scratch is the store's, and a cell read of a term goes through the store. */
enum : uint32_t { SLAB_LEFT, SLAB_RIGHT, SLAB_RECORD, N_SLABS };
enum : uint8_t { SIDE_RIGHT, SIDE_LEFT };
enum : uint32_t { KEY_ROOM = EXEC_KEY_WINDOW + 8, PAYLOAD_ROOM = MEM_SLAB_BYTES - KEY_ROOM };

struct minus_state {
    struct exec_spool spools[N_SPOOLS];
    struct exec_cursor left, right, small;
    struct sorter sorted;
    mem_slab slabs[N_SLABS];
    struct exec_col_def right_defs[EXEC_COLS_MAX];
    uint8_t group[EXEC_KEY_WINDOW]; /* the last right key in the sorted records */
    plan_ref keys, right_map;
    uint64_t n_keys, seq;
    uint32_t n_right_defs, group_len;
    uint8_t phase, spool_open[N_SPOOLS], calling, parked, sorted_open, sorted_parked, group_has, small_any;
};
static_assert(sizeof(struct minus_state) <= MEM_SLAB_BYTES);

struct minus_priv {
    mem_slab state;
};

struct key_sink {
    struct val_sink base;
    uint8_t *buf;
    uint32_t len;
};

static struct minus_state *minus_of(exec_op *oper)
{
    return ((struct minus_priv *)(void *)oper->priv)->state.ptr;
}

static struct exec_batch *slab_batch(struct minus_state *state, uint32_t idx)
{
    return state->slabs[idx].ptr;
}

/* SPARQL has no null term: an unset cell that has no bound bit, as an aggregate fanout's fixed row or a wide row's
 * overflow column leaves it, reads as null. */
static bool is_unbound(const val_ref *value)
{
    return value->tag == FMT_TAG_UNBOUND || value->tag == FMT_TAG_NULL;
}

static cn_status slabs_take(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    for (uint32_t i = 0; i < N_SLABS; i++) CN_TRY(exec_op_slab(oper, &state->slabs[i]));
    state->left.batch = slab_batch(state, SLAB_LEFT);
    state->right.batch = slab_batch(state, SLAB_RIGHT);
    state->small.batch = slab_batch(state, SLAB_RIGHT);
    return exec_batch_init(slab_batch(state, SLAB_LEFT), state->right_defs, state->n_right_defs, 0, 0);
}

static cn_status spool_start(exec_op *oper, uint32_t idx)
{
    struct minus_state *state = minus_of(oper);
    CN_TRY(exec_spool_open(&state->spools[idx], exec_op_ctx(oper), TMP_REWINDABLE));
    state->spool_open[idx] = 1;
    return CN_OK;
}

static cn_status key_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct key_sink *keys = (struct key_sink *)sink;
    if (n > EXEC_KEY_WINDOW - keys->len) return CN_ERR_UNSUPPORTED;
    memcpy(keys->buf + keys->len, bytes, n);
    keys->len += n;
    return CN_OK;
}

/* The shared variable's column of the left (side SIDE_LEFT) or the right child for key k. */
static cn_status key_col(exec_op *oper, uint8_t side, uint64_t k, plan_ref *col)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(plan_list_get(ctx->arena, state->keys, k, col));
    if (side == SIDE_LEFT) return CN_OK;
    plan_ref left_col = *col;
    return plan_list_get(ctx->arena, state->right_map, left_col, col);
}

/* The keys of row, concatenated in SPARQL term order into buf (EXEC_KEY_WINDOW bytes); bound false when a shared
 * variable is unbound in it. */
static cn_status keys_encode(exec_op *oper, uint8_t side, const struct exec_batch *batch, uint32_t row, uint8_t *buf,
                             uint32_t *len, bool *bound)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct key_sink sink = {{key_write}, buf, 0};
    *bound = true;
    for (uint64_t k = 0; k < state->n_keys; k++) {
        plan_ref col = 0;
        CN_TRY(key_col(oper, side, k, &col));
        if (col >= batch->n_cols)
            return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "minus key past its child's columns");
        uint8_t vbuf[FMT_INLINE_VALUE_MAX];
        val_ref value = {.tag = FMT_TAG_UNBOUND};
        CN_TRY(exec_cell_read(ctx, batch, (uint32_t)col, row, vbuf, &value));
        if (is_unbound(&value)) {
            *bound = false;
            return CN_OK;
        }
        cn_status status = val_key(&value, VAL_CMP_SPARQL_TERM, ctx->run.pool, &sink.base);
        if (status == CN_ERR_UNSUPPORTED)
            return base_error_set(ctx->run.error, CN_ERR_UNSUPPORTED, 0, "minus key longer than 32,000 bytes");
        CN_TRY(status);
    }
    *len = sink.len;
    return CN_OK;
}

/* Whether the two rows are compatible and share a bound variable: each key both rows bind holds the same term, and at
 * least one key is bound on both sides. */
static cn_status matches(exec_op *oper, const struct exec_batch *left, uint32_t left_row,
                         const struct exec_batch *right, uint32_t right_row, bool *match)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t left_buf[FMT_INLINE_VALUE_MAX], right_buf[FMT_INLINE_VALUE_MAX];
    bool shared = false;
    *match = false;
    for (uint64_t k = 0; k < state->n_keys; k++) {
        plan_ref lcol = 0, rcol = 0;
        CN_TRY(plan_list_get(ctx->arena, state->keys, k, &lcol));
        CN_TRY(plan_list_get(ctx->arena, state->right_map, lcol, &rcol));
        if (lcol >= left->n_cols || rcol >= right->n_cols)
            return base_error_set(ctx->run.error, CN_ERR_INTERNAL, 0, "minus key past its child's columns");
        val_ref lv = {.tag = FMT_TAG_UNBOUND}, rv = {.tag = FMT_TAG_UNBOUND};
        CN_TRY(exec_cell_read(ctx, left, (uint32_t)lcol, left_row, left_buf, &lv));
        CN_TRY(exec_cell_read(ctx, right, (uint32_t)rcol, right_row, right_buf, &rv));
        if (is_unbound(&lv) || is_unbound(&rv)) continue;
        shared = true;
        int8_t same = 0;
        CN_TRY(val_equal(&lv, &rv, VAL_CMP_SPARQL_TERM, ctx->vals, &same));
        if (same != 1) return CN_OK;
    }
    *match = shared;
    return CN_OK;
}

/* Whether some row of the small spool (right rows with an unbound shared variable) removes the left row. */
static cn_status small_removes(exec_op *oper, const struct exec_batch *left, uint32_t left_row, bool *removed)
{
    struct minus_state *state = minus_of(oper);
    *removed = false;
    if (!state->small_any) return CN_OK;
    CN_TRY(exec_cursor_rewind(&state->small));
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->small, &row);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        bool match = false;
        CN_TRY(matches(oper, left, left_row, state->small.batch, row, &match));
        if (match) {
            *removed = true;
            return CN_OK;
        }
        exec_cursor_next(&state->small);
    }
}

/* Whether some right row of the whole right spool removes the left row (the nested rule for a left row with an unbound
 * shared variable); a row with no shared variable reads nothing. */
static cn_status is_removed(exec_op *oper, uint32_t left_row, bool *removed)
{
    struct minus_state *state = minus_of(oper);
    *removed = false;
    if (state->n_keys == 0) return CN_OK;
    CN_TRY(exec_cursor_rewind(&state->right));
    for (;;) {
        uint32_t right_row = 0;
        cn_status status = exec_cursor_get(&state->right, &right_row);
        if (status == CN_EOF) return CN_OK;
        CN_TRY(status);
        bool match = false;
        CN_TRY(matches(oper, state->left.batch, left_row, state->right.batch, right_row, &match));
        if (match) {
            *removed = true;
            return CN_OK;
        }
        exec_cursor_next(&state->right);
    }
}

/* Writes the small spool's pending rows and empties the writer batch (the left slab, in the split right phase). */
static cn_status small_flush(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    struct exec_batch *writer = slab_batch(state, SLAB_LEFT);
    if (writer->rows == 0) return CN_OK;
    CN_TRY(exec_spool_write(&state->spools[SPOOL_SMALL], writer));
    exec_batch_clear(writer);
    return CN_OK;
}

/* Appends row of batch to the small spool through the writer batch. */
static cn_status small_row_add(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *writer = slab_batch(state, SLAB_LEFT);
    state->small_any = 1;
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        cn_status status = exec_batch_row_begin(writer);
        if (status == CN_OK) status = exec_copy_cells(ctx, batch, row, writer, 0);
        if (status == CN_OK) status = exec_batch_row_end(ctx, writer);
        if (status != CN_PENDING) return status;
        CN_TRY(small_flush(oper));
    }
    return CN_ERR_INTERNAL;
}

static cn_status sorted_add(exec_op *oper, const uint8_t *key, uint32_t key_len, const uint8_t *payload,
                            uint32_t payload_len)
{
    struct minus_state *state = minus_of(oper);
    bool stored = false;
    for (;;) {
        CN_TRY(sort_add(&state->sorted, key, key_len, state->seq, payload, payload_len, &stored));
        if (stored) break;
        for (bool done = false; !done;) CN_TRY(sort_spill_step(&state->sorted, &done));
    }
    state->seq++;
    return CN_OK;
}

static uint8_t *record_room(exec_op *oper)
{
    return minus_of(oper)->slabs[SLAB_RECORD].ptr;
}

/* Right rows: the bound ones into the sorter, the others into the small spool. */
static cn_status split_right(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    uint8_t *scratch = record_room(oper);
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->right, &row);
        if (status == CN_EOF) break;
        CN_TRY(status);
        bool bound = false;
        uint32_t key_len = 0;
        CN_TRY(keys_encode(oper, SIDE_RIGHT, state->right.batch, row, scratch, &key_len, &bound));
        if (bound) {
            scratch[key_len] = SIDE_RIGHT;
            CN_TRY(sorted_add(oper, scratch, key_len + 1, scratch, 0));
        } else {
            CN_TRY(small_row_add(oper, state->right.batch, row));
        }
        exec_cursor_next(&state->right);
    }
    CN_TRY(small_flush(oper));
    return exec_spool_seal(&state->spools[SPOOL_SMALL]);
}

/* Left rows with all shared variables bound that no small row removes go into the sorter with their whole row. */
static cn_status split_left(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    uint8_t *scratch = record_room(oper);
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->left, &row);
        if (status == CN_EOF) return CN_EOF;
        CN_TRY(status);
        bool bound = false;
        uint32_t key_len = 0;
        CN_TRY(keys_encode(oper, SIDE_LEFT, state->left.batch, row, scratch, &key_len, &bound));
        if (bound) {
            bool removed = false;
            CN_TRY(small_removes(oper, state->left.batch, row, &removed));
            if (!removed) {
                uint32_t payload_len = 0;
                scratch[key_len] = SIDE_LEFT;
                CN_TRY(exec_row_encode(state->left.batch, row, scratch + KEY_ROOM, PAYLOAD_ROOM, &payload_len));
                CN_TRY(sorted_add(oper, scratch, key_len + 1, scratch + KEY_ROOM, payload_len));
            }
        }
        exec_cursor_next(&state->left);
    }
}

/* The sorted records in order: a right record sets the group key, a left record is removed when the group key is its
 * key. Survivors are decoded into the output as they come. CN_EOF after the last record. */
static cn_status bound_rows(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    for (;;) {
        struct exec_batch *out = exec_out(oper);
        if (!exec_batch_room(out)) return exec_emit(oper);
        cn_slice record = {0};
        cn_slice payload = {0};
        cn_status status = sort_next(&state->sorted, &record, &payload);
        if (status == CN_EOF) return CN_EOF;
        CN_TRY(status);
        uint32_t key_len = (uint32_t)record.len - 1;
        if (record.ptr[key_len] == SIDE_RIGHT) {
            memcpy(state->group, record.ptr, key_len);
            state->group_len = key_len;
            state->group_has = 1;
            continue;
        }
        bool removed =
            state->group_has && state->group_len == key_len && memcmp(state->group, record.ptr, key_len) == 0;
        if (!removed) CN_TRY(exec_row_decode_append(ctx, out, payload));
    }
}

/* The left rows with an unbound shared variable, in input order: each is tested against the whole right spool. */
static cn_status unbound_rows(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t *scratch = record_room(oper);
    for (;;) {
        uint32_t row = 0;
        cn_status status = exec_cursor_get(&state->left, &row);
        if (status == CN_EOF) return CN_EOF;
        CN_TRY(status);
        bool bound = false;
        uint32_t key_len = 0;
        CN_TRY(keys_encode(oper, SIDE_LEFT, state->left.batch, row, scratch, &key_len, &bound));
        if (state->n_keys == 0 || !bound) {
            bool removed = false;
            CN_TRY(is_removed(oper, row, &removed));
            if (!removed) {
                struct exec_batch *out = exec_out(oper);
                CN_TRY(exec_row_begin_or_emit(oper, out));
                CN_TRY(exec_copy_cells(ctx, state->left.batch, row, out, 0));
                CN_TRY(exec_row_end_or_emit(oper, out));
            }
        }
        exec_cursor_next(&state->left);
    }
}

static cn_status minus_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_set_op params;
    uint64_t n_sides = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_list_count(ctx->arena, params.columns, &n_sides));
    if (node.child_count != 2 || n_sides != 2) return CN_ERR_INTERNAL;
    struct minus_priv *priv = (struct minus_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct minus_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->left.spool = &state->spools[SPOOL_LEFT];
    state->right.spool = &state->spools[SPOOL_RIGHT];
    state->small.spool = &state->spools[SPOOL_SMALL];
    state->keys = params.keys;
    CN_TRY(plan_list_count(ctx->arena, params.keys, &state->n_keys));
    CN_TRY(plan_list_get(ctx->arena, params.columns, 1, &state->right_map));
    plan_ref right_child = 0;
    CN_TRY(plan_list_get(ctx->arena, node.children, 1, &right_child));
    CN_TRY(exec_out_defs(ctx, right_child, state->right_defs, &state->n_right_defs));
    return slabs_take(oper);
}

static cn_status minus_finish(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_spool *arg = exec_op_arg(oper);
    state->calling = 0;
    for (;;) {
        switch (state->phase) {
        case PH_LEFT:
            CN_TRY(spool_start(oper, SPOOL_LEFT));
            state->phase = PH_RIGHT;
            state->calling = SPOOL_LEFT + 1;
            return exec_subplan_call(oper, 0, arg, &state->spools[SPOOL_LEFT]);
        case PH_RIGHT:
            if (state->n_keys == 0) {
                state->phase = PH_UNBOUND_START;
                break;
            }
            CN_TRY(spool_start(oper, SPOOL_RIGHT));
            if (arg != nullptr) CN_TRY(exec_spool_rewind(arg));
            state->phase = PH_SPLIT_RIGHT_START;
            state->calling = SPOOL_RIGHT + 1;
            return exec_subplan_call(oper, 1, arg, &state->spools[SPOOL_RIGHT]);
        case PH_SPLIT_RIGHT_START: {
            CN_TRY(spool_start(oper, SPOOL_SMALL));
            struct sort_spec spec = {
                .slabs = SORT_SLABS_LONG_MIN, .prefix_len = SORT_PREFIX_MAX, .long_keys = true, .limit = UINT64_MAX};
            CN_TRY(sort_open(&state->sorted, &ctx->run, &spec));
            state->sorted_open = 1;
            CN_TRY(exec_cursor_rewind(&state->right));
            state->phase = PH_SPLIT_RIGHT;
            break;
        }
        case PH_SPLIT_RIGHT: {
            cn_status status = split_right(oper);
            if (status != CN_OK) return status;
            state->phase = PH_SPLIT_LEFT_START;
            break;
        }
        case PH_SPLIT_LEFT_START:
            CN_TRY(exec_cursor_rewind(&state->left));
            state->phase = PH_SPLIT_LEFT;
            break;
        case PH_SPLIT_LEFT: {
            cn_status status = split_left(oper);
            if (status != CN_EOF) return status;
            state->phase = PH_FINISH;
            break;
        }
        case PH_FINISH: {
            bool ready = false;
            CN_TRY(sort_finish_step(&state->sorted, &ready));
            if (!ready) return CN_OK;
            state->phase = PH_BOUND;
            break;
        }
        case PH_BOUND: {
            cn_status status = bound_rows(oper);
            if (status != CN_EOF) return status;
            state->phase = PH_UNBOUND_START;
            break;
        }
        case PH_UNBOUND_START:
            CN_TRY(exec_cursor_rewind(&state->left));
            state->phase = PH_UNBOUND;
            break;
        case PH_UNBOUND: {
            cn_status status = unbound_rows(oper);
            if (status != CN_EOF) return status;
            state->phase = PH_DONE;
            break;
        }
        default: return CN_EOF;
        }
    }
}

/* Parked, Minus keeps its state slab. A spool a running sub-plan is writing is left alone, and each cursor reads its
 * spool again up to its row. The sorter parks once it has finished, when every record is in it. */
static cn_status minus_park(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    if (state == nullptr || state->parked) return CN_OK;
    if (state->phase == PH_SPLIT_RIGHT) CN_TRY(small_flush(oper));
    for (uint32_t i = 0; i < N_SPOOLS; i++)
        if (state->spool_open[i] && state->calling != i + 1) exec_spool_park(&state->spools[i]);
    state->left.stale = state->left.stale || state->left.loaded;
    state->right.stale = state->right.stale || state->right.loaded;
    state->small.stale = state->small.stale || state->small.loaded;
    if (state->sorted_open && state->phase >= PH_BOUND && !state->sorted_parked) {
        CN_TRY(sort_park(&state->sorted));
        state->sorted_parked = 1;
    }
    for (uint32_t i = 0; i < N_SLABS; i++) {
        if (state->slabs[i].ptr != nullptr) exec_op_slab_put(oper, state->slabs[i]);
        state->slabs[i] = (mem_slab){0};
    }
    state->left.batch = nullptr;
    state->right.batch = nullptr;
    state->small.batch = nullptr;
    state->parked = 1;
    return CN_OK;
}

static cn_status minus_unpark(exec_op *oper)
{
    struct minus_state *state = minus_of(oper);
    if (!state->parked) return CN_OK;
    CN_TRY(slabs_take(oper));
    if (state->sorted_parked) CN_TRY(sort_unpark(&state->sorted, SORT_SLABS_LONG_MIN));
    state->sorted_parked = 0;
    state->parked = 0;
    return CN_OK;
}

static void minus_close(exec_op *oper)
{
    struct minus_priv *priv = (struct minus_priv *)(void *)oper->priv;
    struct minus_state *state = priv->state.ptr;
    if (state == nullptr) return;
    for (uint32_t i = 0; i < N_SPOOLS; i++)
        if (state->spool_open[i]) exec_spool_close(&state->spools[i]);
    sort_close(&state->sorted);
    for (uint32_t i = 0; i < N_SLABS; i++)
        if (state->slabs[i].ptr != nullptr) exec_op_slab_put(oper, state->slabs[i]);
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

static cn_status minus_push(exec_op *, struct exec_batch *)
{
    return CN_ERR_INTERNAL;
}

const exec_vtab exec_minus_vtab = {minus_open,   minus_push,     minus_finish, minus_park,
                                   minus_unpark, exec_no_shrink, minus_close};
