#include "exec_internal.h"
#include "sort.h"

#include <math.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

enum : uint32_t {
    CY = 1u << 1 | 1u << 2,
    SP = 1u << 5,
    GR = 1u << 4,
    T_NUM = 1u << FMT_TAG_INTEGER | 1u << FMT_TAG_FLOAT | 1u << FMT_TAG_DECIMAL,
    T_DURATION = 1u << FMT_TAG_DURATION,
    T_ANY = PLAN_TYPE_ANY_TAGS,
    BEST_BYTES = 1 + 2 + FMT_INLINE_VALUE_MAX + 40,
};

/* The row a step_fixed call takes at position i: rows lists them, nullptr for the first ones. */
static uint32_t fixed_row(const uint16_t *rows, uint32_t i)
{
    return rows != nullptr ? rows[i] : i;
}

static uint64_t fixed_bit(const uint64_t *valid, uint32_t row)
{
    return (valid[row / 64] >> (row % 64)) & 1;
}

static val_ref fixed_value(uint8_t tag, uint64_t bits)
{
    val_ref value = {.tag = tag};
    memcpy(&value.u.raw, &bits, sizeof bits);
    return value;
}

/* The order best_step applies to two values of one tag: by value, then +0.0 before -0.0 (encoding_order); identical
 * values compare equal, so the first of them is the one kept. */
static int fixed_rank(const val_ref *left, const val_ref *right)
{
    if (left->tag == FMT_TAG_INTEGER) return (left->u.i > right->u.i) - (left->u.i < right->u.i);
    const int numeric = (left->u.f > right->u.f) - (left->u.f < right->u.f);
    return numeric != 0 ? numeric : (signbit(left->u.f) != 0) - (signbit(right->u.f) != 0);
}

static void count_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(uint64_t));
}

static cn_status count_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t n)
{
    uint64_t count = 0;
    memcpy(&count, state, sizeof count);
    count += n == 0 || !fn_is_null(&args[0]);
    memcpy(state, &count, sizeof count);
    return CN_OK;
}

static bool count_step_fixed(uint8_t *state, const uint64_t *, const uint64_t *valid, const uint16_t *rows, uint32_t n,
                             uint8_t)
{
    uint64_t count = 0;
    memcpy(&count, state, sizeof count);
    if (valid == nullptr) {
        count += n;
    } else {
        for (uint32_t i = 0; i < n; i++) count += fixed_bit(valid, fixed_row(rows, i));
    }
    memcpy(state, &count, sizeof count);
    return true;
}

static cn_status count_merge(struct exec_ctx *, uint8_t *state, const uint8_t *other)
{
    uint64_t left = 0, right = 0;
    memcpy(&left, state, sizeof left);
    memcpy(&right, other, sizeof right);
    left += right;
    memcpy(state, &left, sizeof left);
    return CN_OK;
}

static cn_status count_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    uint64_t count = 0;
    memcpy(&count, state, sizeof count);
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)count};
    return CN_OK;
}

static cn_status zero_int(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_INTEGER};
    return CN_OK;
}

struct sum_state {
    uint64_t lo;
    int64_t hi;
    uint64_t count;
    uint8_t floats;
    bool duration;
    uint8_t pad[6];
    union {
        struct val_xacc36 acc;
        val_ref span;
    };
};

static void sum_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct sum_state));
}

static void sum_add_int(struct sum_state *sum, int64_t value)
{
    uint64_t add = (uint64_t)value, low = sum->lo + add;
    sum->hi += (int64_t)(low < sum->lo) + (value < 0 ? -1 : 0);
    sum->lo = low;
}

static cn_status sum_duration(struct exec_ctx *ctx, struct sum_state *sum, const val_ref *span, uint64_t count)
{
    if (!sum->count) sum->span = *span;
    else if (!sum->duration) return fn_type_error(ctx);
    else CN_TRY(fn_temporal_add(ctx, &sum->span, span, &sum->span));
    sum->duration = true;
    sum->count += count;
    return CN_OK;
}

static cn_status sum_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct sum_state *sum = (struct sum_state *)(void *)state;
    if (fn_is_null(&args[0])) return CN_OK;
    if (args->tag == FMT_TAG_DURATION) return sum_duration(ctx, sum, args, 1);
    if (sum->duration) return fn_type_error(ctx);
    if (args[0].tag == FMT_TAG_INTEGER) {
        sum_add_int(sum, args[0].u.i);
    } else if (args->tag == FMT_TAG_FLOAT || fn_tag(args) == FMT_TAG_DECIMAL) {
        double value;
        if (!fn_number_of(ctx, args, &value)) return fn_type_error(ctx);
        val_xacc_add(&sum->acc, value);
        sum->floats = 1;
    } else {
        return fn_type_error(ctx);
    }
    sum->count++;
    return CN_OK;
}

static bool dense_int(const uint64_t *valid, const uint16_t *rows, uint32_t n, uint8_t tag)
{
    if (rows || tag != FMT_TAG_INTEGER || !n) return false;
    for (uint32_t i = 0; i < n / 64; i++)
        if (valid[i] != UINT64_MAX) return false;
    uint64_t tail = (1ull << (n % 64)) - 1;
    return !tail || (valid[n / 64] & tail) == tail;
}

static bool sum_step_fixed(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows,
                           uint32_t n, uint8_t tag)
{
    struct sum_state *sum = (struct sum_state *)(void *)state;
    if (sum->duration) return false;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t row = fixed_row(rows, i);
        if (fixed_bit(valid, row) == 0) continue;
        if (tag == FMT_TAG_INTEGER) {
            sum_add_int(sum, (int64_t)values[row]);
        } else {
            double value = 0;
            memcpy(&value, &values[row], sizeof value);
            val_xacc_add(&sum->acc, value);
            sum->floats = 1;
        }
        sum->count++;
    }
    return true;
}

static cn_status sum_merge(struct exec_ctx *ctx, uint8_t *state, const uint8_t *other_bytes)
{
    struct sum_state *sum = (struct sum_state *)(void *)state;
    const struct sum_state *other = (const struct sum_state *)(const void *)other_bytes;
    if (other->duration) return sum_duration(ctx, sum, &other->span, other->count);
    if (sum->duration) return other->count ? fn_type_error(ctx) : CN_OK;
    uint64_t low = sum->lo + other->lo;
    sum->hi += other->hi + (int64_t)(low < sum->lo);
    sum->lo = low;
    sum->count += other->count;
    sum->floats |= other->floats;
    val_xacc_add_acc(&sum->acc, &other->acc);
    return CN_OK;
}

static double sum_total(const struct sum_state *sum, double extra, uint64_t divisor)
{
    struct val_xacc36 acc = sum->acc;
    uint64_t low = sum->lo;
    int64_t high = sum->hi;
    val_xacc_add(&acc, (double)(low & 0xFFFFFFFFu));
    val_xacc_add(&acc, (double)(low >> 32) * 0x1p32);
    val_xacc_add(&acc, (double)(high & 0xFFFFFFFF) * 0x1p64);
    val_xacc_add(&acc, (double)(high >> 32) * 0x1p96);
    if (extra != 0) val_xacc_add(&acc, extra);
    double total = val_xacc_round(&acc);
    if (divisor == 1) return total;
    if (isinf(total) && !acc.pinf && !acc.ninf) {
        // A finite sum beyond double range has at most 64 extra bits. Scale both operands together.
        for (uint32_t i = 1; i < VAL_XACC36_LIMBS; i++) acc.limb[i - 1] = acc.limb[i];
        acc.limb[VAL_XACC36_LIMBS - 1] = acc.limb[VAL_XACC36_LIMBS - 1] < 0 ? -1 : 0;
        return val_xacc_round(&acc) / ((double)divisor * 0x1p-64);
    }
    return total / (double)divisor;
}

static cn_status sum_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    const struct sum_state *sum = (const struct sum_state *)(const void *)state;
    if (sum->duration) {
        *out = sum->span;
        return CN_OK;
    }
    if (sum->floats) {
        *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = sum_total(sum, 0, 1)};
        return CN_OK;
    }
    bool fits = (sum->hi == 0 && sum->lo <= INT64_MAX) || (sum->hi == -1 && sum->lo > INT64_MAX);
    if (!fits) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
    *out = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)sum->lo};
    return CN_OK;
}

static cn_status avg_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    const struct sum_state *sum = (const struct sum_state *)(const void *)state;
    *out = (val_ref){.tag = FMT_TAG_NULL};
    if (sum->duration)
        return fn_duration_div(ctx, &sum->span, &(val_ref){.tag = FMT_TAG_INTEGER, .u.i = (int64_t)sum->count}, out);
    if (sum->count > 0) *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = sum_total(sum, 0, sum->count)};
    return CN_OK;
}

struct sp_sum {
    struct sum_state num;
    bool error;
    bool decimal;
    struct fn_dec_total total;
};
static_assert(sizeof(struct sp_sum) <= SORT_COMBINE_MAX);

static void sp_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct sp_sum));
}

