/* Number keys: byte order against Python's decimal ranking, real float and decimal identities, huge exponents, misuse.
 */
#include <stdlib.h>

#include "cn_test.h"
#include "fmt.h"

enum { DIGITS_MAX = 512, KEY_BYTES = DIGITS_MAX + 16, TEXT_DIGITS = 2 * DIGITS_MAX };

/* A number as 0.d1..dn x 100^exp with d1 and dn non-zero, or a class without digits. */
struct number {
    uint8_t number_class;
    bool exp_negative;
    uint64_t exp_abs;
    uint32_t n;
    uint8_t digits[DIGITS_MAX];
};

static uint64_t rng_next(uint64_t *state)
{
    uint64_t mixed = (*state += 0x9E3779B97F4A7C15);
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EB;
    return mixed ^ (mixed >> 31);
}

/* Encodes in pieces of piece digits, where the last piece holds at least one digit. */
static uint32_t encode_number(const struct number *number, uint32_t piece, uint8_t *dst, uint32_t cap)
{
    struct fmt_numkey state;
    uint32_t len = 0;
    uint32_t written = 0;
    cn_status status =
        fmt_key_number_begin(&state, number->number_class, number->exp_negative, number->exp_abs, dst, cap, &len);
    CN_ASSERT(status == CN_OK);
    for (uint32_t done = 0; done < number->n; done += written) {
        uint32_t rest = number->n - done;
        uint32_t take = rest <= piece ? rest : piece;
        status =
            fmt_key_number_digits(&state, number->digits + done, take, take == rest, dst + len, cap - len, &written);
        CN_ASSERT(status == CN_OK && written == take);
        len += written;
    }
    CN_ASSERT(state.finished);
    return len;
}

static int sign_of(int value)
{
    return (value > 0) - (value < 0);
}

static int compare_keys(const uint8_t *left, uint32_t left_len, const uint8_t *right, uint32_t right_len)
{
    int order = memcmp(left, right, left_len < right_len ? left_len : right_len);
    return order != 0 ? sign_of(order) : sign_of((int)left_len - (int)right_len);
}

/* 0.D x 10^exp10 for the ASCII decimal digits D, as base-100 digits. This is what val hands fmt for a decimal or a
 * double. */
static void number_from_digits(bool negative, const char *digits, uint32_t count, int64_t exp10, struct number *number)
{
    for (; count > 0 && digits[0] == '0'; count--, exp10--) digits++;
    while (count > 0 && digits[count - 1] == '0') count--;
    *number = (struct number){.number_class = FMT_NUM_ZERO};
    if (count == 0) return;
    CN_ASSERT(count < TEXT_DIGITS);
    number->number_class = negative ? FMT_NUM_NEGATIVE : FMT_NUM_POSITIVE;
    // When the exponent is odd, a leading 0 digit makes it even, so that pairs of decimal digits are the base-100
    // digits.
    uint32_t shift = exp10 % 2 != 0 ? 1 : 0;
    int64_t exp100 = (exp10 + shift) / 2;
    for (uint32_t i = 0; i < count + shift; i += 2) {
        uint32_t high = i < shift ? 0 : (uint32_t)(digits[i - shift] - '0');
        uint32_t low = i + 1 - shift < count ? (uint32_t)(digits[i + 1 - shift] - '0') : 0;
        number->digits[number->n++] = (uint8_t)(high * 10 + low);
    }
    number->exp_negative = exp100 < 0;
    number->exp_abs = exp100 < 0 ? 0 - (uint64_t)exp100 : (uint64_t)exp100;
}

/* "inf", "-inf", "nan" or [sign]digits[.digits][E[sign]exp] as Python's decimal module writes them. */
static void parse_number(const char *text, struct number *number)
{
    static char digits[TEXT_DIGITS];
    *number = (struct number){0};
    if (strcmp(text, "nan") == 0 || strcmp(text, "inf") == 0 || strcmp(text, "-inf") == 0) {
        number->number_class = text[0] == 'n'   ? FMT_NUM_NAN
                               : text[0] == 'i' ? FMT_NUM_POS_INFINITY
                                                : FMT_NUM_NEG_INFINITY;
        return;
    }
    bool negative = text[0] == '-';
    if (text[0] == '-' || text[0] == '+') text++;
    uint32_t count = 0;
    int64_t whole_digits = 0;
    bool fraction = false;
    for (; count < TEXT_DIGITS && ((*text >= '0' && *text <= '9') || *text == '.'); text++) {
        fraction = fraction || *text == '.';
        if (*text == '.') continue;
        digits[count++] = *text;
        whole_digits += fraction ? 0 : 1;
    }
    CN_ASSERT(*text < '0' || *text > '9');
    int64_t exp10 = *text == 'E' ? strtoll(text + 1, nullptr, 10) : 0;
    number_from_digits(negative, digits, count, exp10 + whole_digits, number);
}

