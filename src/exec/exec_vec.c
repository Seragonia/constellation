#include "exec_internal.h"

#include <math.h>

enum : uint8_t { VPROG_NULL = 1, VPROG_INT, VPROG_FLOAT, VPROG_BOOL };

enum : uint64_t { VPROG_EXACT_INT = 1ull << 53 };

/* Booleans keep their lanes in truth and known; valid is the same as known for them. */
struct vreg {
    uint64_t num[EXEC_VPROG_CHUNK];
    uint64_t valid, truth, known;
    uint8_t type;
};

static inline double as_real(uint64_t bits)
{
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static inline uint64_t real_bits(double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static inline uint32_t row_at(const uint16_t *rows, uint32_t first, uint32_t i)
{
    return rows == nullptr ? first + i : (uint32_t)rows[first + i];
}

static bool is_number(uint8_t type)
{
    return type == VPROG_INT || type == VPROG_FLOAT;
}

static uint8_t const_type(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_INTEGER: return VPROG_INT;
    case FMT_TAG_FLOAT: return VPROG_FLOAT;
    case FMT_TAG_TRUE:
    case FMT_TAG_FALSE: return VPROG_BOOL;
    default: return VPROG_NULL;
    }
}

static uint8_t column_type(const struct exec_batch *batch, uint32_t col)
{
    if (exec_col_kind_of(batch, col) != EXEC_COL_FIXED8) return 0;
    const uint8_t flags = exec_col_flags_of(batch, col);
    if (flags == (FMT_TAG_INTEGER << EXEC_COL_TAG_SHIFT)) return VPROG_INT;
    if (flags == (FMT_TAG_FLOAT << EXEC_COL_TAG_SHIFT)) return VPROG_FLOAT;
    if (flags == (FMT_TAG_TRUE << EXEC_COL_TAG_SHIFT)) return VPROG_BOOL;
    return 0;
}

static bool is_node_column(const struct exec_batch *batch, uint32_t col)
{
    return exec_col_kind_of(batch, col) == EXEC_COL_NODE && exec_col_flags_of(batch, col) == 0;
}

static uint32_t pops_of(const struct exec_vstep *step)
{
    switch (step->kind) {
    case PLAN_EXPR_COMPARE: return 2;
    case PLAN_EXPR_ARITH: return step->op == PLAN_ARITH_NEG ? 1 : 2;
    case PLAN_EXPR_AND:
    case PLAN_EXPR_OR: return step->argc;
    case PLAN_EXPR_NOT:
    case PLAN_EXPR_IS_NULL: return 1;
    default: return 0;
    }
}

/* A null operand makes the result null before the other operand is looked at, as in the row interpreter. */
static uint8_t operand_type(const struct exec_vstep *step, const uint8_t *args, uint32_t argc)
{
    switch (step->kind) {
    case PLAN_EXPR_COMPARE:
        if (args[0] == VPROG_NULL || args[1] == VPROG_NULL) return VPROG_NULL;
        if (args[0] == VPROG_BOOL || args[1] == VPROG_BOOL) return args[0] == args[1] ? VPROG_BOOL : 0;
        return is_number(args[0]) && is_number(args[1]) ? VPROG_BOOL : 0;
    case PLAN_EXPR_ARITH:
        if (step->op == PLAN_ARITH_NEG) return args[0] == VPROG_BOOL ? 0 : args[0];
        if (args[0] == VPROG_NULL || args[1] == VPROG_NULL) return VPROG_NULL;
        if (args[0] == VPROG_INT && args[1] == VPROG_INT) return VPROG_INT;
        return is_number(args[0]) && is_number(args[1]) ? VPROG_FLOAT : 0;
    case PLAN_EXPR_AND:
    case PLAN_EXPR_OR: {
        uint8_t type = VPROG_NULL;
        for (uint32_t i = 0; i < argc; i++) {
            if (args[i] == VPROG_BOOL)
                type = VPROG_BOOL;
            else if (args[i] != VPROG_NULL)
                return 0;
        }
        return type;
    }
    case PLAN_EXPR_NOT: return args[0] == VPROG_BOOL || args[0] == VPROG_NULL ? args[0] : 0;
    default: return VPROG_BOOL;
    }
}

static uint8_t resolve(const struct exec_vprog *prog, const struct exec_batch *batch, uint8_t *res)
{
    uint8_t stack[EXEC_VPROG_DEPTH];
    uint32_t sp = 0;
    for (uint32_t pc = 0; pc < prog->n; pc++) {
        const struct exec_vstep *step = &prog->step[pc];
        const uint32_t pops = pops_of(step);
        uint8_t type = 0;
        switch (step->kind) {
        case PLAN_EXPR_COLUMN: type = column_type(batch, step->col); break;
        case PLAN_EXPR_CALL: type = is_node_column(batch, step->col) ? VPROG_INT : 0; break;
        case PLAN_EXPR_CONST: type = const_type(step->tag); break;
        default: type = operand_type(step, &stack[sp - pops], pops); break;
        }
        if (type == 0) return 0;
        sp -= pops;
        stack[sp++] = type;
        res[pc] = type;
    }
    return sp == 1 ? stack[0] : 0;
}

static void set_null(struct vreg *reg)
{
    reg->valid = reg->known = reg->truth = 0;
    reg->type = VPROG_NULL;
}

static void load_const(const struct exec_vstep *step, uint8_t type, uint64_t lanes, struct vreg *reg)
{
    reg->type = type;
    reg->valid = reg->known = type == VPROG_NULL ? 0 : lanes;
    reg->truth = step->tag == FMT_TAG_TRUE ? lanes : 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++) reg->num[i] = step->bits;
}