static bool int_fits(const struct sum_state *num)
{
    return (num->hi == 0 && num->lo <= INT64_MAX) || (num->hi == -1 && num->lo > INT64_MAX);
}

static bool sp_fits(const struct sp_sum *sum)
{
    return sum->decimal || int_fits(&sum->num);
}

static void sp_close(struct exec_ctx *ctx, uint8_t *state)
{
    struct sp_sum *sum = (struct sp_sum *)(void *)state;
    fn_total_close(ctx, &sum->total);
}

static cn_status sp_add_decimal(struct exec_ctx *ctx, struct sp_sum *sum, const val_ref *value)
{
    val_ref total = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)sum->num.lo};
    if (sum->decimal) total = fn_total_get(&sum->total);
    CN_TRY(fn_total_calc(ctx, &sum->total, VAL_DEC_ADD, &total, value, 0));
    sum->decimal = true;
    sum->num.lo = 0;
    sum->num.hi = 0;
    return CN_OK;
}

static cn_status sp_decimal(struct exec_ctx *ctx, struct sp_sum *sum, const val_ref *value)
{
    if (!sp_fits(sum)) return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_INT_OVERFLOW, nullptr, 0);
    return sp_add_decimal(ctx, sum, value);
}

static cn_status sp_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct sp_sum *sum = (struct sp_sum *)(void *)state;
    const val_ref *value = &args[0];
    if (fn_is_null(value)) return CN_OK;
    if (value->tag == FMT_TAG_INTEGER || fn_tag(value) == FMT_TAG_DECIMAL || value->tag == FMT_TAG_FLOAT)
        sum->num.count++;
    switch (fn_tag(value)) {
    case FMT_TAG_INTEGER:
        if (!sum->decimal) {
            sum_add_int(&sum->num, value->u.i);
            return CN_OK;
        }
        return sp_decimal(ctx, sum, value);
    case FMT_TAG_DECIMAL: return sp_decimal(ctx, sum, value);
    case FMT_TAG_FLOAT:
        val_xacc_add(&sum->num.acc, value->u.f);
        sum->num.floats = 1;
        return CN_OK;
    default: sum->error = true; return CN_OK;
    }
}

static cn_status sp_merge(struct exec_ctx *ctx, uint8_t *state, const uint8_t *other_bytes)
{
    struct sp_sum *sum = (struct sp_sum *)(void *)state;
    const struct sp_sum *other = (const struct sp_sum *)(const void *)other_bytes;
    if (sum->num.duration || other->num.duration) return sum_merge(ctx, state, other_bytes);
    struct sum_state rest = other->num;
    sum->error = sum->error || other->error;
    if (other->decimal) {
        val_ref value = {.tag = FMT_TAG_INTEGER};
        value = fn_total_get(&other->total);
        if (!sp_fits(sum)) return CN_ERR_ARGUMENT;
        CN_TRY(sp_add_decimal(ctx, sum, &value));
    } else if (sum->decimal && (rest.lo != 0 || rest.hi != 0)) {
        if (!int_fits(&rest)) return CN_ERR_ARGUMENT;
        val_ref value = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)rest.lo};
        CN_TRY(sp_add_decimal(ctx, sum, &value));
        rest.lo = 0;
        rest.hi = 0;
    }
    return sum_merge(ctx, (uint8_t *)(void *)&sum->num, (const uint8_t *)(const void *)&rest);
}

static cn_status sp_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    const struct sp_sum *sum = (const struct sp_sum *)(const void *)state;
    if (sum->error) {
        *out = (val_ref){.tag = FMT_TAG_UNBOUND};
        return CN_OK;
    }
    if (sum->num.floats) {
        double part = 0;
        if (sum->decimal) {
            val_ref value = {.tag = FMT_TAG_INTEGER};
            value = fn_total_get(&sum->total);
            CN_TRY(val_dec_double(ctx->run.pool, &value, &part));
        }
        *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = sum_total(&sum->num, part, 1)};
        return CN_OK;
    }
    if (!sum->decimal && int_fits(&sum->num)) return sum_finalize(ctx, (const uint8_t *)(const void *)&sum->num, out);
    if (!sum->decimal) {
        char digits[41];
        uint32_t n = fn_int128_text(sum->num.lo, sum->num.hi, digits);
        return fn_xsd_out(ctx, "integer", (const uint8_t *)digits, n, out);
    }
    *out = fn_total_get(&sum->total);
    if (out->tag == FMT_TAG_LOB_REF) return exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)out->u.raw);
    return CN_OK;
}
static cn_status sp_avg_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct sp_sum *sum = (struct sp_sum *)(void *)(uint8_t *)state;
    if (sum->error) {
        *out = (val_ref){.tag = FMT_TAG_UNBOUND};
        return CN_OK;
    }
    if (sum->num.count == 0) {
        *out = (val_ref){.tag = FMT_TAG_INTEGER};
        return CN_OK;
    }
    if (sum->num.floats) {
        double part = 0;
        if (sum->decimal) {
            val_ref value = {.tag = FMT_TAG_INTEGER};
            value = fn_total_get(&sum->total);
            CN_TRY(val_dec_double(ctx->run.pool, &value, &part));
        }
        *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = sum_total(&sum->num, part, sum->num.count)};
        return CN_OK;
    }
    val_ref total = {.tag = FMT_TAG_INTEGER};
    struct fn_enc_sink held = {{fn_enc_write}, 0, {0}};
    if (sum->decimal) {
        total = fn_total_get(&sum->total);
    } else {
        char digits[41];
        uint32_t n = fn_int128_text(sum->num.lo, sum->num.hi, digits);
        const cn_slice slice = {(const uint8_t *)digits, n};
        struct base_src src = base_src_slice(&slice);
        CN_TRY(val_dec_parse(&src, &held.base));
        base_cursor cur = {held.bytes, held.bytes + held.len};
        if (!val_decode(&cur, &total)) return CN_ERR_INTERNAL;
    }
    const val_ref count = {.tag = FMT_TAG_INTEGER, .u.i = (int64_t)sum->num.count};
    CN_TRY(fn_total_calc(ctx, &sum->total, VAL_DEC_DIV, &total, &count, 24));
    sum->decimal = true;
    val_ref quotient = fn_total_get(&sum->total);
    if (quotient.tag == FMT_TAG_LOB_REF) return sp_finalize(ctx, state, out);
    struct fn_enc_sink text = {{fn_enc_write}, 0, {0}};
    cn_status status = val_dec_text(&quotient, &text.base);
    if (status == CN_ERR_UNSUPPORTED) return sp_finalize(ctx, state, out);
    CN_TRY(status);
    uint32_t len = text.len;
    while (text.bytes[len - 1] == '0') len--;
    if (text.bytes[len - 1] == '.') len--;
    held.len = 0;
    const cn_slice kept = {text.bytes, len};
    struct base_src src = base_src_slice(&kept);
    CN_TRY(fn_dec_status(ctx, val_dec_parse(&src, &held.base)));
    base_cursor cur = {held.bytes, held.bytes + held.len};
    val_ref result;
    if (!val_decode(&cur, &result)) return CN_ERR_INTERNAL;
    base_wcursor encoded = {sum->total.bytes, sum->total.bytes + sizeof sum->total.bytes};
    if (!exec_value_write(&encoded, &result)) return CN_ERR_INTERNAL;
    return sp_finalize(ctx, state, out);
}

static cn_status null_empty(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_NULL};
    return CN_OK;
}

static void best_init(struct exec_ctx *, uint8_t *state)
{
    state[0] = 0;
}

static bool best_get(const uint8_t *state, val_ref *out)
{
    base_cursor cur = {state + 1, state + BEST_BYTES};
    return state[0] != 0 && exec_value_read(&cur, out);
}

static cn_status encoding_order(const val_ref *left, const val_ref *right, int *ord)
{
    *ord = left->tag < right->tag ? -1 : left->tag > right->tag;
    if (*ord != 0) return CN_OK;
    if (exec_tag_body(left->tag) == EXEC_BODY_BYTES) {
        size_t n = left->u.s.len < right->u.s.len ? left->u.s.len : right->u.s.len;
        *ord = n > 0 ? memcmp(left->u.s.ptr, right->u.s.ptr, n) : 0;
        if (*ord == 0) *ord = left->u.s.len < right->u.s.len ? -1 : left->u.s.len > right->u.s.len;
    } else {
        *ord = memcmp(left->u.raw, right->u.raw, sizeof left->u.raw);
    }
    return CN_OK;
}

/* Two integers, or two non-NaN floats, compare directly: val_compare orders these pairs the same way in both modes. */
static cn_status best_order(struct exec_ctx *ctx, const val_ref *value, const val_ref *old, uint8_t mode, int8_t *ord)
{
    if (value->tag == FMT_TAG_INTEGER && old->tag == FMT_TAG_INTEGER) {
        *ord = (int8_t)((value->u.i > old->u.i) - (value->u.i < old->u.i));
        return CN_OK;
    }
    if (value->tag == FMT_TAG_FLOAT && old->tag == FMT_TAG_FLOAT && !isnan(value->u.f) && !isnan(old->u.f)) {
        *ord = (int8_t)((value->u.f > old->u.f) - (value->u.f < old->u.f));
        return CN_OK;
    }
    uint8_t rel = 0;
    return val_compare(value, old, mode, ctx->vals, ord, &rel);
}

