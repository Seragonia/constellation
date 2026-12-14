#include "exec_internal.h"
#include "pc.h"

/* HashJoin: an inner, left, semi or anti Join on keys that are never unbound. The left input is the operator's own
 * input and streams through; the right input runs once as a sub-plan into a spool, and its rows become the records of
 * a multi table (exec_hg): the row's key, then its cells. A left row is paired with every record of its key's hash
 * whose key is equal; the pair is made in the open output row (in the pair batch for semi and anti, whose output is the
 * left row alone), where the key values are compared when the bytes do not decide and the predicate is tested. A left
 * row without a kept pair is given padded (left) or alone (anti) once its last pair is tried. When the table does not
 * fit the grant its records go to partitions, every left row follows as a probe record, and after the input the table
 * gives each left row back beside the right rows of its hash; a hash handled in passes carries the row's match into
 * the next pass. The output is the bag of the sort-based Join's, in no stated order. Parked, the operator keeps what it
 * holds; the cut after its stage reads the stage's whole output (EXEC_OP_HOLDS), so a stage switch never parks it in
 * mid-output. */

enum : uint32_t {
    HJ_KEYS_CACHED = 16,
    HJ_CHUNK = 4096,
    HJ_LONG = 1u << 8,     /* a record's flag: its key is longer than the bytes kept */
    HJ_NOFIX = 1u << 9,    /* a record's flag: its fixed values do not stand for its row's cells */
    HJ_MATCHED = 1u << 10, /* a probe record's flag: an earlier pass kept a pair of its row */
    HJ_ORDERED = 1u << 11, /* run head: one key, with a monotone test for any fixed probe */
    HJ_FIX_VALUES = 2 * EXEC_VEC_TERMS,
    HJ_DENSE_BYTES = 2816, /* of dense entries read at once */
    HJ_LEADERS = 8,        /* distinct keys of one hash that get a group; more are tested as records */
};

/* Count mode over a table in memory: per slot, what a pair's test needs without its record. The array holds the first
 * 24 bytes and the values the predicate reads. */
struct hj_dense {
    uint64_t valid; /* the fixed values' validity bits */
    uint64_t group; /* the first slot of the hash's run with this record's key; UINT64_MAX: the record is tested */
    uint64_t run;   /* in the first slot of a run: its slots */
    int64_t values[HJ_FIX_VALUES];
};
enum : uint8_t { HJ_CALL, HJ_BUILD, HJ_PROBE, HJ_PARTS, HJ_DONE };
enum : uint8_t { HJ_BOUND, HJ_NEVER };

struct hjoin_state {
    struct exec_spool build;
    struct exec_hg *hg;
    struct exec_expr predicate;
    struct exec_vec vec;      /* the predicate as vector tests, when it has that shape */
    struct exec_vec_row vrow; /* and laid out for the left row in hand, under left_fix */
    struct exec_expr left_prog[HJ_KEYS_CACHED];
    struct exec_expr right_prog[HJ_KEYS_CACHED];
    uint32_t right_col[HJ_KEYS_CACHED]; /* a right key that is one column: its column in the right input */
    plan_ref left_keys, right_keys;
    mem_slab side; /* the right rows read from the spool; then a left row's encoding, or the row of a probe record */
    mem_slab pair; /* while building with a key that is not a column: one right row behind the left columns */
    struct exec_hg_rec *probe;
    uint64_t at;
    uint64_t hash;
    uint64_t key_total;
    uint32_t key_len;
    struct pc_array dense; /* struct hj_dense per slot, once built */
    uint64_t run_end;      /* the slot after the row's run */
    uint32_t dense_bytes;
    bool dense_on;
    uint64_t total; /* count mode: the pairs not yet given as a row */
    uint32_t
        fix_bytes; /* at the start of a build record's body: the validity bits, then the predicate's right values */
    uint32_t count_col;
    uint32_t n_keys, n_left, n_right, n_out, pos;
    uint8_t phase, rule, mode, kind;
    bool has_predicate, cached, plain, spilled, build_open, in_row, loose, count, left_fix;
    bool matched;    /* the row in hand kept a pair */
    bool tried;      /* its pairs are all tried: what is left is its unmatched row */
    bool last;       /* the probe record in hand is given by no later pass */
    bool pad_unbound; /* PLAN_MISSING_UNBOUND: a left row's padded right side reads as unbound */
    alignas(16) uint8_t key[EXEC_KEY_WINDOW];
    uint8_t chunk[2][HJ_CHUNK];
};
static_assert(sizeof(struct hjoin_state) <= MEM_SLAB_BYTES);
static_assert(EXEC_HG_MIN_SLABS + 2 == 9); /* the table's slabs, the state and the side: the operator's decl */
static_assert(EXEC_KEY_WINDOW + EXEC_HG_REC_BYTES + 64 <= EXEC_HG_RECORD_MAX);

struct hjoin_priv {
    mem_slab state;
};

