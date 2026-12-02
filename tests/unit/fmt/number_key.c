/* Number keys: byte order against a reference comparator, identities, huge exponents and misuse. */
#include "cn_test.h"
#include "fmt.h"

enum { DIGITS_MAX = 24, KEY_BYTES = 64 };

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

/* Encodes in pieces of piece digits, the last piece holding at least one digit. */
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

/* Reference order: class first, then signed exponent, then digits with a prefix first; negatives reversed. */
static int compare_numbers(const struct number *left, const struct number *right)
{
    if (left->number_class != right->number_class) return left->number_class < right->number_class ? -1 : 1;
    if (left->number_class != FMT_NUM_NEGATIVE && left->number_class != FMT_NUM_POSITIVE) return 0;
    int magnitude = 0;
    int64_t left_exp = left->exp_negative ? -(int64_t)left->exp_abs : (int64_t)left->exp_abs;
    int64_t right_exp = right->exp_negative ? -(int64_t)right->exp_abs : (int64_t)right->exp_abs;
    if (left_exp != right_exp) {
        magnitude = left_exp < right_exp ? -1 : 1;
    } else {
        uint32_t i = 0;
        while (i < left->n && i < right->n && left->digits[i] == right->digits[i]) i++;
        if (i < left->n && i < right->n)
            magnitude = left->digits[i] < right->digits[i] ? -1 : 1;
        else
            magnitude = sign_of((int)left->n - (int)right->n);
    }
    return left->number_class == FMT_NUM_NEGATIVE ? -magnitude : magnitude;
}

static void random_number(uint64_t *rng, struct number *number)
{
    uint64_t pick = rng_next(rng);
    *number = (struct number){.number_class = (uint8_t)(FMT_NUM_NEG_INFINITY + pick % 6)};
    if (pick % 6 == 1 || pick % 6 == 3 || pick % 8 == 0) {
        number->number_class = pick & 64 ? FMT_NUM_NEGATIVE : FMT_NUM_POSITIVE;
        uint64_t exp_pick = rng_next(rng);
        static const uint64_t exp_ranges[] = {3, 300, 70000, UINT64_MAX};
        number->exp_abs = exp_pick % 4 == 3 ? exp_pick >> 2 : (exp_pick >> 2) % exp_ranges[exp_pick % 4];
        number->exp_negative = (exp_pick >> 1) & 1;
        number->n = 1 + (uint32_t)(rng_next(rng) % (DIGITS_MAX / 4));
        for (uint32_t i = 0; i < number->n; i++) number->digits[i] = (uint8_t)(rng_next(rng) % 100);
        number->digits[0] |= 1;
        number->digits[number->n - 1] |= 1;
        if (number->exp_abs == 0) number->exp_negative = false;
    }
}

/* A close neighbour: same exponent with one digit changed, a digit appended or removed, or the exponent moved. */
static void near_number(uint64_t *rng, const struct number *base, struct number *number)
{
    *number = *base;
    if (base->n == 0) return;
    uint64_t pick = rng_next(rng);
    uint32_t position = (uint32_t)(pick >> 8) % base->n;
    if (pick % 4 == 0) {
        number->digits[position] = (uint8_t)(1 + (pick >> 16) % 99);
    } else if (pick % 4 == 1 && base->n < DIGITS_MAX) {
        number->digits[number->n++] = (uint8_t)(1 + (pick >> 16) % 99);
    } else if (pick % 4 == 2 && base->n > 1) {
        number->n--;
        number->digits[number->n - 1] |= 1;
    } else if (number->exp_abs < UINT64_MAX && !number->exp_negative) {
        number->exp_abs++;
    }
}

CN_TEST(u_fmt_key_order)
{
    uint64_t rng = 20261202;
    uint8_t left_key[KEY_BYTES];
    uint8_t right_key[KEY_BYTES];
    for (uint32_t i = 0; i < 1000000; i++) {
        struct number left;
        struct number right;
        random_number(&rng, &left);
        if (i % 2 == 0)
            random_number(&rng, &right);
        else
            near_number(&rng, &left, &right);
        uint32_t piece = 1 + i % 5;
        uint32_t left_len = encode_number(&left, piece, left_key, KEY_BYTES);
        uint32_t right_len = encode_number(&right, piece + 1, right_key, KEY_BYTES);
        CN_CHECK(compare_keys(left_key, left_len, right_key, right_len) == compare_numbers(&left, &right));
    }
}