/* The value takes the state's place; the value it replaces gives up its temporary lob. */
static cn_status best_put(struct exec_ctx *ctx, uint8_t *state, const val_ref *value)
{
    val_ref old;
    if (best_get(state, &old) && old.tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, &old))
        exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)old.u.raw);
    if (value->tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, value)) {
        cn_status status = exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw);
        if (status != CN_OK) {
            state[0] = 0;
            return status;
        }
    }
    base_wcursor cur = {state + 1, state + BEST_BYTES};
    state[0] = exec_value_write(&cur, value);
    return state[0] != 0 ? CN_OK : CN_ERR_INTERNAL;
}

static cn_status best_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *value, int want, uint8_t mode)
{
    val_ref old;
    if (fn_is_null(value)) return CN_OK;
    if (best_get(state, &old)) {
        int8_t ord = 0;
        int tie = 0;
        CN_TRY(best_order(ctx, value, &old, mode, &ord));
        if (ord == 0) CN_TRY(encoding_order(value, &old, &tie));
        if ((ord != 0 ? ord : tie) * want <= 0) return CN_OK;
    }
    return best_put(ctx, state, value);
}

static cn_status assign_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    if (fn_is_null(&args[0])) return CN_OK;
    return best_put(ctx, state, &args[0]);
}

/* first(value): the first value given, nulls skipped; group() keeps it for a key whose remaining steps give several. */
static cn_status first_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    val_ref held;
    if (fn_is_null(&args[0]) || best_get(state, &held)) return CN_OK;
    return best_put(ctx, state, &args[0]);
}

static cn_status min_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    return best_step(ctx, state, &args[0], -1, VAL_CMP_CYPHER);
}

static cn_status max_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    return best_step(ctx, state, &args[0], 1, VAL_CMP_CYPHER);
}

/* One tag per batch and no NaN, so the batch's best is the row path's best of these rows: one fold into the state. */
static bool best_fixed(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows, uint32_t n,
                       uint8_t tag, int want)
{
    val_ref old = {.tag = FMT_TAG_NULL};
    const bool held = state[0] != 0;
    if (held && (!best_get(state, &old) || old.tag != tag || (tag == FMT_TAG_FLOAT && isnan(old.u.f)))) return false;
    val_ref best = {.tag = FMT_TAG_NULL};
    if (dense_int(valid, rows, n, tag)) {
        int64_t chosen = (int64_t)values[0];
        for (uint32_t i = 1; i < n; i++) {
            int64_t value = (int64_t)values[i];
            if (want < 0 ? value < chosen : value > chosen) chosen = value;
        }
        best = (val_ref){.tag = FMT_TAG_INTEGER, .u.i = chosen};
    } else {
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t row = fixed_row(rows, i);
            if (fixed_bit(valid, row) == 0) continue;
            const val_ref value = fixed_value(tag, values[row]);
            if (tag == FMT_TAG_FLOAT && isnan(value.u.f)) return false;
            if (best.tag == FMT_TAG_NULL || fixed_rank(&value, &best) * want > 0) best = value;
        }
    }
    if (best.tag == FMT_TAG_NULL || (held && fixed_rank(&best, &old) * want <= 0)) return true;
    base_wcursor cur = {state + 1, state + BEST_BYTES};
    if (!exec_value_write(&cur, &best)) return false;
    state[0] = 1;
    return true;
}

static bool min_step_fixed(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows,
                           uint32_t n, uint8_t tag)
{
    return best_fixed(state, values, valid, rows, n, tag, -1);
}

static bool max_step_fixed(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows,
                           uint32_t n, uint8_t tag)
{
    return best_fixed(state, values, valid, rows, n, tag, 1);
}

static cn_status sparql_min_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    return best_step(ctx, state, &args[0], -1, VAL_CMP_SPARQL_VALUE);
}

static cn_status sparql_max_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    return best_step(ctx, state, &args[0], 1, VAL_CMP_SPARQL_VALUE);
}

/* Like every finalize, hands the caller a count of its own on a temp large value; the state's goes at close. */
static cn_status best_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    if (!best_get(state, out)) *out = (val_ref){.tag = FMT_TAG_NULL};
    if (out->tag != FMT_TAG_LOB_REF || !exec_lob_is_temp(&ctx->run, out)) return CN_OK;
    return exec_lob_ref(ctx->lobs, (const lob_loc *)(const void *)out->u.raw);
}

static void best_close(struct exec_ctx *ctx, uint8_t *state)
{
    val_ref old;
    if (best_get(state, &old) && old.tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, &old))
        exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)old.u.raw);
    state[0] = 0;
}

static_assert(sizeof(struct fn_out) <= SORT_COMBINE_MAX);

static void collect_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct fn_out));
}

static cn_status collect_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct fn_out *list = (struct fn_out *)(void *)state;
    if (list->ctx == nullptr) fn_out_init(list, ctx, FMT_TAG_LIST);
    return fn_is_null(&args[0]) ? CN_OK : fn_out_item(list, &args[0]);
}

static cn_status collect_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct fn_out *list = (struct fn_out *)(void *)(uint8_t *)state;
    if (list->ctx == nullptr) fn_out_init(list, ctx, FMT_TAG_LIST);
    return fn_out_keep(list, out);
}

static void collect_close(struct exec_ctx *, uint8_t *state)
{
    struct fn_out *list = (struct fn_out *)(void *)state;
    if (list->ctx != nullptr) fn_out_close(list);
}

static cn_status empty_list(struct exec_ctx *, val_ref *out)
{
    static const uint8_t body[2] = {0, 0};
    *out = (val_ref){.tag = FMT_TAG_LIST, .u.s = {body, sizeof body}};
    return CN_OK;
}

static cn_status sample_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    val_ref old;
    return best_get(state, &old) ? CN_OK : best_step(ctx, state, &args[0], 1, VAL_CMP_CYPHER);
}

static cn_status best_or_unbound(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    CN_TRY(best_finalize(ctx, state, out));
    if (out->tag == FMT_TAG_NULL) out->tag = FMT_TAG_UNBOUND;
    return CN_OK;
}

static cn_status unbound_empty(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_UNBOUND};
    return CN_OK;
}

struct concat_state {
    struct fn_out text;
    bool error;
    bool any;
};
static_assert(sizeof(struct concat_state) <= SORT_COMBINE_MAX);

static void concat_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct concat_state));
}

static cn_status concat_piece(struct concat_state *concat, const val_ref *value)
{
    struct fn_text text;
    CN_TRY(fn_lexical_text(concat->text.ctx, value, &text));
    return fn_text_copy(&concat->text, &text, 0, text.len);
}

static cn_status concat_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t n)
{
    struct concat_state *concat = (struct concat_state *)(void *)state;
    if (concat->text.ctx == nullptr) fn_out_init(&concat->text, ctx, FMT_TAG_STRING);
    uint8_t tag = fn_tag(&args[0]);
    if (concat->error || fn_is_null(&args[0])) return CN_OK;
    if (tag != FMT_TAG_STRING && tag != FMT_TAG_RDF_LITERAL) {
        concat->error = true;
        return CN_OK;
    }
    if (concat->any) {
        static const val_ref space = {.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)" ", 1}};
        const val_ref *separator = n > 1 ? &args[1] : &space;
        if (fn_tag(separator) != FMT_TAG_STRING) {
            concat->error = true;
            return CN_OK;
        }
        CN_TRY(concat_piece(concat, separator));
    }
    concat->any = true;
    return concat_piece(concat, &args[0]);
}

static cn_status concat_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct concat_state *concat = (struct concat_state *)(void *)(uint8_t *)state;
    if (concat->error) {
        *out = (val_ref){.tag = FMT_TAG_UNBOUND};
        return CN_OK;
    }
    if (concat->text.ctx == nullptr) fn_out_init(&concat->text, ctx, FMT_TAG_STRING);
    return fn_out_keep(&concat->text, out);
}

static void concat_close(struct exec_ctx *, uint8_t *state)
{
    struct concat_state *concat = (struct concat_state *)(void *)state;
    if (concat->text.ctx != nullptr) fn_out_close(&concat->text);
}

static cn_status empty_string(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_STRING, .u.s = {(const uint8_t *)"", 0}};
    return CN_OK;
}

struct dev_state {
    uint64_t count;
    struct val_xacc36 sum;
    struct val_xacc72 squares;
};

static void dev_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct dev_state));
}