static void load_column(struct exec_batch *batch, const struct exec_vstep *step, const uint16_t *rows, uint32_t first,
                        uint32_t m, uint64_t lanes, uint8_t type, struct vreg *reg)
{
    uint64_t *num = reg->num;
    if (step->kind == PLAN_EXPR_CALL) {
        const struct exec_node *nodes = exec_col_node(batch, step->col);
        for (uint32_t i = 0; i < m; i++) num[i] = nodes[row_at(rows, first, i)].id;
    } else {
        const uint64_t *values = exec_col_fixed(batch, step->col);
        for (uint32_t i = 0; i < m; i++) num[i] = values[row_at(rows, first, i)];
    }
    for (uint32_t i = m; i < EXEC_VPROG_CHUNK; i++) num[i] = 0;
    const uint64_t *bits = exec_col_valid(batch, step->col);
    uint64_t valid = 0;
    if (rows == nullptr) {
        valid = bits[first / EXEC_VPROG_CHUNK] & lanes;
    } else {
        for (uint32_t i = 0; i < m; i++) {
            const uint32_t row = row_at(rows, first, i);
            valid |= ((bits[row / 64] >> (row % 64)) & 1u) << i;
        }
    }
    uint64_t truth = 0;
    if (type == VPROG_BOOL) {
        for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++) truth |= (uint64_t)(num[i] != 0) << i;
    }
    reg->type = type;
    reg->valid = reg->known = valid;
    reg->truth = truth & valid;
}

static inline bool int_hit(uint8_t oper, int64_t lhs, int64_t rhs)
{
    switch (oper) {
    case PLAN_CMP_EQ: return lhs == rhs;
    case PLAN_CMP_NE: return lhs != rhs;
    case PLAN_CMP_LT: return lhs < rhs;
    case PLAN_CMP_LE: return lhs <= rhs;
    case PLAN_CMP_GT: return lhs > rhs;
    default: return lhs >= rhs;
    }
}

static inline bool real_hit(uint8_t oper, double lhs, double rhs)
{
    switch (oper) {
    case PLAN_CMP_EQ: return lhs == rhs;
    case PLAN_CMP_NE: return lhs != rhs;
    case PLAN_CMP_LT: return lhs < rhs;
    case PLAN_CMP_LE: return lhs <= rhs;
    case PLAN_CMP_GT: return lhs > rhs;
    default: return lhs >= rhs;
    }
}