/* digits holds count decimal digits, least significant first. */
static void multiply_small(uint8_t *digits, uint32_t *count, uint32_t factor)
{
    uint32_t carry = 0;
    for (uint32_t i = 0; i < *count; i++) {
        uint32_t product = digits[i] * factor + carry;
        digits[i] = (uint8_t)(product % 10);
        carry = product / 10;
    }
    for (; carry != 0; carry /= 10) {
        CN_ASSERT(*count < TEXT_DIGITS);
        digits[(*count)++] = (uint8_t)(carry % 10);
    }
}

/* The exact value of a finite double: mantissa x 2^e is mantissa x 5^-e x 10^e when e < 0. */
static void double_number(double value, struct number *number)
{
    static uint8_t reversed[TEXT_DIGITS];
    static char digits[TEXT_DIGITS];
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    int32_t exp2 = (int32_t)((bits >> 52) & 0x7FF);
    uint64_t mantissa = bits & (((uint64_t)1 << 52) - 1);
    CN_ASSERT(exp2 != 0x7FF);
    mantissa |= exp2 == 0 ? 0 : (uint64_t)1 << 52;
    exp2 = (exp2 == 0 ? 1 : exp2) - 1075;
    uint32_t count = 0;
    for (; mantissa != 0; mantissa /= 10) reversed[count++] = (uint8_t)(mantissa % 10);
    int64_t exp10 = 0;
    for (; exp2 > 0; exp2--) multiply_small(reversed, &count, 2);
    for (; exp2 < 0; exp2++, exp10--) multiply_small(reversed, &count, 5);
    for (uint32_t i = 0; i < count; i++) digits[i] = (char)('0' + reversed[count - 1 - i]);
    number_from_digits(bits >> 63, digits, count, exp10 + count, number);
}

static const char *const oracle[] = {
#include "number_keys.inc"
};

enum { ORACLE_COUNT = sizeof oracle / sizeof oracle[0], POOL_BYTES = 1 << 20 };

static uint8_t key_pool[POOL_BYTES];
static uint32_t key_start[ORACLE_COUNT + 1];
static uint32_t ranks[ORACLE_COUNT];

static int compare_oracle_keys(uint32_t left, uint32_t right)
{
    return compare_keys(key_pool + key_start[left], key_start[left + 1] - key_start[left], key_pool + key_start[right],
                        key_start[right + 1] - key_start[right]);
}

/* number_keys.inc ranks each number with Python's decimal module. fmt owns the number mode of the key encoding. */
CN_TEST(u_fmt_key_order)
{
    static struct number number;
    uint32_t used = 0;
    for (uint32_t i = 0; i < ORACLE_COUNT; i++) {
        char *text = nullptr;
        ranks[i] = (uint32_t)strtoul(oracle[i], &text, 10);
        parse_number(text + 1, &number);
        key_start[i] = used;
        used += encode_number(&number, 1 + i % 7, key_pool + used, POOL_BYTES - used);
    }
    key_start[ORACLE_COUNT] = used;
    uint64_t rng = 20261202;
    uint32_t mismatches = 0;
    // All neighbours in oracle order, followed by a million random pairs.
    for (uint32_t pair = 0; pair < 1000000 + ORACLE_COUNT - 1; pair++) {
        bool neighbour = pair < ORACLE_COUNT - 1;
        uint32_t left = neighbour ? pair : (uint32_t)(rng_next(&rng) % ORACLE_COUNT);
        uint32_t right = neighbour ? pair + 1 : (uint32_t)(rng_next(&rng) % ORACLE_COUNT);
        int want = (ranks[left] > ranks[right]) - (ranks[left] < ranks[right]);
        mismatches += compare_oracle_keys(left, right) != want;
    }
    CN_CHECK(mismatches == 0 && ranks[ORACLE_COUNT - 1] > 1000);
}

static uint32_t encode_text(const char *text, uint8_t *dst)
{
    static struct number number;
    parse_number(text, &number);
    return encode_number(&number, 3, dst, KEY_BYTES);
}

static uint32_t encode_double(double value, uint8_t *dst)
{
    static struct number number;
    double_number(value, &number);
    return encode_number(&number, 2, dst, KEY_BYTES);
}

static bool same_key(const uint8_t *left, uint32_t left_len, const uint8_t *right, uint32_t right_len)
{
    return left_len == right_len && memcmp(left, right, left_len) == 0;
}