static cn_status dev_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct dev_state *dev = (struct dev_state *)(void *)state;
    double value = 0;
    if (fn_is_null(&args[0])) return CN_OK;
    if (!fn_number_of(ctx, &args[0], &value)) return fn_type_error(ctx);
    val_xacc_add(&dev->sum, value);
    if (isfinite(value)) val_xacc_add_product(&dev->squares, value, value);
    dev->count++;
    return CN_OK;
}

static cn_status dev_merge(struct exec_ctx *, uint8_t *state, const uint8_t *other_bytes)
{
    struct dev_state *dev = (struct dev_state *)(void *)state;
    const struct dev_state *other = (const struct dev_state *)(const void *)other_bytes;
    dev->count += other->count;
    val_xacc_add_acc(&dev->sum, &other->sum);
    val_xacc72_add_acc(&dev->squares, &other->squares);
    return CN_OK;
}

enum : uint32_t { PEEL_MAX = 48 };

static double deviation(const struct dev_state *dev, bool sample)
{
    uint64_t n = dev->count;
    if (n == 0 || (sample && n == 1)) return 0.0;
    if (dev->sum.pinf != 0 || dev->sum.ninf != 0 || dev->sum.nan != 0) return NAN;
    struct val_xacc72 total = {0}, part = dev->squares;
    for (uint64_t bits = n; bits != 0; bits >>= 1) {
        if (bits & 1) val_xacc72_add_acc(&total, &part);
        if (bits > 1) val_xacc72_shift(&part, 1);
    }
    double pieces[PEEL_MAX];
    uint32_t n_pieces = 0;
    struct val_xacc36 rest = dev->sum;
    while (n_pieces < PEEL_MAX) {
        double piece = val_xacc_round(&rest);
        if (piece == 0) break;
        pieces[n_pieces++] = piece;
        val_xacc_add(&rest, -piece);
    }
    for (uint32_t i = 0; i < n_pieces; i++)
        for (uint32_t j = 0; j < n_pieces; j++) val_xacc_add_product(&total, -pieces[i], pieces[j]);
    double numerator = val_xacc72_round(&total);
    double variance = numerator / (double)n / (double)(sample ? n - 1 : n);
    return variance > 0 ? sqrt(variance) : 0.0;
}

static cn_status stdev_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = deviation((const struct dev_state *)(const void *)state, true)};
    return CN_OK;
}

static cn_status stdevp_finalize(struct exec_ctx *, const uint8_t *state, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_FLOAT, .u.f = deviation((const struct dev_state *)(const void *)state, false)};
    return CN_OK;
}

static cn_status zero_float(struct exec_ctx *, val_ref *out)
{
    *out = (val_ref){.tag = FMT_TAG_FLOAT};
    return CN_OK;
}

struct pct_state {
    struct fn_out list;
    double pct;
};
static_assert(sizeof(struct pct_state) <= SORT_COMBINE_MAX);

static void pct_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct pct_state));
}

static cn_status pct_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct pct_state *pct = (struct pct_state *)(void *)state;
    double value = 0;
    if (pct->list.ctx == nullptr) fn_out_init(&pct->list, ctx, FMT_TAG_LIST);
    if (!fn_is_null(&args[1])) {
        if (!fn_number_of(ctx, &args[1], &value)) return fn_type_error(ctx);
        if (!(value >= 0 && value <= 1))
            return exec_error(ctx, CN_ERR_ARGUMENT, EXEC_DETAIL_NUMBER_OUT_OF_RANGE, nullptr, 0);
        pct->pct = value;
    }
    if (fn_is_null(&args[0])) return CN_OK;
    if (!fn_number_of(ctx, &args[0], &value)) return fn_type_error(ctx);
    if (fn_tag(args) == FMT_TAG_DECIMAL)
        return fn_out_item(&pct->list, &(val_ref){.tag = FMT_TAG_FLOAT, .u.f = value});
    return fn_out_item(&pct->list, &args[0]);
}

static cn_status num_order(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, int8_t *ord)
{
    uint8_t rel = 0;
    return val_compare(left, right, VAL_CMP_CYPHER, ctx->vals, ord, &rel);
}

struct pct_pass {
    val_ref low, high, pivot, below, above;
    bool has_low, has_high, has_pivot;
    uint64_t n_below, n_equal, n_above, n_in, rng;
};

static void sample(struct pct_pass *pass, val_ref *kept, uint64_t seen, const val_ref *value)
{
    pass->rng = pass->rng * 6364136223846793005u + 1442695040888963407u;
    if ((pass->rng >> 33) % seen == 0) *kept = *value;
}

static cn_status pct_inside(struct exec_ctx *ctx, const struct pct_pass *pass, const val_ref *item, bool *inside)
{
    int8_t ord = 0;
    *inside = true;
    if (pass->has_low) CN_TRY(num_order(ctx, item, &pass->low, &ord));
    if (ord <= 0 && pass->has_low) {
        *inside = false;
        return CN_OK;
    }
    if (pass->has_high) CN_TRY(num_order(ctx, item, &pass->high, &ord));
    *inside = !pass->has_high || ord < 0;
    return CN_OK;
}

static cn_status pct_count(struct exec_ctx *ctx, const val_ref *list, struct pct_pass *pass)
{
    struct fn_iter iter;
    val_ref key, item;
    int8_t ord = 0;
    bool inside = false;
    pass->n_below = pass->n_equal = pass->n_above = pass->n_in = 0;
    cn_status status = fn_iter_open(&iter, ctx, list);
    while (status == CN_OK) {
        status = fn_iter_next(&iter, &key, &item);
        if (status != CN_OK) break;
        status = pct_inside(ctx, pass, &item, &inside);
        if (status != CN_OK) break;
        if (!inside) continue;
        if (!pass->has_pivot) {
            sample(pass, &pass->pivot, ++pass->n_in, &item);
            continue;
        }
        status = num_order(ctx, &item, &pass->pivot, &ord);
        if (status == CN_OK && ord < 0) sample(pass, &pass->below, ++pass->n_below, &item);
        if (status == CN_OK && ord > 0) sample(pass, &pass->above, ++pass->n_above, &item);
        pass->n_equal += status == CN_OK && ord == 0;
    }
    fn_iter_close(&iter);
    return status == CN_EOF ? CN_OK : status;
}

static cn_status pct_select(struct exec_ctx *ctx, const val_ref *list, uint64_t rank, val_ref *out)
{
    struct pct_pass pass = {.rng = ctx->seed | 1};
    for (;;) {
        CN_TRY(pct_count(ctx, list, &pass));
        if (!pass.has_pivot) {
            if (pass.n_in == 0) return CN_ERR_INTERNAL;
            pass.has_pivot = true;
        } else if (rank < pass.n_below) {
            pass.high = pass.pivot;
            pass.has_high = true;
            pass.pivot = pass.below;
        } else if (rank < pass.n_below + pass.n_equal) {
            *out = pass.pivot;
            return CN_OK;
        } else {
            rank -= pass.n_below + pass.n_equal;
            pass.low = pass.pivot;
            pass.has_low = true;
            pass.pivot = pass.above;
        }
    }
}

static cn_status pct_finalize(struct exec_ctx *ctx, uint8_t *state, bool cont, val_ref *out)
{
    struct pct_state *pct = (struct pct_state *)(void *)state;
    if (pct->list.ctx == nullptr || pct->list.count == 0) {
        *out = (val_ref){.tag = FMT_TAG_NULL};
        return CN_OK;
    }
    uint64_t n = pct->list.count;
    val_ref list, first, second;
    CN_TRY(fn_out_keep(&pct->list, &list));
    cn_status status = CN_OK;
    if (cont) {
        double index = pct->pct * (double)(n - 1), low = floor(index), high = ceil(index);
        double left = 0, right = 0;
        status = pct_select(ctx, &list, (uint64_t)low, &first);
        if (status == CN_OK && high > low) status = pct_select(ctx, &list, (uint64_t)high, &second);
        if (status == CN_OK) {
            (void)fn_number(&first, &left);
            if (high > low) (void)fn_number(&second, &right);
            *out = (val_ref){.tag = FMT_TAG_FLOAT,
                             .u.f = high > low ? left * (high - index) + right * (index - low) : left};
        }
    } else {
        double index = pct->pct * (double)n;
        uint64_t rank = pct->pct >= 1 || n == 1 ? n - 1 : (uint64_t)index;
        if (pct->pct < 1 && n > 1 && (double)rank == index && rank > 0) rank--;
        status = pct_select(ctx, &list, rank, out);
    }
    if (list.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)list.u.raw);
    return status;
}

static cn_status disc_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    return pct_finalize(ctx, (uint8_t *)state, false, out);
}

static cn_status cont_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    return pct_finalize(ctx, (uint8_t *)state, true, out);
}

static void pct_close(struct exec_ctx *, uint8_t *state)
{
    struct pct_state *pct = (struct pct_state *)(void *)state;
    if (pct->list.ctx != nullptr) fn_out_close(&pct->list);
}

static const struct exec_agg_vtab count_vt = {sizeof(uint64_t), count_init, count_step, count_merge, count_finalize,
                                              zero_int,         nullptr,    nullptr,    nullptr,     count_step_fixed};