static struct hjoin_state *hjoin_of(exec_op *oper)
{
    return ((struct hjoin_priv *)(void *)oper->priv)->state.ptr;
}

/* A key's bytes from `from` on, at most cap of them, and the key's whole length. */
struct hj_sink {
    struct val_sink base;
    uint8_t *buf;
    uint64_t from;
    uint64_t pos;
    uint32_t cap;
    uint32_t got;
};

static cn_status hj_sink_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n)
{
    struct hj_sink *self = (struct hj_sink *)sink;
    const uint64_t end = self->pos + n;
    uint64_t low = self->pos > self->from ? self->pos : self->from;
    uint64_t high = end < self->from + self->cap ? end : self->from + self->cap;
    if (low < high) {
        memcpy(self->buf + (low - self->from), bytes + (low - self->pos), (size_t)(high - low));
        self->got = (uint32_t)(high - self->from);
    }
    self->pos = end;
    return CN_OK;
}

/* Key i of a side over a row: a right key over the right input's own row reads its column. */
static cn_status hj_key_value(exec_op *oper, bool right, bool own, uint32_t i, const struct exec_batch *batch,
                              uint32_t row, val_ref *value)
{
    struct hjoin_state *state = hjoin_of(oper);
    if (own) {
        exec_cell_get(batch, state->right_col[i], row, value);
        return CN_OK;
    }
    if (!state->cached)
        return exec_exprs_eval(exec_op_ctx(oper), right ? state->right_keys : state->left_keys, i, batch, row, value);
    struct exec_expr program = right ? state->right_prog[i] : state->left_prog[i];
    return exec_expr_eval(&program, batch, row, value);
}

/* The keys of a side over a row into sink, as the Join's key_run: a null or unbound key never matches, and a NaN, a
 * list or a map makes the key loose (equal bytes may hold unequal values). */
static cn_status hj_keys(exec_op *oper, bool right, bool own, const struct exec_batch *batch, uint32_t row,
                         struct hj_sink *sink, uint8_t *cls, bool *loose)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    *cls = HJ_BOUND;
    *loose = false;
    for (uint32_t i = 0; i < state->n_keys; i++) {
        val_ref value;
        CN_TRY(hj_key_value(oper, right, own, i, batch, row, &value));
        const bool nan = value.tag == FMT_TAG_FLOAT && value.u.f != value.u.f;
        if (value.tag == FMT_TAG_LIST || value.tag == FMT_TAG_MAP || nan) *loose = true;
        if (value.tag == FMT_TAG_UNBOUND || (value.tag == FMT_TAG_NULL && state->rule != PLAN_SQL_NOT_DISTINCT)) {
            *cls = HJ_NEVER;
            return CN_OK;
        }
        cn_status status = val_key(&value, state->mode, ctx->run.pool, &sink->base);
        if (status == CN_ERR_UNSUPPORTED)
            return base_error_set(ctx->run.error, status, 0, "join key over a large value");
        CN_TRY(status);
    }
    return CN_OK;
}

/* The row's key in the state: its first window, its whole length, and the hash of the window. */
static cn_status hj_row_key(exec_op *oper, bool right, bool own, const struct exec_batch *batch, uint32_t row,
                            uint8_t *cls)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct hj_sink sink = {.base = {hj_sink_write}, .buf = state->key, .cap = EXEC_KEY_WINDOW};
    CN_TRY(hj_keys(oper, right, own, batch, row, &sink, cls, &state->loose));
    state->key_len = sink.got;
    state->key_total = sink.pos;
    state->hash = exec_hg_hash(state->key, state->key_len);
    return CN_OK;
}

static uint32_t hj_value_bytes(const val_ref *value)
{
    switch (exec_tag_body(value->tag)) {
    case EXEC_BODY_SCALAR: return 1 + 8;
    case EXEC_BODY_RAW: return 1 + (uint32_t)sizeof value->u.raw;
    case EXEC_BODY_BYTES: return 1 + 2 + (uint32_t)value->u.s.len;
    default: return 1;
    }
}

/* One more reference on each temp large value among the encoded cells: the record or the stream holds them. */
static cn_status hj_refs(struct exec_ctx *ctx, const uint8_t *cells, uint32_t len)
{
    base_cursor cur = {cells, cells + len};
    while (cur.p != cur.end) {
        val_ref value;
        if (!exec_value_read(&cur, &value)) return CN_ERR_INTERNAL;
        if (value.tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, &value))
            CN_TRY(exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value.u.raw));
    }
    return CN_OK;
}