static uint64_t bool_hits(uint8_t oper, uint64_t lhs, uint64_t rhs)
{
    switch (oper) {
    case PLAN_CMP_EQ: return ~(lhs ^ rhs);
    case PLAN_CMP_NE: return lhs ^ rhs;
    case PLAN_CMP_LT: return ~lhs & rhs;
    case PLAN_CMP_LE: return ~lhs | rhs;
    case PLAN_CMP_GT: return lhs & ~rhs;
    default: return lhs | ~rhs;
    }
}

static uint64_t int_hits(uint8_t oper, const uint64_t *lhs, const uint64_t *rhs)
{
    uint64_t hits = 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++)
        hits |= (uint64_t)int_hit(oper, (int64_t)lhs[i], (int64_t)rhs[i]) << i;
    return hits;
}

/* NaN is unordered: every relation but NE is false on it. */
static uint64_t real_hits(uint8_t oper, const uint64_t *lhs, bool lhs_int, const uint64_t *rhs, bool rhs_int)
{
    uint64_t hits = 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++) {
        const double x = lhs_int ? (double)(int64_t)lhs[i] : as_real(lhs[i]);
        const double y = rhs_int ? (double)(int64_t)rhs[i] : as_real(rhs[i]);
        hits |= (uint64_t)real_hit(oper, x, y) << i;
    }
    return hits;
}

/* A wider integer does not convert to a double exactly, so it cannot be compared with one. */
static uint64_t wide_lanes(const uint64_t *num)
{
    uint64_t wide = 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++)
        wide |= (uint64_t)(num[i] + VPROG_EXACT_INT > 2 * VPROG_EXACT_INT) << i;
    return wide;
}

static bool compare(struct vreg *dst, const struct vreg *lhs, const struct vreg *rhs, uint8_t oper)
{
    const uint64_t known = lhs->valid & rhs->valid;
    uint64_t hits = 0;
    if (lhs->type == VPROG_BOOL) {
        hits = bool_hits(oper, lhs->truth, rhs->truth);
    } else if (lhs->type == VPROG_INT && rhs->type == VPROG_INT) {
        hits = int_hits(oper, lhs->num, rhs->num);
    } else {
        const uint64_t wide =
            (lhs->type == VPROG_INT ? wide_lanes(lhs->num) : 0) | (rhs->type == VPROG_INT ? wide_lanes(rhs->num) : 0);
        if ((wide & known) != 0) return false;
        hits = real_hits(oper, lhs->num, lhs->type == VPROG_INT, rhs->num, rhs->type == VPROG_INT);
    }
    dst->truth = hits & known;
    dst->valid = dst->known = known;
    dst->type = VPROG_BOOL;
    return true;
}

/* Lanes without a value get a safe divisor here; they are masked out by the caller. */
static uint64_t int_arith(uint8_t oper, uint64_t *out, const uint64_t *lhs, const uint64_t *rhs)
{
    uint64_t fail = 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++) {
        const int64_t x = (int64_t)lhs[i], y = (int64_t)rhs[i];
        int64_t r = 0;
        bool bad = false;
        switch (oper) {
        case PLAN_ARITH_ADD: bad = ckd_add(&r, x, y); break;
        case PLAN_ARITH_SUB: bad = ckd_sub(&r, x, y); break;
        case PLAN_ARITH_MUL: bad = ckd_mul(&r, x, y); break;
        case PLAN_ARITH_DIV:
            bad = y == 0 || (x == INT64_MIN && y == -1);
            r = y == -1 ? (int64_t)(0 - (uint64_t)x) : x / (y == 0 ? 1 : y);
            break;
        default:
            bad = y == 0;
            r = y == -1 ? 0 : x % (y == 0 ? 1 : y);
            break;
        }
        fail |= (uint64_t)bad << i;
        out[i] = (uint64_t)r;
    }
    return fail;
}