static cn_status numeric_sum_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t n)
{
    uint8_t tag = fn_tag(&args[0]);
    struct sum_state *sum = (struct sum_state *)(void *)state;
    if (tag == FMT_TAG_DURATION) return sum_duration(ctx, sum, args, 1);
    if (sum->duration && !fn_is_null(args)) return fn_type_error(ctx);
    if (!fn_is_null(&args[0]) && tag != FMT_TAG_INTEGER && tag != FMT_TAG_FLOAT && tag != FMT_TAG_DECIMAL)
        return fn_type_error(ctx);
    // A decimal conversion can fail at an intermediate integer total. Replay in row order.
    if (tag == FMT_TAG_DECIMAL) ctx->serial = 1;
    return sp_step(ctx, state, args, n);
}
static cn_status cy_sum_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    const struct sp_sum *sum = (const struct sp_sum *)(const void *)state;
    return sum->decimal ? sp_finalize(ctx, state, out) : sum_finalize(ctx, state, out);
}

static bool cy_sum_fixed(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows,
                         uint32_t n, uint8_t tag)
{
    const struct sp_sum *sum = (const struct sp_sum *)(const void *)state;
    return !sum->decimal && sum_step_fixed(state, values, valid, rows, n, tag);
}

static const struct exec_agg_vtab sum_vt = {
    sizeof(struct sp_sum), sp_init, numeric_sum_step, sp_merge, cy_sum_finalize, zero_int, sp_close,
    nullptr, nullptr, cy_sum_fixed};

static cn_status gremlin_sum_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    const struct sp_sum *sum = (const struct sp_sum *)(const void *)state;
    if (sum->num.count == 0) {
        *out = (val_ref){.tag = FMT_TAG_NULL};
        return CN_OK;
    }
    return sp_finalize(ctx, state, out);
}
static const struct exec_agg_vtab gremlin_sum_vt = {sizeof(struct sp_sum),
                                                    sp_init,
                                                    numeric_sum_step,
                                                    sp_merge,
                                                    gremlin_sum_finalize,
                                                    zero_int,
                                                    sp_close,
                                                    nullptr,
                                                    nullptr,
                                                    nullptr};
static const struct exec_agg_vtab avg_vt = {sizeof(struct sum_state),
                                            sum_init,
                                            sum_step,
                                            sum_merge,
                                            avg_finalize,
                                            null_empty,
                                            nullptr,
                                            nullptr,
                                            nullptr,
                                            sum_step_fixed};
static const struct exec_agg_vtab min_vt = {BEST_BYTES, best_init,  min_step, nullptr, best_finalize,
                                            null_empty, best_close, nullptr,  nullptr, min_step_fixed};
static const struct exec_agg_vtab max_vt = {BEST_BYTES, best_init,  max_step, nullptr, best_finalize,
                                            null_empty, best_close, nullptr,  nullptr, max_step_fixed};
static const struct exec_agg_vtab assign_vt = {BEST_BYTES, best_init, assign_step, nullptr, best_finalize,
                                               null_empty, best_close, nullptr, nullptr, nullptr};
static const struct exec_agg_vtab first_vt = {BEST_BYTES, best_init, first_step, nullptr, best_finalize,
                                              null_empty, best_close, nullptr, nullptr, nullptr};
static const struct exec_agg_vtab collect_vt = {
    sizeof(struct fn_out), collect_init, collect_step, nullptr, collect_finalize, empty_list,
    collect_close,         nullptr,      nullptr,      nullptr};
static const struct exec_agg_vtab stdev_vt = {sizeof(struct dev_state),
                                              dev_init,
                                              dev_step,
                                              dev_merge,
                                              stdev_finalize,
                                              zero_float,
                                              nullptr,
                                              nullptr,
                                              nullptr,
                                              nullptr};
static const struct exec_agg_vtab stdevp_vt = {sizeof(struct dev_state),
                                               dev_init,
                                               dev_step,
                                               dev_merge,
                                               stdevp_finalize,
                                               zero_float,
                                               nullptr,
                                               nullptr,
                                               nullptr,
                                               nullptr};
static const struct exec_agg_vtab disc_vt = {sizeof(struct pct_state),
                                             pct_init,
                                             pct_step,
                                             nullptr,
                                             disc_finalize,
                                             null_empty,
                                             pct_close,
                                             nullptr,
                                             nullptr,
                                             nullptr};
static const struct exec_agg_vtab cont_vt = {sizeof(struct pct_state),
                                             pct_init,
                                             pct_step,
                                             nullptr,
                                             cont_finalize,
                                             null_empty,
                                             pct_close,
                                             nullptr,
                                             nullptr,
                                             nullptr};
static const struct exec_agg_vtab sample_vt = {BEST_BYTES,    best_init,  sample_step, nullptr, best_or_unbound,
                                               unbound_empty, best_close, nullptr,     nullptr, nullptr};
static const struct exec_agg_vtab concat_vt = {sizeof(struct concat_state),
                                               concat_init,
                                               concat_step,
                                               nullptr,
                                               concat_finalize,
                                               empty_string,
                                               concat_close,
                                               nullptr,
                                               nullptr,
                                               nullptr};

static const struct exec_agg_vtab sp_sum_vt = {
    sizeof(struct sp_sum), sp_init, sp_step, sp_merge, sp_finalize, zero_int, sp_close, nullptr, nullptr, nullptr};
static const struct exec_agg_vtab sp_avg_vt = {
    sizeof(struct sp_sum), sp_init, sp_step, sp_merge, sp_avg_finalize, zero_int, sp_close, nullptr, nullptr, nullptr};
static const struct exec_agg_vtab sp_min_vt = {BEST_BYTES,    best_init,  sparql_min_step, nullptr, best_or_unbound,
                                               unbound_empty, best_close, nullptr,         nullptr, nullptr};
static const struct exec_agg_vtab sp_max_vt = {BEST_BYTES,    best_init,  sparql_max_step, nullptr, best_or_unbound,
                                               unbound_empty, best_close, nullptr,         nullptr, nullptr};

static cn_status gremlin_count_step(struct exec_ctx *, uint8_t *state, const val_ref *, uint32_t)
{
    uint64_t count = 0;
    memcpy(&count, state, sizeof count);
    count++;
    memcpy(state, &count, sizeof count);
    return CN_OK;
}

/* The sum of the row counts an operator below gives in place of its rows: what a count over those rows would be. */
static cn_status row_sum_step(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t n)
{
    uint64_t count = 0;
    memcpy(&count, state, sizeof count);
    if (n == 1 && args[0].tag == FMT_TAG_INTEGER) count += (uint64_t)args[0].u.i;
    memcpy(state, &count, sizeof count);
    return CN_OK;
}

static cn_status fold_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct fn_out *list = (struct fn_out *)(void *)state;
    if (list->ctx == nullptr) fn_out_init(list, ctx, FMT_TAG_LIST);
    return fn_out_item(list, &args[0]);
}

static cn_status fold_by_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t n)
{
    if (args[0].tag == FMT_TAG_NULL) return CN_OK; // a by() that yields nothing for the traverser
    return fold_step(ctx, state, args, n);
}

static const struct exec_agg_vtab gremlin_count_vt = {
    sizeof(uint64_t), count_init, gremlin_count_step, count_merge, count_finalize, zero_int, nullptr, nullptr,
    nullptr,          nullptr};
static const struct exec_agg_vtab row_sum_vt = {sizeof(uint64_t), count_init, row_sum_step, count_merge, count_finalize,
                                                zero_int,         nullptr,    nullptr,      nullptr,     nullptr};
static const struct exec_agg_vtab fold_vt = {
    sizeof(struct fn_out), collect_init, fold_step, nullptr, collect_finalize, empty_list,
    collect_close,         nullptr,      nullptr,   nullptr};
static const struct exec_agg_vtab fold_by_vt = {
    sizeof(struct fn_out), collect_init, fold_by_step, nullptr, collect_finalize, empty_list,
    collect_close,         nullptr,      nullptr,      nullptr};

/* tail(value, n): every value is kept in order, and finalize copies the last n into result. */
struct tail_state {
    struct fn_out list;
    struct fn_out result;
    uint64_t want;
};
static_assert(sizeof(struct tail_state) <= SORT_COMBINE_MAX);

static void tail_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct tail_state));
}

static cn_status tail_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct tail_state *tail = (struct tail_state *)(void *)state;
    if (args[1].tag != FMT_TAG_INTEGER) return fn_type_error(ctx);
    if (args[1].u.i < 0) return fn_value_error(ctx);
    tail->want = (uint64_t)args[1].u.i;
    if (tail->list.ctx == nullptr) fn_out_init(&tail->list, ctx, FMT_TAG_LIST);
    return fn_out_item(&tail->list, &args[0]);
}