/* A right row becomes a record: as much of its key as the record has room for, then its cells. */
static cn_status hj_build_row(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t cls = HJ_BOUND;
    if (state->plain) {
        CN_TRY(hj_row_key(oper, true, true, batch, row, &cls));
    } else {
        struct exec_batch *pair = state->pair.ptr;
        exec_batch_unref(ctx->lobs, pair);
        exec_batch_clear(pair);
        CN_TRY(exec_batch_row_begin(pair));
        CN_TRY(exec_copy_cells(ctx, batch, row, pair, state->n_left));
        cn_status status = exec_batch_row_end(ctx, pair);
        if (status != CN_OK) return status == CN_PENDING ? CN_ERR_INTERNAL : status;
        CN_TRY(hj_row_key(oper, true, false, pair, 0, &cls));
    }
    if (cls != HJ_BOUND) return CN_OK;
    uint32_t body = state->fix_bytes;
    for (uint32_t col = 0; col < state->n_right; col++) {
        val_ref value;
        exec_cell_phys_get(batch, col, row, &value);
        body += hj_value_bytes(&value);
    }
    uint32_t kept = state->key_len;
    if (body > EXEC_HG_RECORD_MAX - EXEC_HG_REC_BYTES - 32) return CN_ERR_INTERNAL;
    const uint32_t room = EXEC_HG_RECORD_MAX - EXEC_HG_REC_BYTES - 32 - body;
    if (kept > room) kept = room;
    struct exec_hg_rec *rec = nullptr;
    CN_TRY(exec_hg_insert(state->hg, state->hash, state->key, kept, body, &rec));
    if (kept < state->key_total) rec->flags |= HJ_LONG;
    uint8_t *cells = exec_hg_body(rec) + state->fix_bytes;
    uint32_t len = 0;
    if (state->fix_bytes != 0) {
        int64_t values[HJ_FIX_VALUES];
        uint64_t valid = 0;
        if (!exec_vec_right(&state->vec, state->n_left, batch, row, values, &valid)) rec->flags |= HJ_NOFIX;
        memcpy(exec_hg_body(rec), &valid, sizeof valid);
        memcpy(exec_hg_body(rec) + sizeof valid, values, state->fix_bytes - sizeof valid);
    }
    CN_TRY(exec_row_encode(batch, row, cells, body - state->fix_bytes, &len));
    if (len != body - state->fix_bytes) return CN_ERR_INTERNAL;
    return hj_refs(ctx, cells, len);
}

/* Whether the two sides' keys over a pair row are the same bytes, compared a chunk at a time. */
static cn_status hj_long_equal(exec_op *oper, const struct exec_batch *out, uint32_t row, bool *equal)
{
    struct hjoin_state *state = hjoin_of(oper);
    *equal = false;
    for (uint64_t from = 0;; from += HJ_CHUNK) {
        struct hj_sink sinks[2];
        for (uint32_t side = 0; side < 2; side++) {
            uint8_t cls = HJ_BOUND;
            bool loose = false;
            sinks[side] =
                (struct hj_sink){.base = {hj_sink_write}, .buf = state->chunk[side], .from = from, .cap = HJ_CHUNK};
            CN_TRY(hj_keys(oper, side == 1, false, out, row, &sinks[side], &cls, &loose));
            if (cls != HJ_BOUND) return CN_OK;
        }
        if (sinks[0].pos != sinks[1].pos || sinks[0].got != sinks[1].got ||
            memcmp(state->chunk[0], state->chunk[1], sinks[0].got) != 0)
            return CN_OK;
        if (from + HJ_CHUNK >= sinks[0].pos) break;
    }
    *equal = true;
    return CN_OK;
}

/* Whether every key of a pair row is equal by val_equal, as the Join's pair_equal. */
static cn_status hj_values_equal(exec_op *oper, const struct exec_batch *out, uint32_t row, bool *equal)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    uint8_t held[FMT_INLINE_VALUE_MAX];
    *equal = true;
    for (uint32_t i = 0; i < state->n_keys && *equal; i++) {
        val_ref left, right;
        int8_t tri = 0;
        CN_TRY(hj_key_value(oper, false, false, i, out, row, &left));
        if (exec_tag_body(left.tag) == EXEC_BODY_BYTES && left.u.s.len > 0) {
            if (left.u.s.len > sizeof held) return CN_ERR_INTERNAL;
            memcpy(held, left.u.s.ptr, left.u.s.len);
            left.u.s.ptr = held;
        }
        CN_TRY(hj_key_value(oper, true, false, i, out, row, &right));
        CN_TRY(val_equal(&left, &right, state->mode, ctx->vals, &tri));
        *equal = tri == 1;
    }
    return CN_OK;
}

/* Whether the kind gives pairs as rows: inner and left; semi and anti give the left row alone. */
static bool hj_rows_out(const struct hjoin_state *state)
{
    return state->kind == PLAN_JOIN_INNER || state->kind == PLAN_JOIN_LEFT;
}

/* A semi or anti row kept a pair: semi gives the left row now, anti never. */
static cn_status hj_matched(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct hjoin_state *state = hjoin_of(oper);
    if (state->kind == PLAN_JOIN_SEMI) {
        struct exec_batch *out = exec_out(oper);
        CN_TRY(exec_row_begin_or_emit(oper, out));
        cn_status status = exec_copy_cells(exec_op_ctx(oper), batch, row, out, 0);
        if (status != CN_OK) return exec_row_fail(oper, out, status);
        CN_TRY(exec_row_end_or_emit(oper, out));
    }
    state->matched = true;
    return CN_OK;
}