static uint64_t real_arith(uint8_t oper, uint64_t *out, const uint64_t *lhs, bool lhs_int, const uint64_t *rhs,
                           bool rhs_int)
{
    uint64_t zero = 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++) {
        const double x = lhs_int ? (double)(int64_t)lhs[i] : as_real(lhs[i]);
        const double y = rhs_int ? (double)(int64_t)rhs[i] : as_real(rhs[i]);
        double r = 0;
        switch (oper) {
        case PLAN_ARITH_ADD: r = x + y; break;
        case PLAN_ARITH_SUB: r = x - y; break;
        case PLAN_ARITH_MUL: r = x * y; break;
        case PLAN_ARITH_DIV: r = x / y; break;
        default: r = fmod(x, y); break;
        }
        zero |= (uint64_t)(y == 0) << i;
        out[i] = real_bits(r);
    }
    return zero;
}

static bool binary(struct vreg *dst, const struct vreg *lhs, const struct vreg *rhs, const struct exec_vprog *prog,
                   uint8_t oper, uint8_t type)
{
    const uint64_t valid = lhs->valid & rhs->valid;
    uint64_t fail = 0;
    if (type == VPROG_INT) {
        fail = int_arith(oper, dst->num, lhs->num, rhs->num);
    } else {
        fail = real_arith(oper, dst->num, lhs->num, lhs->type == VPROG_INT, rhs->num, rhs->type == VPROG_INT);
        if (prog->div_zero != PLAN_DIV_ERROR || (oper != PLAN_ARITH_DIV && oper != PLAN_ARITH_MOD)) fail = 0;
    }
    if ((fail & valid) != 0) return false;
    dst->valid = dst->known = valid;
    dst->type = type;
    return true;
}

static bool negate(struct vreg *reg, uint8_t type)
{
    const uint64_t valid = reg->valid;
    uint64_t fail = 0;
    for (uint32_t i = 0; i < EXEC_VPROG_CHUNK; i++) {
        if (type == VPROG_INT) {
            fail |= (uint64_t)((int64_t)reg->num[i] == INT64_MIN) << i;
            reg->num[i] = 0 - reg->num[i];
        } else {
            reg->num[i] = real_bits(-as_real(reg->num[i]));
        }
    }
    if ((fail & valid) != 0) return false;
    reg->valid = reg->known = valid;
    reg->type = type;
    return true;
}

static void logic(struct vreg *first, uint32_t argc, bool conj, uint8_t type)
{
    uint64_t truth = conj ? UINT64_MAX : 0;
    uint64_t falsy = conj ? 0 : UINT64_MAX;
    for (uint32_t i = 0; i < argc; i++) {
        const struct vreg *operand = &first[i];
        const uint64_t known_false = operand->known & ~operand->truth;
        truth = conj ? truth & operand->truth : truth | operand->truth;
        falsy = conj ? falsy | known_false : falsy & known_false;
    }
    first->valid = first->known = truth | falsy;
    first->truth = truth;
    first->type = type;
}

static void not_op(struct vreg *reg, uint8_t type)
{
    reg->truth = reg->known & ~reg->truth;
    reg->type = type;
}

static void is_null(struct vreg *reg, uint8_t oper, uint64_t lanes)
{
    const uint64_t present = is_number(reg->type) ? reg->valid : reg->known;
    reg->truth = (oper == 1 ? present : ~present) & lanes;
    reg->valid = reg->known = lanes;
    reg->type = VPROG_BOOL;
}