static cn_status tail_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    struct tail_state *tail = (struct tail_state *)(void *)(uint8_t *)state;
    if (tail->list.ctx == nullptr) fn_out_init(&tail->list, ctx, FMT_TAG_LIST);
    fn_out_init(&tail->result, ctx, FMT_TAG_LIST);
    uint64_t skip = tail->list.count > tail->want ? tail->list.count - tail->want : 0;
    val_ref list = {.tag = FMT_TAG_NULL};
    cn_status status = fn_out_keep(&tail->list, &list);
    struct fn_iter iter = {0};
    val_ref key, item;
    if (status == CN_OK) status = fn_iter_open(&iter, ctx, &list);
    for (uint64_t i = 0; status == CN_OK && (status = fn_iter_next(&iter, &key, &item)) == CN_OK; i++) {
        if (i >= skip) status = fn_out_item(&tail->result, &item);
        if (item.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)item.u.raw);
    }
    fn_iter_close(&iter);
    if (list.tag == FMT_TAG_LOB_REF) exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)list.u.raw);
    if (status != CN_OK && status != CN_EOF) {
        fn_out_close(&tail->result);
        return status;
    }
    return fn_out_keep(&tail->result, out);
}

static void tail_close(struct exec_ctx *, uint8_t *state)
{
    struct tail_state *tail = (struct tail_state *)(void *)state;
    fn_out_close(&tail->list);
    fn_out_close(&tail->result);
}

/* group(key, value): every pair is kept in order, and finalize writes one map of key to value. */
struct group_state {
    struct fn_out pairs; /* key, value, key, value, ... */
    struct fn_out map;
};
static_assert(sizeof(struct group_state) <= SORT_COMBINE_MAX);

static void group_init(struct exec_ctx *, uint8_t *state)
{
    memset(state, 0, sizeof(struct group_state));
}

static cn_status group_step(struct exec_ctx *ctx, uint8_t *state, const val_ref *args, uint32_t)
{
    struct group_state *group = (struct group_state *)(void *)state;
    // A key whose reduction gave nothing (a sum of no values) is no group.
    if (args[1].tag == FMT_TAG_NULL) return CN_OK;
    if (group->pairs.ctx == nullptr) fn_out_init(&group->pairs, ctx, FMT_TAG_LIST);
    CN_TRY(fn_out_item(&group->pairs, &args[0]));
    return fn_out_item(&group->pairs, &args[1]);
}

/* The order of the map's keys: the same insertion sort exec_value_map runs, in an area the aggregate owns. */
static cn_status group_key_order(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, int8_t *ord)
{
    uint8_t rel = 0;
    return val_compare(left, right, VAL_CMP_GREMLIN, ctx->vals, ord, &rel);
}

/* A key of any length, as exec_value_map writes it: its LEB128 length, then its bytes. */
static cn_status group_key_add(struct fn_out *map, struct exec_ctx *ctx, const val_ref *key)
{
    if (map->tag == FMT_TAG_VALUE_MAP) return fn_out_item(map, key);
    if (key->tag == FMT_TAG_STRING) return fn_out_key(map, key->u.s.ptr, key->u.s.len);
    struct val_reader reader;
    uint8_t window[512];
    base_wcursor cur = {window, window + 10};
    uint32_t got = 0;
    cn_status status = val_reader_open(&reader, key, &ctx->run);
    if (status == CN_OK && !base_wr_leb128(&cur, reader.len)) status = CN_ERR_INTERNAL;
    if (status == CN_OK) status = fn_out_add(map, window, (uint64_t)(cur.p - window));
    while (status == CN_OK && (status = val_reader_read(&reader, window, sizeof window, &got)) == CN_OK)
        status = fn_out_add(map, window, got);
    return status == CN_EOF ? CN_OK : status;
}

enum : uint32_t {
    GROUP_CHUNK = 16,  /* pairs sorted in the scratch slab at a time */
    GROUP_LEVELS = 48, /* level k holds the map of GROUP_CHUNK << k pairs */
    GROUP_ROOM = 2 * GROUP_CHUNK * (FMT_INLINE_VALUE_MAX + 16),
};

/* Finalize's working set in a private slab: one chunk of pairs, their items' bytes copied out of the
 * reader's room, and the map of each level. */
struct group_work {
    val_ref flat[2 * GROUP_CHUNK];
    val_ref levels[GROUP_LEVELS];
    uint8_t room[GROUP_ROOM];
};
static_assert(sizeof(struct group_work) <= MEM_SLAB_BYTES);

static void group_drop(struct exec_ctx *ctx, const val_ref *value)
{
    if (value->tag == FMT_TAG_LOB_REF && exec_lob_is_temp(&ctx->run, value))
        exec_lob_unref(ctx->lobs, (const lob_loc *)(const void *)value->u.raw);
}

/* The map group->map built, as a counted temp large value that outlives the next use of group->map. */
static cn_status group_map_take(struct exec_ctx *ctx, struct group_state *group, val_ref *out)
{
    val_ref map;
    cn_status status = fn_out_keep(&group->map, &map);
    if (status != CN_OK) {
        fn_out_close(&group->map);
        return status;
    }
    if (map.tag == FMT_TAG_LOB_REF) {
        *out = map;
        return CN_OK;
    }
    status = exec_lob_spill(ctx, &map, out);
    fn_out_close(&group->map);
    return status;
}

/* The union of two maps in key order, upper's value for a key both hold; exec_value_map_join, kept in the state. */
static cn_status group_join(struct exec_ctx *ctx, struct group_state *group, const val_ref *lower, const val_ref *upper,
                            val_ref *out)
{
    struct fn_iter iters[2];
    val_ref keys[2], values[2];
    cn_status ends[2] = {CN_EOF, CN_EOF};
    CN_TRY(fn_iter_open(&iters[0], ctx, lower));
    cn_status status = fn_iter_open(&iters[1], ctx, upper);
    if (status != CN_OK) {
        fn_iter_close(&iters[0]);
        return status;
    }
    bool strings = fn_tag(lower) == FMT_TAG_MAP && fn_tag(upper) == FMT_TAG_MAP;
    fn_out_init(&group->map, ctx, strings ? FMT_TAG_MAP : FMT_TAG_VALUE_MAP);
    for (int side = 0; side < 2 && status == CN_OK; side++) {
        ends[side] = fn_iter_next(&iters[side], &keys[side], &values[side]);
        if (ends[side] != CN_EOF) status = ends[side];
    }
    while (status == CN_OK && (ends[0] == CN_OK || ends[1] == CN_OK)) {
        int8_t ord = ends[0] != CN_OK ? 1 : -1;
        if (ends[0] == CN_OK && ends[1] == CN_OK) status = group_key_order(ctx, &keys[0], &keys[1], &ord);
        const int side = ord >= 0;
        if (status == CN_OK) status = group_key_add(&group->map, ctx, &keys[side]);
        if (status == CN_OK) status = fn_out_item(&group->map, &values[side]);
        for (int step = 0; step < 2 && status == CN_OK; step++) {
            if (step != side && ord != 0) continue;
            group_drop(ctx, &keys[step]);
            group_drop(ctx, &values[step]);
            ends[step] = fn_iter_next(&iters[step], &keys[step], &values[step]);
            if (ends[step] != CN_EOF) status = ends[step];
        }
    }
    fn_iter_close(&iters[0]);
    fn_iter_close(&iters[1]);
    if (status == CN_OK) return group_map_take(ctx, group, out);
    fn_out_close(&group->map);
    return status;
}

/* The map of the n pairs in flat, sorted stably by key, the last value of a key kept. */
static cn_status group_chunk(struct exec_ctx *ctx, struct group_state *group, val_ref *flat, uint32_t n)
{
    cn_status status = CN_OK;
    int8_t ord = 0;
    for (uint32_t i = 1; status == CN_OK && i < n; i++)
        for (uint32_t at = i; status == CN_OK && at > 0; at--) {
            status = group_key_order(ctx, &flat[2 * (at - 1)], &flat[2 * at], &ord);
            if (status != CN_OK || ord <= 0) break;
            const val_ref swap[2] = {flat[2 * at], flat[2 * at + 1]};
            flat[2 * at] = flat[2 * (at - 1)];
            flat[2 * at + 1] = flat[2 * (at - 1) + 1];
            flat[2 * (at - 1)] = swap[0];
            flat[2 * (at - 1) + 1] = swap[1];
        }
    uint8_t tag = FMT_TAG_MAP;
    for (uint32_t i = 0; i < n; i++)
        if (fn_tag(&flat[2 * i]) != FMT_TAG_STRING) tag = FMT_TAG_VALUE_MAP;
    fn_out_init(&group->map, ctx, tag);
    for (uint32_t i = 0; status == CN_OK && i < n; i++) {
        if (i + 1 < n) {
            status = group_key_order(ctx, &flat[2 * i], &flat[2 * (i + 1)], &ord);
            if (status != CN_OK || ord == 0) continue;
        }
        status = group_key_add(&group->map, ctx, &flat[2 * i]);
        if (status == CN_OK) status = fn_out_item(&group->map, &flat[2 * i + 1]);
    }
    if (status != CN_OK) fn_out_close(&group->map);
    return status;
}