/* The pair of a left row and a record of its hash: kept when the keys are equal and the predicate holds; a kept pair
 * is an output row, in count mode one more pair, and for semi and anti the row's match. Where the predicate has the
 * vector shape it is tested first on the left row and the record's fixed values, and only a pair that passes, and that
 * the bytes do not decide, is made as a row. CN_PENDING: the output was handed on and the pair is made again. */
static cn_status hj_pair(exec_op *oper, const struct exec_batch *batch, uint32_t row, struct exec_hg_rec *rec)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    const bool is_long = (rec->flags & HJ_LONG) != 0 || state->key_len < state->key_total;
    const uint32_t common = rec->key_len < state->key_len ? rec->key_len : state->key_len;
    if (!is_long && rec->key_len != state->key_len) return CN_OK;
    if (memcmp(exec_hg_key(rec), state->key, common) != 0) return CN_OK;
    const bool by_bytes = !is_long && !(state->loose && state->rule != PLAN_SQL_NOT_DISTINCT);
    bool tested = !state->has_predicate;
    if (state->left_fix && !(rec->flags & HJ_NOFIX)) {
        uint64_t valid = 0;
        memcpy(&valid, exec_hg_body(rec), sizeof valid);
        if (state->vrow.never ||
            !exec_vec_row_test(&state->vrow, (const int64_t *)(const void *)(exec_hg_body(rec) + sizeof valid), valid))
            return CN_OK;
        tested = true;
    }
    if (state->count && by_bytes && tested) {
        state->total++;
        return CN_OK;
    }
    const bool rows_out = hj_rows_out(state);
    if (!rows_out && by_bytes && tested) return hj_matched(oper, batch, row);
    struct exec_batch *out = rows_out ? exec_out(oper) : state->pair.ptr;
    if (rows_out) {
        CN_TRY(exec_row_begin_or_emit(oper, out));
    } else {
        exec_batch_unref(ctx->lobs, out);
        exec_batch_clear(out);
        CN_TRY(exec_batch_row_begin(out));
    }
    cn_status status = exec_copy_cells(ctx, batch, row, out, 0);
    base_cursor cur = {exec_hg_body(rec) + state->fix_bytes, exec_hg_body(rec) + rec->body_len};
    for (uint32_t col = 0; col < state->n_right && status == CN_OK; col++) {
        val_ref value;
        status = exec_value_read(&cur, &value) ? exec_batch_cell_set(ctx, out, state->n_left + col, &value)
                                               : CN_ERR_CORRUPT_TEMP;
    }
    // The pair batch is empty, so a pair that overflows it does not fit any batch.
    if (status == CN_OK && !rows_out && exec_batch_row_overflow(out)) status = CN_ERR_INTERNAL;
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    if (!exec_batch_row_overflow(out)) {
        bool keep = true;
        if (is_long) status = hj_long_equal(oper, out, out->rows, &keep);
        if (status == CN_OK && keep && state->loose && state->rule != PLAN_SQL_NOT_DISTINCT)
            status = hj_values_equal(oper, out, out->rows, &keep);
        if (status == CN_OK && keep && !tested) {
            int8_t tri = 0;
            if (state->vec.n != 0 && exec_vec_fits(&state->vec, out))
                tri = exec_vec_test(&state->vec, out, out->rows);
            else
                status = exec_expr_test(&state->predicate, out, out->rows, &tri);
            keep = tri == 1;
        }
        if (status != CN_OK || !keep) return exec_row_fail(oper, out, status);
    }
    if (!rows_out) {
        exec_row_fail(oper, out, CN_OK);
        return hj_matched(oper, batch, row);
    }
    if (!state->count) {
        CN_TRY(exec_row_end_or_emit(oper, out));
        state->matched = true;
        return CN_OK;
    }
    state->total++;
    return exec_row_fail(oper, out, CN_OK);
}

/* A left row whose pairs are all tried and none kept: left gives it padded, anti alone. CN_PENDING: made again. */
static cn_status hj_unmatched(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct hjoin_state *state = hjoin_of(oper);
    if (state->matched || (state->kind != PLAN_JOIN_LEFT && state->kind != PLAN_JOIN_ANTI)) return CN_OK;
    struct exec_batch *out = exec_out(oper);
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_copy_cells(exec_op_ctx(oper), batch, row, out, 0);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    if (state->kind == PLAN_JOIN_LEFT && state->pad_unbound) exec_batch_pad_unbound(out, state->n_left, state->n_out);
    return exec_row_end_or_emit(oper, out);
}

/* Count mode: the pairs counted so far as one row, its pair columns null. */
static cn_status hj_count_row(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_batch *out = exec_out(oper);
    if (state->total == 0) return CN_OK;
    const val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)state->total};
    CN_TRY(exec_row_begin_or_emit(oper, out));
    cn_status status = exec_batch_cell_set(exec_op_ctx(oper), out, state->count_col, &total);
    if (status != CN_OK) return exec_row_fail(oper, out, status);
    CN_TRY(exec_row_end_or_emit(oper, out));
    state->total = 0;
    return CN_OK;
}