static bool run_chunk(const struct exec_vprog *prog, const uint8_t *res, struct exec_batch *batch, const uint16_t *rows,
                      uint32_t first, uint32_t m, struct vreg *reg)
{
    const uint64_t lanes = m == EXEC_VPROG_CHUNK ? UINT64_MAX : (1ull << m) - 1;
    uint32_t sp = 0;
    for (uint32_t pc = 0; pc < prog->n; pc++) {
        const struct exec_vstep *step = &prog->step[pc];
        const uint8_t type = res[pc];
        switch (step->kind) {
        case PLAN_EXPR_COLUMN:
        case PLAN_EXPR_CALL: load_column(batch, step, rows, first, m, lanes, type, &reg[sp++]); break;
        case PLAN_EXPR_CONST: load_const(step, type, lanes, &reg[sp++]); break;
        case PLAN_EXPR_COMPARE:
            sp--;
            if (type == VPROG_NULL) {
                set_null(&reg[sp - 1]);
            } else if (!compare(&reg[sp - 1], &reg[sp - 1], &reg[sp], step->op)) {
                return false;
            }
            break;
        case PLAN_EXPR_ARITH:
            if (step->op == PLAN_ARITH_NEG) {
                if (type == VPROG_NULL) {
                    set_null(&reg[sp - 1]);
                } else if (!negate(&reg[sp - 1], type)) {
                    return false;
                }
                break;
            }
            sp--;
            if (type == VPROG_NULL) {
                set_null(&reg[sp - 1]);
            } else if (!binary(&reg[sp - 1], &reg[sp - 1], &reg[sp], prog, step->op, type)) {
                return false;
            }
            break;
        case PLAN_EXPR_AND:
        case PLAN_EXPR_OR:
            sp -= step->argc - 1u;
            logic(&reg[sp - 1], step->argc, step->kind == PLAN_EXPR_AND, type);
            break;
        case PLAN_EXPR_NOT: not_op(&reg[sp - 1], type); break;
        case PLAN_EXPR_IS_NULL: is_null(&reg[sp - 1], step->op, lanes); break;
        }
    }
    return true;
}

bool exec_vprog_select(const struct exec_vprog *prog, struct exec_batch *batch, const uint16_t *rows, uint32_t n,
                       uint16_t *out, uint32_t *n_out)
{
    uint8_t res[EXEC_VPROG_STEPS];
    struct vreg reg[EXEC_VPROG_DEPTH];
    const uint8_t type = resolve(prog, batch, res);
    *n_out = 0;
    if (type != VPROG_BOOL && type != VPROG_NULL) return false;
    uint32_t kept = 0;
    for (uint32_t first = 0; first < n; first += EXEC_VPROG_CHUNK) {
        const uint32_t m = n - first < EXEC_VPROG_CHUNK ? n - first : EXEC_VPROG_CHUNK;
        if (!run_chunk(prog, res, batch, rows, first, m, reg)) return false;
        for (uint64_t hit = reg[0].truth & reg[0].known; hit != 0; hit &= hit - 1) {
            const uint32_t i = (uint32_t)__builtin_ctzll(hit);
            out[kept++] = (uint16_t)row_at(rows, first, i);
        }
    }
    *n_out = kept;
    return true;
}

/* The tag of a number or boolean result; 0 for any other type. */
static uint8_t result_tag(uint8_t type)
{
    if (type == VPROG_INT) return FMT_TAG_INTEGER;
    if (type == VPROG_FLOAT) return FMT_TAG_FLOAT;
    return type == VPROG_BOOL ? FMT_TAG_TRUE : 0;
}

bool exec_vprog_values(const struct exec_vprog *prog, struct exec_batch *batch, const uint16_t *rows, uint32_t n,
                       uint64_t *values, uint64_t *valid, uint8_t *tag)
{
    uint8_t res[EXEC_VPROG_STEPS];
    struct vreg reg[EXEC_VPROG_DEPTH];
    const uint8_t type = resolve(prog, batch, res);
    const uint8_t result_kind = result_tag(type);
    if (result_kind == 0) return false;
    *tag = result_kind;
    for (uint32_t first = 0; first < n; first += EXEC_VPROG_CHUNK) {
        const uint32_t m = n - first < EXEC_VPROG_CHUNK ? n - first : EXEC_VPROG_CHUNK;
        if (!run_chunk(prog, res, batch, rows, first, m, reg)) return false;
        const struct vreg *result = &reg[0];
        for (uint32_t i = 0; i < m; i++) {
            if (type == VPROG_BOOL)
                values[first + i] = (result->truth >> i) & 1u;
            else
                values[first + i] = result->num[i] & (0 - ((result->valid >> i) & 1u));
        }
        valid[first / EXEC_VPROG_CHUNK] = result->valid;
    }
    return true;
}

uint8_t exec_vprog_tag(const struct exec_vprog *prog, const struct exec_batch *batch)
{
    uint8_t res[EXEC_VPROG_STEPS];
    return result_tag(resolve(prog, batch, res));
}