/* Folds a chunk's map into the levels as a binary counter: a level that holds a map takes the newer one as the upper
 * side of their join and carries the result up, so every pair goes through one join per level. */
static cn_status group_carry(struct exec_ctx *ctx, struct group_state *group, struct group_work *work, val_ref map)
{
    for (uint32_t k = 0; k < GROUP_LEVELS; k++) {
        if (work->levels[k].tag == FMT_TAG_NULL) {
            work->levels[k] = map;
            return CN_OK;
        }
        val_ref joined;
        cn_status status = group_join(ctx, group, &work->levels[k], &map, &joined);
        group_drop(ctx, &work->levels[k]);
        group_drop(ctx, &map);
        work->levels[k] = (val_ref){.tag = FMT_TAG_NULL};
        CN_TRY(status);
        map = joined;
    }
    return CN_ERR_INTERNAL; /* 16 << 48 pairs */
}

/* exec_value_map's result is built with fn_out_end, which needs an expression's byte area; an aggregate has none, so
 * the map is kept in the state instead. The pairs are read in order, GROUP_CHUNK at a time, with each item copied out
 * of the reader's room; each chunk's map goes into the levels, and the levels are joined from the oldest at the end. */
static cn_status group_finish(struct exec_ctx *ctx, const uint8_t *state, val_ref *out, struct group_work *work)
{
    struct group_state *group = (struct group_state *)(void *)(uint8_t *)state;
    if (group->pairs.ctx == nullptr) fn_out_init(&group->pairs, ctx, FMT_TAG_LIST);
    for (uint32_t k = 0; k < GROUP_LEVELS; k++) work->levels[k] = (val_ref){.tag = FMT_TAG_NULL};
    val_ref list = {.tag = FMT_TAG_NULL};
    cn_status status = fn_out_keep(&group->pairs, &list);
    struct fn_iter iter = {0};
    if (status == CN_OK) status = fn_iter_open(&iter, ctx, &list);
    bool small = !group->pairs.large && group->pairs.count < 2 * GROUP_CHUNK, more = status == CN_OK;
    while (status == CN_OK && more) {
        uint32_t filled = 0;
        base_wcursor room = {work->room, work->room + GROUP_ROOM};
        while (status == CN_OK && filled < 2 * GROUP_CHUNK) {
            val_ref key, item;
            status = fn_iter_next(&iter, &key, &item);
            if (status != CN_OK) break;
            uint8_t *at = room.p;
            base_cursor copy = {at, at};
            if (!exec_value_write(&room, &item)) status = CN_ERR_INTERNAL;
            copy.end = room.p;
            if (status == CN_OK && !exec_value_read(&copy, &work->flat[filled])) status = CN_ERR_INTERNAL;
            if (status == CN_OK) filled++;
        }
        if (status == CN_EOF) {
            status = CN_OK;
            more = false;
        }
        const uint32_t n = filled / 2;
        if (status == CN_OK && (n > 0 || small)) status = group_chunk(ctx, group, work->flat, n);
        if (status == CN_OK && !small && n > 0) {
            val_ref map;
            status = group_map_take(ctx, group, &map);
            if (status == CN_OK) status = group_carry(ctx, group, work, map);
        }
        for (uint32_t i = 0; i < filled; i++) group_drop(ctx, &work->flat[i]);
    }
    fn_iter_close(&iter);
    group_drop(ctx, &list);
    if (small || status != CN_OK) {
        for (uint32_t k = 0; k < GROUP_LEVELS; k++) group_drop(ctx, &work->levels[k]);
        return status == CN_OK ? fn_out_keep(&group->map, out) : status;
    }
    val_ref acc = {.tag = FMT_TAG_NULL};
    for (uint32_t k = GROUP_LEVELS; k-- > 0;) {
        if (work->levels[k].tag == FMT_TAG_NULL) continue;
        if (acc.tag == FMT_TAG_NULL) {
            acc = work->levels[k];
            continue;
        }
        val_ref joined = acc;
        if (status == CN_OK) status = group_join(ctx, group, &acc, &work->levels[k], &joined);
        if (status == CN_OK) group_drop(ctx, &acc);
        group_drop(ctx, &work->levels[k]);
        acc = joined;
    }
    if (status != CN_OK) {
        group_drop(ctx, &acc);
        return status;
    }
    *out = acc;
    return CN_OK;
}

static cn_status group_finalize(struct exec_ctx *ctx, const uint8_t *state, val_ref *out)
{
    // cap() and tree() finalize groups while the surrounding expression's stack is live.
    mem_slab slab;
    CN_TRY(mem_slab_get(ctx->run.runtime, ctx->run.account, &slab));
    cn_status status = group_finish(ctx, state, out, slab.ptr);
    mem_slab_put(ctx->run.runtime, ctx->run.account, slab);
    return status;
}

static cn_status group_empty(struct exec_ctx *, val_ref *out)
{
    static const uint8_t body[2] = {0, 0};
    *out = (val_ref){.tag = FMT_TAG_MAP, .u.s = {body, sizeof body}};
    return CN_OK;
}

static void group_close(struct exec_ctx *, uint8_t *state)
{
    struct group_state *group = (struct group_state *)(void *)state;
    fn_out_close(&group->pairs);
    fn_out_close(&group->map);
}

static const struct exec_agg_vtab tail_vt = {sizeof(struct tail_state),
                                             tail_init,
                                             tail_step,
                                             nullptr,
                                             tail_finalize,
                                             empty_list,
                                             tail_close,
                                             nullptr,
                                             nullptr,
                                             nullptr};
static const struct exec_agg_vtab group_vt = {sizeof(struct group_state),
                                              group_init,
                                              group_step,
                                              nullptr,
                                              group_finalize,
                                              group_empty,
                                              group_close,
                                              nullptr,
                                              nullptr,
                                              nullptr};

#define LAGG(langs_, fname, vt, lo, hi, kind_, arg0, result)                                                           \
    {.name = (fname),                                                                                                  \
     .impl = &(vt),                                                                                                    \
     .name_len = sizeof(fname) - 1,                                                                                    \
     .langs = (langs_),                                                                                                \
     .arg_types = {(arg0), (arg0)},                                                                                    \
     .result_types = (result),                                                                                         \
     .argc_min = (lo),                                                                                                 \
     .argc_max = (hi),                                                                                                 \
     .kind = (kind_),                                                                                                  \
     .error_rule = FUNC_ERR_ON_ARGUMENT,                                                                               \
     .flags = FUNC_DETERMINISTIC}

#define AGG(...) LAGG(CY, __VA_ARGS__)