CN_TEST(u_fmt_key_numeric_identity)
{
    static uint8_t key[KEY_BYTES];
    static uint8_t other[KEY_BYTES];
    // The integer 1, double 1.0 and decimal 1.0 and 1.00 are all 0.01 x 100^1, and -1 is the same bytes complemented.
    static const uint8_t one[] = {FMT_NUM_POSITIVE, 0x81, 0x01, 0x02};
    static const uint8_t minus_one[] = {FMT_NUM_NEGATIVE, 0x7E, 0xFE, 0xFD};
    static const char *const ones[] = {"1", "1.0", "1.00", "100E-2", "0.001E+3"};
    for (uint32_t i = 0; i < sizeof ones / sizeof ones[0]; i++)
        CN_CHECK(same_key(key, encode_text(ones[i], key), one, sizeof one));
    CN_CHECK(same_key(key, encode_double(1.0, key), one, sizeof one));
    CN_CHECK(same_key(key, encode_double(-1.0, key), minus_one, sizeof minus_one));
    CN_CHECK(same_key(key, encode_text("-1.000", key), minus_one, sizeof minus_one));

    // 0.0, -0.0 and decimal -0.00 are the zero class alone.
    static const uint8_t zero[] = {FMT_NUM_ZERO};
    CN_CHECK(same_key(key, encode_double(0.0, key), zero, 1) && same_key(key, encode_double(-0.0, key), zero, 1));
    CN_CHECK(same_key(key, encode_text("-0.00", key), zero, 1));

    // Around 2^53, each double equals the integer of its value, and 2^53 + 1 lies strictly between two doubles.
    double two_53 = 9007199254740992.0;
    uint32_t len = encode_double(two_53, key);
    CN_CHECK(same_key(key, len, other, encode_text("9007199254740992", other)));
    CN_CHECK(same_key(key, encode_double(two_53 - 1, key), other, encode_text("9007199254740991", other)));
    len = encode_text("9007199254740993", key);
    CN_CHECK(compare_keys(other, encode_double(two_53, other), key, len) < 0);
    CN_CHECK(compare_keys(key, len, other, encode_double(two_53 + 2, other)) < 0);
    CN_CHECK(same_key(other, encode_double(two_53 + 2, other), key, encode_text("9007199254740994", key)));
    // The int64 ends: -2^63 is a double, while 2^63 - 1 is not and sorts below the double 2^63.
    CN_CHECK(
        same_key(key, encode_double(-9223372036854775808.0, key), other, encode_text("-9223372036854775808", other)));
    len = encode_text("9223372036854775807", key);
    CN_CHECK(compare_keys(key, len, other, encode_double(9223372036854775808.0, other)) < 0);
    // The double 0.1 is a little above the decimal 0.1.
    len = encode_text("0.1", key);
    CN_CHECK(compare_keys(key, len, other, encode_double(0.1, other)) < 0);
    CN_CHECK(compare_keys(other, encode_double(0.1, other), key, encode_text("0.10000000000000001", key)) < 0);

    // fmt refuses a zero first or last digit, so only normalised digits reach a key.
    struct fmt_numkey state;
    static const uint8_t trailing_zero[] = {1, 0};
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POSITIVE, false, 1, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, trailing_zero, 2, true, key + len, KEY_BYTES - len, &len) ==
             CN_ERR_INTERNAL);
    // A leading zero digit is refused only in the first non-empty piece, even when an empty piece comes before it.
    static const uint8_t leading_zero[] = {0, 1};
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POSITIVE, false, 1, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, leading_zero, 0, false, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, leading_zero, 2, true, key, KEY_BYTES, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_digits(&state, trailing_zero, 1, false, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, leading_zero, 2, true, key, KEY_BYTES, &len) == CN_OK && len == 2);
    // An exponent of minus zero is the exponent zero.
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_ZERO, true, 5, key, KEY_BYTES, &len) == CN_OK && len == 1);
    struct number half = {FMT_NUM_POSITIVE, true, 0, 1, {50}};
    struct number half_plus = {FMT_NUM_POSITIVE, false, 0, 1, {50}};
    uint32_t half_len = encode_number(&half, 1, key, KEY_BYTES);
    CN_CHECK(same_key(key, half_len, other, encode_number(&half_plus, 1, other, KEY_BYTES)));
    CN_CHECK(same_key(key, half_len, other, encode_text("0.5", other)));
}

enum { BIG_DIGITS = 100000, BIG_KEY_BYTES = BIG_DIGITS + 16 };

static uint8_t big_digits[BIG_DIGITS];
static uint8_t big_keys[2][BIG_KEY_BYTES];