/* The pairs of a left row whose key is in the state, from the record after state->at. */
static cn_status hj_pairs(exec_op *oper, const struct exec_batch *batch, uint32_t row)
{
    struct hjoin_state *state = hjoin_of(oper);
    for (;;) {
        uint64_t at = state->at;
        struct exec_hg_rec *rec = nullptr;
        // Semi and anti need one kept pair of the row.
        if (state->matched && !hj_rows_out(state)) return CN_OK;
        CN_TRY(exec_hg_match(state->hg, state->hash, &at, &rec));
        if (rec == nullptr) return CN_OK;
        CN_TRY(hj_pair(oper, batch, row, rec));
        state->at = at;
    }
}

/* The dense entries of a table that did not spill, run by run: the records of one key share a group, so a left row
 * compares its key with one record of each group and its predicate with the entries alone. */
static cn_status hj_dense_build(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    const uint64_t n_slots = exec_hg_slots(state->hg);
    const uint32_t values = state->fix_bytes != 0 ? state->fix_bytes - (uint32_t)sizeof(uint64_t) : 0;
    state->dense_bytes = 3 * (uint32_t)sizeof(uint64_t) + values;
    CN_TRY(pc_array_open(&state->dense, &exec_op_ctx(oper)->run, state->dense_bytes, PC_HINT_GROW));
    state->dense_on = true;
    for (uint64_t first = 0; first < n_slots;) {
        uint64_t leader[HJ_LEADERS];
        uint32_t n_leaders = 0;
        if (exec_hg_slot(state->hg, first) == nullptr) {
            first++;
            continue;
        }
        const uint64_t run = exec_hg_run(state->hg, first);
        bool ordered = !state->has_predicate || (state->vec.n == 1 && state->vec.op[0] >= PLAN_CMP_LT);
        int64_t previous = INT64_MIN;
        uint64_t valid = 0;
        for (uint64_t slot = first; slot < first + run; slot++) {
            struct exec_hg_rec *rec = exec_hg_slot(state->hg, slot);
            struct hj_dense entry = {.group = UINT64_MAX, .run = slot == first ? run : 0};
            if (!(rec->flags & (HJ_LONG | HJ_NOFIX))) {
                uint32_t idx = 0;
                if (values != 0) {
                    memcpy(&entry.valid, exec_hg_body(rec), sizeof entry.valid);
                    memcpy(entry.values, exec_hg_body(rec) + sizeof entry.valid, values);
                }
                for (; idx < n_leaders; idx++) {
                    struct exec_hg_rec *lead = exec_hg_slot(state->hg, leader[idx]);
                    if (lead->key_len == rec->key_len && memcmp(exec_hg_key(lead), exec_hg_key(rec), rec->key_len) == 0)
                        break;
                }
                if (idx < n_leaders) {
                    entry.group = leader[idx];
                } else if (n_leaders < HJ_LEADERS) {
                    leader[n_leaders++] = slot;
                    entry.group = slot;
                }
            }
            if (entry.group != first) ordered = false;
            if (ordered && state->has_predicate) {
                if (slot == first) valid = entry.valid;
                int64_t value = entry.values[valid == 2];
                ordered = (valid == 1 || valid == 2) && valid == entry.valid && value >= previous;
                previous = value;
            }
            CN_TRY(pc_array_set(&state->dense, slot, &entry));
        }
        if (ordered) exec_hg_slot(state->hg, first)->flags |= HJ_ORDERED;
        first += run;
    }
    return CN_OK;
}

/* Count mode over the dense entries: the row's pairs in the run of its hash, from state->at on. An entry without a
 * group, and every entry when the row's key or the batch does not allow the test from fixed values, goes the record's
 * way. */