static const struct func_entry rows[] = {
    AGG("count", count_vt, 0, 1, FUNC_AGGREGATE, T_ANY, 1u << FMT_TAG_INTEGER),
    AGG("sum", sum_vt, 1, 1, FUNC_AGGREGATE, T_NUM | T_DURATION, T_NUM | T_DURATION),
    AGG("avg", avg_vt, 1, 1, FUNC_AGGREGATE, T_NUM | T_DURATION, T_DURATION | 1u << FMT_TAG_FLOAT | 1u << FMT_TAG_NULL),
    AGG("min", min_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    AGG("max", max_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    AGG("collect", collect_vt, 1, 1, FUNC_AGGREGATE_COLLECTING, T_ANY, 1u << FMT_TAG_LIST),
    AGG("stDev", stdev_vt, 1, 1, FUNC_AGGREGATE, T_NUM, 1u << FMT_TAG_FLOAT),
    AGG("stDevP", stdevp_vt, 1, 1, FUNC_AGGREGATE, T_NUM, 1u << FMT_TAG_FLOAT),
    AGG("percentileDisc", disc_vt, 2, 2, FUNC_AGGREGATE_COLLECTING, T_NUM, T_NUM | 1u << FMT_TAG_NULL),
    AGG("percentileCont", cont_vt, 2, 2, FUNC_AGGREGATE_COLLECTING, T_NUM, 1u << FMT_TAG_FLOAT | 1u << FMT_TAG_NULL),
    AGG("percentile_disc", disc_vt, 2, 2, FUNC_AGGREGATE_COLLECTING, T_NUM, T_NUM | 1u << FMT_TAG_NULL),
    AGG("percentile_cont", cont_vt, 2, 2, FUNC_AGGREGATE_COLLECTING, T_NUM, 1u << FMT_TAG_FLOAT | 1u << FMT_TAG_NULL),
    LAGG(SP, "SAMPLE", sample_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(SP, "GROUP_CONCAT", concat_vt, 1, 2, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(SP, "COUNT", count_vt, 0, 1, FUNC_AGGREGATE, T_ANY, 1u << FMT_TAG_INTEGER),
    LAGG(SP, "SUM", sp_sum_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(SP, "MIN", sp_min_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(SP, "MAX", sp_max_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(SP, "AVG", sp_avg_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(GR, "count", gremlin_count_vt, 1, 1, FUNC_AGGREGATE, T_ANY, 1u << FMT_TAG_INTEGER),
    LAGG(GR, "sum", gremlin_sum_vt, 1, 1, FUNC_AGGREGATE, T_NUM, T_NUM),
    LAGG(GR, "mean", avg_vt, 1, 1, FUNC_AGGREGATE, T_NUM, 1u << FMT_TAG_FLOAT | 1u << FMT_TAG_NULL),
    LAGG(GR, "min", min_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(GR, "max", max_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(GR, "fold", fold_vt, 1, 1, FUNC_AGGREGATE_COLLECTING, T_ANY, 1u << FMT_TAG_LIST),
    LAGG(GR, "fold:by", fold_by_vt, 1, 1, FUNC_AGGREGATE_COLLECTING, T_ANY, 1u << FMT_TAG_LIST),
    LAGG(GR, "tail", tail_vt, 2, 2, FUNC_AGGREGATE_COLLECTING, T_ANY, 1u << FMT_TAG_LIST),
    LAGG(GR, "group", group_vt, 2, 2, FUNC_AGGREGATE_COLLECTING, T_ANY, 1u << FMT_TAG_MAP | 1u << FMT_TAG_VALUE_MAP),
    LAGG(GR, "assign", assign_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    LAGG(GR, "first", first_vt, 1, 1, FUNC_AGGREGATE, T_ANY, T_ANY),
    /* No language names it: the optimizer puts it over an operator that gives row counts. */
    LAGG(0, "row count sum", row_sum_vt, 1, 1, FUNC_AGGREGATE, 1u << FMT_TAG_INTEGER, 1u << FMT_TAG_INTEGER),
};

enum exec_reduction exec_reduction_of(const struct exec_agg_vtab *vt)
{
    if (vt == &count_vt) return REDUCE_COUNT;
    if (vt == &sum_vt) return REDUCE_SUM;
    if (vt == &avg_vt) return REDUCE_AVG;
    if (vt == &min_vt) return REDUCE_MIN;
    if (vt == &max_vt) return REDUCE_MAX;
    return REDUCE_NONE;
}

bool exec_sum_ints(uint8_t *state, __int128 total, uint32_t count)
{
    struct sum_state *sum = (struct sum_state *)(void *)state;
    if (sum->duration) return false;
    uint64_t low = sum->lo + (uint64_t)total;
    sum->hi += (int64_t)(total >> 64) + (low < sum->lo);
    sum->lo = low;
    sum->count += count;
    return true;
}

/* One signed lane per 64-bit limb of the exact accumulator. A 53-bit significand shifted by at most
 * 63 bits and summed over at most 1024 rows fits in 126 bits. Carry only once per batch. */
bool exec_reduce_dense(uint8_t **states, const uint64_t *values, uint32_t n, uint8_t tag)
{
    static_assert(EXEC_BATCH_ROWS_MAX <= 1024);
    if ((states[REDUCE_SUM] && ((struct sum_state *)(void *)states[REDUCE_SUM])->duration) ||
        (states[REDUCE_AVG] && ((struct sum_state *)(void *)states[REDUCE_AVG])->duration)) return false;
    if (states[REDUCE_SUM] && ((struct sp_sum *)(void *)states[REDUCE_SUM])->decimal) return false;
    for (unsigned k = REDUCE_MIN; k <= REDUCE_MAX; k++) {
        val_ref old;
        if (states[k] && states[k][0] && (!best_get(states[k], &old) || old.tag != tag ||
                                         (tag == FMT_TAG_FLOAT && isnan(old.u.f)))) return false;
    }
    uint64_t lo = values[0], hi = lo;
    __int128 total = 0;
    struct val_xacc36 acc = {0};
    if (tag == FMT_TAG_INTEGER) {
        for (uint32_t i = 0; i < n; i++) {
            int64_t value = (int64_t)values[i];
            total += value;
            if (value < (int64_t)lo) lo = values[i];
            if (value > (int64_t)hi) hi = values[i];
        }
    } else {
        __int128 lanes[VAL_XACC36_LIMBS] = {0};
        double low, high;
        memcpy(&low, &lo, 8);
        high = low;
        uint32_t at = 0;
#ifdef __SSE2__
        __m128d least = _mm_set1_pd(low), most = least;
        for (; at + 2 <= n; at += 2) {
            const __m128d pair = _mm_loadu_pd((const double *)(const void *)(values + at));
            least = _mm_min_pd(pair, least);
            most = _mm_max_pd(pair, most);
        }
        low = _mm_cvtsd_f64(_mm_min_pd(least, _mm_unpackhi_pd(least, least)));
        high = _mm_cvtsd_f64(_mm_max_pd(most, _mm_unpackhi_pd(most, most)));
#endif
        for (; at < n; at++) {
            double value;
            memcpy(&value, &values[at], 8);
            low = value < low ? value : low;
            high = value > high ? value : high;
        }
        // Equal values differ in bits only as zeros: the smallest takes +0 if any, the largest -0 if any. A NaN or an
        // infinity is refused below.
        memcpy(&lo, &low, 8);
        memcpy(&hi, &high, 8);
        for (uint32_t k = 0; (low == 0 || high == 0) && k < n; k++) {
            double value;
            memcpy(&value, &values[k], 8);
            if (value == low && values[k] < lo) lo = values[k];
            if (value == high && values[k] > hi) hi = values[k];
        }
        uint32_t most_bit = (uint32_t)(((fabs(low) > fabs(high) ? lo : hi) >> 52) & 2047u);
        most_bit = most_bit ? most_bit - 1 : 0;
        // Values within 10 binary orders of the largest: each significand moved up to its place above the window's
        // floor fits 63 bits, and the sums of their high and low 32-bit halves over a batch each fit an int64. The
        // rarer smaller ones go to the limbs one by one.
        const uint32_t floor = most_bit > 10 ? most_bit - 10 : 0;
        int64_t upper = 0, lower = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t bits = values[i], sign = 0 - (bits >> 63);
            const uint32_t exponent = (uint32_t)(bits >> 52) & 2047u, bit = exponent ? exponent - 1 : 0;
            const uint64_t mantissa = (bits & ((1ull << 52) - 1)) | (uint64_t)(exponent != 0) << 52;
            if (exponent == 2047) return false;
            if (bit < floor) {
                const __int128 term = (__int128)mantissa << (bit % 64);
                lanes[bit / 64] += sign ? -term : term;
                continue;
            }
            const int64_t term = (int64_t)(((mantissa << (bit - floor)) ^ sign) - sign);
            upper += term >> 32;
            lower += term & 0xFFFFFFFF;
        }
        // The window's sum goes in 32-bit pieces, so no limb takes more than 96 bits from it.
        const __int128 sum = ((__int128)upper << 32) + lower;
        for (uint32_t c = 0; c < 3; c++) {
            const int64_t piece = c == 2 ? (int64_t)(sum >> 64) : (int64_t)((uint64_t)(sum >> (32 * c)) & 0xFFFFFFFF);
            lanes[(floor + 32 * c) / 64] += (__int128)piece << ((floor + 32 * c) % 64);
        }
        __int128 carry = 0;
        for (uint32_t i = 0; i < VAL_XACC36_LIMBS; i++) {
            carry += lanes[i];
            acc.limb[i] = (int64_t)carry;
            carry >>= 64;
        }
    }
    for (unsigned k = REDUCE_SUM; k <= REDUCE_AVG; k++) {
        if (!states[k]) continue;
        if (tag == FMT_TAG_INTEGER) exec_sum_ints(states[k], total, n);
        else {
            struct sum_state *sum = (struct sum_state *)(void *)states[k];
            val_xacc_add_acc(&sum->acc, &acc);
            sum->floats = 1;
            sum->count += n;
        }
    }
    if (states[REDUCE_COUNT]) *(uint64_t *)(void *)states[REDUCE_COUNT] += n;
    const uint64_t valid = 1;
    if (states[REDUCE_MIN]) (void)best_fixed(states[REDUCE_MIN], &lo, &valid, nullptr, 1, tag, -1);
    if (states[REDUCE_MAX]) (void)best_fixed(states[REDUCE_MAX], &hi, &valid, nullptr, 1, tag, 1);
    return true;
}

bool exec_agg_integer_sum(const struct func_entry *entry)
{
    return entry->impl == &sum_vt;
}

uint8_t exec_agg_counts(const struct func_entry *entry)
{
    if (entry->impl == &gremlin_count_vt) return EXEC_COUNTS_ROWS;
    return entry->impl == &count_vt ? EXEC_COUNTS_VALUES : 0;
}

bool exec_agg_chooses(const struct exec_agg_vtab *vtab)
{
    return vtab == &min_vt || vtab == &max_vt || vtab == &sp_min_vt || vtab == &sp_max_vt;
}

const struct func_entry *exec_agg_row_sum(void)
{
    return &rows[sizeof rows / sizeof rows[0] - 1];
}

const struct func_entry *exec_agg_core_rows(uint32_t *n)
{
    *n = sizeof rows / sizeof rows[0];
    return rows;
}