static uint32_t encode_long(uint8_t number_class, uint64_t exp_abs, bool exp_negative, uint32_t n, uint8_t *dst)
{
    struct fmt_numkey state;
    uint32_t len = 0;
    uint32_t written = 0;
    cn_status status = fmt_key_number_begin(&state, number_class, exp_negative, exp_abs, dst, BIG_KEY_BYTES, &len);
    for (uint32_t done = 0; status == CN_OK && done < n; done += written) {
        uint32_t take = n - done < 1000 ? n - done : 1000;
        status = fmt_key_number_digits(&state, big_digits + done, take, done + take == n, dst + len,
                                       BIG_KEY_BYTES - len, &written);
        len += written;
    }
    CN_ASSERT(status == CN_OK && state.finished);
    return len;
}

CN_TEST(u_fmt_key_big_exponent)
{
    for (uint32_t i = 0; i < BIG_DIGITS; i++) big_digits[i] = (uint8_t)(1 + i % 99);
    // 10^70000 is 0.01 x 100^35001 and 10^-70000 is 0.01 x 100^-34999. The long decimal has the same first digit.
    static const struct {
        uint64_t exp_abs;
        uint32_t n;
        uint8_t number_class;
        bool exp_negative;
    } ordered[] = {
        {35001, BIG_DIGITS, FMT_NUM_NEGATIVE, false},
        {35001, 1, FMT_NUM_NEGATIVE, false},
        {35000, 1, FMT_NUM_NEGATIVE, false},
        {34999, 1, FMT_NUM_NEGATIVE, true},
        {35001, 1, FMT_NUM_NEGATIVE, true},
        {35001, 1, FMT_NUM_POSITIVE, true},
        {34999, 1, FMT_NUM_POSITIVE, true},
        {1, 1, FMT_NUM_POSITIVE, false},
        {35000, 1, FMT_NUM_POSITIVE, false},
        {35001, 1, FMT_NUM_POSITIVE, false},
        {35001, BIG_DIGITS - 1, FMT_NUM_POSITIVE, false},
        {35001, BIG_DIGITS, FMT_NUM_POSITIVE, false},
    };
    uint32_t previous_len = 0;
    for (uint32_t i = 0; i < sizeof ordered / sizeof ordered[0]; i++) {
        uint8_t *key = big_keys[i % 2];
        uint32_t len =
            encode_long(ordered[i].number_class, ordered[i].exp_abs, ordered[i].exp_negative, ordered[i].n, key);
        CN_CHECK(len == 2 + (ordered[i].exp_abs > 255 ? 2 : 1) + ordered[i].n);
        if (i > 0) CN_CHECK(compare_keys(big_keys[(i + 1) % 2], previous_len, key, len) < 0);
        previous_len = len;
    }
    // The last digit of a long decimal decides its order against its neighbour.
    uint32_t len = encode_long(FMT_NUM_POSITIVE, 35001, false, BIG_DIGITS, big_keys[0]);
    big_digits[BIG_DIGITS - 1]++;
    CN_CHECK(encode_long(FMT_NUM_POSITIVE, 35001, false, BIG_DIGITS, big_keys[1]) == len);
    CN_CHECK(compare_keys(big_keys[0], len, big_keys[1], len) < 0);
    big_digits[BIG_DIGITS - 1]--;
}

CN_TEST(u_fmt_key_number_misuse)
{
    uint8_t key[KEY_BYTES];
    struct fmt_numkey state;
    uint32_t len = 1;
    static const uint8_t digits[] = {5, 100, 7};
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): a class byte outside the enum, refused on purpose
    enum fmt_number_class unknown_class = (enum fmt_number_class)(FMT_NUM_NAN + 1);
    CN_CHECK(fmt_key_number_begin(&state, unknown_class, false, 0, key, KEY_BYTES, &len) == CN_ERR_INTERNAL);
    CN_CHECK(len == 0 && state.finished);
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_NAN, false, 0, key, 0, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POSITIVE, false, UINT64_MAX, key, 9, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POSITIVE, false, UINT64_MAX, key, 10, &len) == CN_OK && len == 10);
    CN_CHECK(key[1] == 0x88 && key[2] == 0xFF && key[9] == 0xFF);
    CN_CHECK(fmt_key_number_digits(&state, digits, 3, false, key, KEY_BYTES, &len) == CN_ERR_INTERNAL && len == 0);
    CN_CHECK(fmt_key_number_digits(&state, digits, 1, false, key, 0, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_digits(&state, digits, 0, true, key, KEY_BYTES, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_digits(&state, digits, 1, false, key, KEY_BYTES, &len) == CN_OK && key[0] == 11);
    CN_CHECK(fmt_key_number_digits(&state, digits + 2, 1, true, key, KEY_BYTES, &len) == CN_OK && key[0] == 14);
    CN_CHECK(state.finished);
    CN_CHECK(fmt_key_number_digits(&state, digits, 1, true, key, KEY_BYTES, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_ZERO, false, 0, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, digits, 1, true, key, KEY_BYTES, &len) == CN_ERR_INTERNAL);
}
