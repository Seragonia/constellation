/* Exact accumulators against Python's Fraction: sums, products, merges in any split, the byte order, and infinities. */
#include <string.h>

#include "cn_test.h"
#include "val.h"

#include "xacc_cases.inc"

struct xacc_case {
    uint32_t start;
    uint32_t n;
    uint32_t shift;
    uint64_t want;
};

static const uint64_t terms[] = {XACC_TERMS};
static const struct xacc_case cases[] = {XACC_CASES};

static double term(uint32_t index)
{
    double value;
    memcpy(&value, &terms[index], sizeof value);
    return value;
}

static uint64_t bits(double value)
{
    uint64_t raw;
    memcpy(&raw, &value, sizeof raw);
    return raw;
}

/* Terms [from, to) of a sum case. */
static void sum_part(const struct xacc_case *one, uint32_t from, uint32_t until, struct val_xacc36 *acc)
{
    for (uint32_t i = from; i < until; i++) val_xacc_add(acc, term(one->start + i));
}

static void product_part(const struct xacc_case *one, uint32_t from, uint32_t until, struct val_xacc72 *acc)
{
    for (uint32_t i = from; i < until; i++)
        val_xacc_add_product(acc, term(one->start + 2 * i), term(one->start + 2 * i + 1));
}

CN_TEST(u_val_xacc)
{
    static struct val_xacc36 prev36;
    static struct val_xacc72 prev72;
    static uint8_t key[VAL_XACC72_BYTES];
    static uint8_t prev_key[VAL_XACC72_BYTES];
    for (uint32_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        const struct xacc_case *one = &cases[k];
        uint32_t cut = one->n / 3;
        if (k < XACC_SUM_CASES) {
            // In order, and as two halves merged: the same form and the same rounding.
            static struct val_xacc36 whole, left, right, back;
            whole = left = right = (struct val_xacc36){0};
            sum_part(one, 0, one->n, &whole);
            sum_part(one, cut, one->n, &left);
            sum_part(one, 0, cut, &right);
            val_xacc_add_acc(&left, &right);
            CN_CHECK(bits(val_xacc_round(&whole)) == one->want && memcmp(&whole, &left, sizeof whole) == 0);
            // Encodings order as the sums do, and decode to the same form.
            struct val_xacc36 less = prev36;
            for (uint32_t i = 0; i < VAL_XACC36_LIMBS; i++) less.limb[i] = ~less.limb[i];
            struct val_xacc36 one_more = {.limb = {1}};
            val_xacc_add_acc(&less, &one_more);
            val_xacc_add_acc(&less, &whole);
            double ord = val_xacc_round(&less);
            CN_CHECK(val_xacc_encode(&whole, key) && val_xacc_encode(&prev36, prev_key));
            int bytes = memcmp(key, prev_key, VAL_XACC36_BYTES);
            CN_CHECK((ord > 0) == (bytes > 0) && (ord < 0) == (bytes < 0));
            val_xacc_decode(key, &back);
            CN_CHECK(memcmp(&back, &whole, sizeof back) == 0);
            prev36 = whole;
        } else {
            static struct val_xacc72 whole, left, right;
            whole = left = right = (struct val_xacc72){0};
            product_part(one, 0, one->n, &whole);
            product_part(one, cut, one->n, &left);
            product_part(one, 0, cut, &right);
            val_xacc72_add_acc(&left, &right);
            CN_CHECK(memcmp(&whole, &left, sizeof whole) == 0);
            if (one->shift != 0) val_xacc72_shift(&whole, one->shift);
            CN_CHECK(bits(val_xacc72_round(&whole)) == one->want);
            int ord = val_xacc72_cmp(&whole, &prev72);
            val_xacc72_encode(&whole, key);
            val_xacc72_encode(&prev72, prev_key);
            int bytes = memcmp(key, prev_key, VAL_XACC72_BYTES);
            CN_CHECK((ord > 0) == (bytes > 0) && (ord < 0) == (bytes < 0));
            prev72 = whole;
        }
    }
    // (2^104 - 1) * 2^-12 fills a whole word, so adding it twice carries out of that word.
    static struct val_xacc72 twice;
    static struct val_xacc72 doubled;
    val_xacc_add_product(&twice, 1.0 + 0x1p-52, 0x1p92 - 0x1p40);
    val_xacc_add_product(&twice, 1.0 + 0x1p-52, 0x1p92 - 0x1p40);
    val_xacc_add_product(&doubled, 1.0 + 0x1p-52, 0x1p92 - 0x1p40);
    val_xacc72_shift(&doubled, 1);
    CN_CHECK(val_xacc72_cmp(&twice, &doubled) == 0);
    // Infinities and NaN are counted, merged and decide the rounding. They have no encoding.
    double inf = __builtin_inf();
    struct val_xacc36 upward = {0};
    struct val_xacc36 down = {0};
    val_xacc_add(&upward, 1.0);
    val_xacc_add(&upward, inf);
    val_xacc_add(&down, -inf);
    CN_CHECK(val_xacc_round(&upward) == inf && val_xacc_round(&down) == -inf && !val_xacc_encode(&upward, key));
    val_xacc_add_acc(&upward, &down);
    double both = val_xacc_round(&upward);
    CN_CHECK(both != both && !val_xacc_encode(&down, key));
    struct val_xacc36 nan = {0};
    val_xacc_add(&nan, __builtin_nan(""));
    double once = val_xacc_round(&nan);
    CN_CHECK(once != once && !val_xacc_encode(&nan, key) && upward.pinf == 1 && upward.ninf == 1);
}