static cn_status hj_count_run(exec_op *oper, struct exec_batch *batch, uint32_t row)
{
    struct hjoin_state *state = hjoin_of(oper);
    alignas(8) uint8_t raw[HJ_DENSE_BYTES];
    const uint32_t chunk = HJ_DENSE_BYTES / state->dense_bytes;
    const bool direct = (state->left_fix || !state->has_predicate) && state->key_len == state->key_total &&
                        !(state->loose && state->rule != PLAN_SQL_NOT_DISTINCT);
    const bool passes = !state->has_predicate;
    if (direct && state->at < state->run_end) {
        struct exec_hg_rec *head = exec_hg_slot(state->hg, state->at);
        if (head->flags & HJ_ORDERED) {
            if (head->key_len != state->key_len || memcmp(exec_hg_key(head), state->key, state->key_len) != 0)
                return CN_OK;
            if (passes) {
                state->total += state->run_end - state->at;
                return CN_OK;
            }
            if (state->vrow.never) return CN_OK;
            // The comparison switches truth at most once. Count its prefix or suffix, including ties.
            struct hj_dense entry;
            uint64_t low = state->at, high = state->run_end;
            CN_TRY(pc_array_get(&state->dense, low, &entry));
            bool initial = exec_vec_row_test(&state->vrow, entry.values, entry.valid);
            while (low < high) {
                uint64_t mid = low + (high - low) / 2;
                CN_TRY(pc_array_get(&state->dense, mid, &entry));
                if (exec_vec_row_test(&state->vrow, entry.values, entry.valid) == initial)
                    low = mid + 1;
                else
                    high = mid;
            }
            state->total += initial ? low - state->at : state->run_end - low;
            return CN_OK;
        }
    }
    uint64_t group = UINT64_MAX;
    bool same = false;
    while (state->at < state->run_end) {
        const uint64_t left = state->run_end - state->at;
        const uint64_t held = left < chunk ? left : chunk;
        CN_TRY(pc_array_read_run(&state->dense, state->at, held, raw));
        for (uint64_t i = 0; i < held; i++, state->at++) {
            const struct hj_dense *entry =
                (const struct hj_dense *)(const void *)(raw + (size_t)i * state->dense_bytes);
            if (!direct || entry->group == UINT64_MAX) {
                CN_TRY(hj_pair(oper, batch, row, exec_hg_slot(state->hg, state->at)));
                continue;
            }
            if (entry->group != group) {
                struct exec_hg_rec *lead = exec_hg_slot(state->hg, entry->group);
                group = entry->group;
                same = lead->key_len == state->key_len && memcmp(exec_hg_key(lead), state->key, state->key_len) == 0;
            }
            if (same &&
                (passes || (!state->vrow.never && exec_vec_row_test(&state->vrow, entry->values, entry->valid))))
                state->total++;
        }
    }
    return CN_OK;
}

static cn_status hj_side_init(exec_op *oper, uint32_t child)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_col_def defs[EXEC_COLS_MAX];
    struct plan_node node;
    plan_ref ref = 0;
    uint32_t n = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(plan_list_get(ctx->arena, node.children, child, &ref));
    CN_TRY(exec_out_defs(ctx, ref, defs, &n));
    return exec_batch_init(state->side.ptr, defs, n, 0, 0);
}

/* The pair batch: the left columns, then the right ones. */
static cn_status hj_pair_init(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_col_def defs[EXEC_COLS_MAX];
    struct plan_node node;
    uint32_t n[2] = {0};
    CN_TRY(exec_op_slab(oper, &state->pair));
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    for (uint32_t side = 0; side < 2; side++) {
        plan_ref ref = 0;
        CN_TRY(plan_list_get(ctx->arena, node.children, side, &ref));
        CN_TRY(exec_out_defs(ctx, ref, defs + (side == 0 ? 0 : n[0]), &n[side]));
    }
    return exec_batch_init(state->pair.ptr, defs, n[0] + n[1], 0, 0);
}

/* After the build sub-plan ran: the table, and the batch its rows are read into. Semi and anti keep the pair batch
 * for the pairs their output has no room for. */
static cn_status hj_build_start(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(exec_op_slab(oper, &state->side));
    if (!state->plain || !hj_rows_out(state)) CN_TRY(hj_pair_init(oper));
    state->phase = HJ_BUILD;
    return exec_hg_open(&state->hg, &ctx->run,
                        &(struct exec_hg_spec){.min_slabs = EXEC_HG_MIN_SLABS,
                                               .extra_slabs = oper->slabs_extra,
                                               .multi = true,
                                               .outer = state->kind == PLAN_JOIN_LEFT || state->kind == PLAN_JOIN_ANTI});
}

/* One batch of right rows into the table; CN_EOF after the last, with the table ready for the left rows. */
static cn_status hj_build_step(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    struct exec_batch *batch = state->side.ptr;
    cn_status status = exec_spool_read(&state->build, batch);
    if (status == CN_OK) {
        for (uint32_t i = 0; i < exec_live_count(batch) && status == CN_OK; i++)
            status = hj_build_row(oper, batch, exec_live_row(batch, i));
        exec_batch_unref(ctx->lobs, batch);
        return status;
    }
    if (status != CN_EOF) return status;
    exec_spool_close(&state->build);
    state->build_open = false;
    if (state->pair.ptr != nullptr && hj_rows_out(state)) {
        exec_batch_unref(ctx->lobs, state->pair.ptr);
        exec_op_slab_put(oper, state->pair);
        state->pair = (mem_slab){0};
    }
    CN_TRY(exec_hg_built(state->hg, &state->spilled));
    if (!state->spilled && state->count && (state->fix_bytes != 0 || !state->has_predicate))
        CN_TRY(hj_dense_build(oper));
    state->phase = HJ_PROBE;
    return CN_EOF;
}