/* Integer x as base-100 digits: 0.d1..dn x 100^e. */
static struct number integer_number(int64_t value)
{
    struct number number = {.number_class = value < 0 ? FMT_NUM_NEGATIVE : value > 0 ? FMT_NUM_POSITIVE : FMT_NUM_ZERO};
    uint64_t magnitude = value < 0 ? 0 - (uint64_t)value : (uint64_t)value;
    uint8_t reversed[DIGITS_MAX];
    uint32_t count = 0;
    for (; magnitude != 0; magnitude /= 100) reversed[count++] = (uint8_t)(magnitude % 100);
    number.exp_abs = count;
    uint32_t trailing = 0;
    while (trailing < count && reversed[trailing] == 0) trailing++;
    for (uint32_t i = count; i > trailing; i--) number.digits[number.n++] = reversed[i - 1];
    return number;
}

static uint32_t encode_integer(int64_t value, uint8_t *dst)
{
    struct number number = integer_number(value);
    return encode_number(&number, DIGITS_MAX, dst, KEY_BYTES);
}

CN_TEST(u_fmt_key_numeric_identity)
{
    uint8_t key[KEY_BYTES];
    uint8_t other[KEY_BYTES];
    // 1 is 0.01 x 100^1, and 1.0 and decimal 1.00 normalise to the same digits.
    static const uint8_t one[] = {FMT_NUM_POSITIVE, 0x81, 0x01, 0x02};
    static const uint8_t minus_one[] = {FMT_NUM_NEGATIVE, 0x7E, 0xFE, 0xFD};
    CN_CHECK(encode_integer(1, key) == sizeof one && memcmp(key, one, sizeof one) == 0);
    CN_CHECK(encode_integer(-1, key) == sizeof minus_one && memcmp(key, minus_one, sizeof minus_one) == 0);
    struct fmt_numkey state;
    uint32_t len = 0;
    static const uint8_t trailing_zero[] = {1, 0};
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POSITIVE, false, 1, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, trailing_zero, 2, true, key + len, KEY_BYTES - len, &len) ==
             CN_ERR_INTERNAL);
    // A leading zero digit is refused in the first non-empty piece only, after an empty piece too.
    static const uint8_t leading_zero[] = {0, 1};
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POSITIVE, false, 1, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, leading_zero, 0, false, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, leading_zero, 2, true, key, KEY_BYTES, &len) == CN_ERR_INTERNAL);
    CN_CHECK(fmt_key_number_digits(&state, trailing_zero, 1, false, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(fmt_key_number_digits(&state, leading_zero, 2, true, key, KEY_BYTES, &len) == CN_OK && len == 2);

    // 0.0 and -0.0 are the zero class alone; an exponent of minus zero is the exponent zero.
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_ZERO, true, 5, key, KEY_BYTES, &len) == CN_OK && len == 1);
    CN_CHECK(key[0] == FMT_NUM_ZERO && state.finished && encode_integer(0, other) == 1 && other[0] == FMT_NUM_ZERO);
    struct number half = {FMT_NUM_POSITIVE, true, 0, 1, {50}};
    struct number half_plus = {FMT_NUM_POSITIVE, false, 0, 1, {50}};
    uint32_t half_len = encode_number(&half, 1, key, KEY_BYTES);
    CN_CHECK(half_len == encode_number(&half_plus, 1, other, KEY_BYTES) && memcmp(key, other, half_len) == 0);

    // Integers around 2^53 and the ends of the int64 range, between the infinities and below NaN.
    static const int64_t ordered[] = {INT64_MIN,
                                      INT64_MIN + 1,
                                      -((int64_t)1 << 53) - 1,
                                      -((int64_t)1 << 53),
                                      -1,
                                      0,
                                      1,
                                      ((int64_t)1 << 53) - 1,
                                      (int64_t)1 << 53,
                                      ((int64_t)1 << 53) + 1,
                                      ((int64_t)1 << 53) + 2,
                                      INT64_MAX - 1,
                                      INT64_MAX};
    uint8_t previous[KEY_BYTES];
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_NEG_INFINITY, false, 0, previous, KEY_BYTES, &len) == CN_OK);
    uint32_t previous_len = len;
    for (uint32_t i = 0; i < sizeof ordered / sizeof ordered[0]; i++) {
        len = encode_integer(ordered[i], key);
        CN_CHECK(compare_keys(previous, previous_len, key, len) < 0);
        memcpy(previous, key, len);
        previous_len = len;
    }
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_POS_INFINITY, false, 0, key, KEY_BYTES, &len) == CN_OK);
    CN_CHECK(compare_keys(previous, previous_len, key, len) < 0 && key[0] < FMT_NUM_NAN);
    CN_CHECK(fmt_key_number_begin(&state, FMT_NUM_NAN, true, 3, key, KEY_BYTES, &len) == CN_OK && len == 1);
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
    // 10^70000 is 0.01 x 100^35001 and 10^-70000 is 0.01 x 100^-34999; the long decimal shares the first digit.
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
    // The last digit of a long decimal decides against its neighbour.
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