/* Runs the right input and builds the table: CN_CALL once, then CN_PENDING per batch read, CN_OK when built. */
static cn_status hj_built(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    if (state->phase == HJ_CALL && !state->build_open) {
        CN_TRY(exec_spool_open(&state->build, exec_op_ctx(oper), TMP_FORWARD));
        state->build_open = true;
        return exec_subplan_call(oper, 1, exec_op_arg(oper), &state->build);
    }
    if (state->phase == HJ_CALL) CN_TRY(hj_build_start(oper));
    if (state->phase != HJ_BUILD) return CN_OK;
    cn_status status = hj_build_step(oper);
    return status == CN_OK ? CN_PENDING : status == CN_EOF ? CN_OK : status;
}

static cn_status hjoin_push(exec_op *oper, struct exec_batch *batch)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(hj_built(oper));
    state->left_fix = state->fix_bytes != 0 && exec_vec_left_fits(&state->vec, batch, state->n_left);
    for (; state->pos < exec_live_count(batch); state->pos++) {
        const uint32_t row = exec_live_row(batch, state->pos);
        if (!state->in_row) {
            uint8_t cls = HJ_BOUND;
            CN_TRY(hj_row_key(oper, false, false, batch, row, &cls));
            state->matched = false;
            // A key that never matches leaves only the row's unmatched form.
            state->tried = cls != HJ_BOUND;
            if (!state->tried && state->spilled) {
                uint32_t len = 0;
                CN_TRY(exec_row_encode(batch, row, state->side.ptr, MEM_SLAB_BYTES, &len));
                CN_TRY(hj_refs(ctx, state->side.ptr, len));
                CN_TRY(exec_hg_defer(state->hg, state->hash, state->side.ptr, len));
                continue;
            }
            state->in_row = true;
            state->at = EXEC_HG_FIRST;
            if (state->left_fix) exec_vec_row(&state->vec, batch, row, state->n_left, &state->vrow);
            if (state->dense_on) {
                struct exec_hg_rec *rec = nullptr;
                struct hj_dense head;
                CN_TRY(exec_hg_match(state->hg, state->hash, &state->at, &rec));
                if (rec != nullptr) CN_TRY(pc_array_get(&state->dense, state->at, &head));
                state->run_end = rec != nullptr ? state->at + head.run : 0;
                if (rec == nullptr) state->at = 0;
            }
        }
        if (state->dense_on && !state->tried)
            CN_TRY(hj_count_run(oper, batch, row));
        else if (!state->tried)
            CN_TRY(hj_pairs(oper, batch, row));
        state->tried = true;
        CN_TRY(hj_unmatched(oper, batch, row));
        state->in_row = false;
    }
    // The count's row is written with pos at the end, so a push called again for room makes no pair twice.
    CN_TRY(hj_count_row(oper));
    state->pos = 0;
    return CN_OK;
}

static cn_status hjoin_finish(exec_op *oper)
{
    struct hjoin_state *state = hjoin_of(oper);
    struct exec_ctx *ctx = exec_op_ctx(oper);
    CN_TRY(hj_built(oper));
    if (state->phase == HJ_PROBE) {
        // The side, a left row's encoding so far, becomes the batch a probe record's row is read into.
        if (state->spilled) {
            CN_TRY(exec_hg_finish(state->hg));
            CN_TRY(hj_side_init(oper, 0));
        }
        state->phase = state->spilled ? HJ_PARTS : HJ_DONE;
    }
    struct exec_batch *side = state->side.ptr;
    while (state->phase == HJ_PARTS) {
        if (!state->in_row) {
            uint8_t cls = HJ_BOUND;
            exec_batch_unref(ctx->lobs, side);
            exec_batch_clear(side);
            cn_status status = exec_hg_next_probe(state->hg, &state->probe);
            if (status == CN_EOF) {
                state->phase = HJ_DONE;
                break;
            }
            CN_TRY(status);
            status = exec_row_decode_append(ctx, side, (cn_slice){exec_hg_body(state->probe), state->probe->body_len});
            if (status != CN_OK) return status == CN_PENDING ? CN_ERR_CORRUPT_TEMP : status;
            CN_TRY(hj_row_key(oper, false, false, side, 0, &cls));
            if (cls != HJ_BOUND) return CN_ERR_CORRUPT_TEMP;
            state->in_row = true;
            state->tried = false;
            state->matched = (state->probe->flags & HJ_MATCHED) != 0;
            state->at = EXEC_HG_FIRST;
            state->left_fix = state->fix_bytes != 0 && exec_vec_left_fits(&state->vec, side, state->n_left);
            if (state->left_fix) exec_vec_row(&state->vec, side, 0, state->n_left, &state->vrow);
        }
        if (!state->tried) {
            CN_TRY(hj_pairs(oper, side, 0));
            state->tried = true;
            CN_TRY(exec_hg_probe_done(state->hg, state->probe, state->matched ? HJ_MATCHED : 0, &state->last));
        }
        if (state->last) CN_TRY(hj_unmatched(oper, side, 0));
        state->in_row = false;
    }
    CN_TRY(hj_count_row(oper));
    return CN_EOF;
}

static cn_status hjoin_open(exec_op *oper, struct exec_ctx *ctx)
{
    struct plan_node node;
    struct plan_join params;
    struct plan_sem sem;
    struct exec_col_def defs[EXEC_COLS_MAX];
    plan_ref left = 0, right = 0;
    uint32_t n_right_keys = 0, n_out = 0;
    CN_TRY(exec_node_get(ctx, oper->node, &node));
    CN_TRY(exec_object_get(ctx, node.params, &params, sizeof params));
    CN_TRY(plan_sem_get(ctx->arena, &sem));
    const bool kind_ok = node.join_kind == PLAN_JOIN_INNER || node.join_kind == PLAN_JOIN_LEFT ||
                         node.join_kind == PLAN_JOIN_SEMI || node.join_kind == PLAN_JOIN_ANTI;
    if (!kind_ok || node.child_count != 2 || params.missing_rule == PLAN_UNBOUND_COMPATIBLE ||
        (params.count != 0 && node.join_kind != PLAN_JOIN_INNER))
        return CN_ERR_INTERNAL;
    struct hjoin_priv *priv = (struct hjoin_priv *)(void *)oper->priv;
    CN_TRY(exec_op_slab(oper, &priv->state));
    struct hjoin_state *state = priv->state.ptr;
    memset(state, 0, sizeof *state);
    state->rule = params.missing_rule;
    state->kind = node.join_kind;
    state->mode = sem.cmp_mode != 0 ? sem.cmp_mode : VAL_CMP_CYPHER;
    state->pad_unbound = sem.missing == PLAN_MISSING_UNBOUND;
    CN_TRY(plan_list_get(ctx->arena, node.children, 0, &left));
    CN_TRY(exec_out_defs(ctx, left, defs, &state->n_left));
    CN_TRY(plan_list_get(ctx->arena, node.children, 1, &right));
    CN_TRY(exec_out_defs(ctx, right, defs, &state->n_right));
    CN_TRY(exec_out_defs(ctx, oper->node, defs, &n_out));
    state->count = params.count != 0;
    const uint32_t n_pair = state->n_left + state->n_right;
    if (n_out != (hj_rows_out(state) ? n_pair + state->count : state->n_left) || n_pair + state->count >= EXEC_COLS_MAX)
        return CN_ERR_INTERNAL;
    state->n_out = state->count_col = n_out = n_pair;
    CN_TRY(exec_exprs_open(ctx, params.left_keys, &state->left_keys, &state->n_keys));
    CN_TRY(exec_exprs_open(ctx, params.right_keys, &state->right_keys, &n_right_keys));
    if (state->n_keys == 0 || n_right_keys != state->n_keys) return CN_ERR_INTERNAL;
    state->cached = state->n_keys <= HJ_KEYS_CACHED;
    state->plain = state->cached;
    for (uint32_t i = 0; i < state->n_keys && state->cached; i++) {
        plan_ref ref = 0;
        uint32_t col = UINT32_MAX;
        CN_TRY(plan_list_get(ctx->arena, state->left_keys, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &state->left_prog[i], sizeof state->left_prog[i]));
        CN_TRY(plan_list_get(ctx->arena, state->right_keys, i, &ref));
        CN_TRY(exec_object_get(ctx, ref, &state->right_prog[i], sizeof state->right_prog[i]));
        CN_TRY(exec_expr_column(&state->right_prog[i], &col));
        if (col == UINT32_MAX || col < state->n_left || col >= n_out) state->plain = false;
        state->right_col[i] = col - state->n_left;
    }
    if (params.predicate != 0) {
        CN_TRY(exec_expr_open(&state->predicate, ctx, params.predicate));
        state->has_predicate = true;
        CN_TRY(exec_expr_vec(&state->predicate, &state->vec));
        if (state->vec.n != 0) state->fix_bytes = (uint32_t)sizeof(uint64_t) * (1 + 2 * state->vec.n);
    }
    return CN_OK;
}

static void hjoin_close(exec_op *oper)
{
    struct hjoin_priv *priv = (struct hjoin_priv *)(void *)oper->priv;
    struct hjoin_state *state = priv->state.ptr;
    if (state == nullptr) return;
    struct exec_ctx *ctx = exec_op_ctx(oper);
    exec_hg_close(state->hg);
    if (state->dense_on) pc_array_close(&state->dense);
    if (state->build_open) exec_spool_close(&state->build);
    if (state->has_predicate) exec_expr_close(&state->predicate);
    if (state->pair.ptr != nullptr) {
        exec_batch_unref(ctx->lobs, state->pair.ptr);
        exec_op_slab_put(oper, state->pair);
    }
    if (state->side.ptr != nullptr) {
        if (state->phase == HJ_PARTS) exec_batch_unref(ctx->lobs, state->side.ptr);
        exec_op_slab_put(oper, state->side);
    }
    exec_op_slab_put(oper, priv->state);
    priv->state = (mem_slab){0};
}

const exec_vtab exec_hjoin_vtab = {hjoin_open,   hjoin_push,     hjoin_finish, exec_no_park,
                                   exec_no_park, exec_no_shrink, hjoin_close};
