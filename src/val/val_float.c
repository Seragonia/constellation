/* Float text both ways without the C library, whose strtod and printf follow the host's locale: a buffer of decimal
 * digits shifted by powers of two gives exact expansions and correctly rounded conversions. */
#include "val_internal.h"

enum : uint32_t {
    /* Any double is decided by its first 768 significant digits and whether a later one is non-zero. */
    DIGITS_MAX = 800,
    SHIFT_MAX = 60,
    MANTISSA_BITS = 52,
};
enum : int64_t { POINT_LIMIT = INT64_C(1) << 40, EXP_MIN = -1022, EXP_MAX = 1023 };

/* 0.d[0]d[1]...d[n-1] x 10^point, with no trailing zero digit; truncated when a non-zero digit was dropped. */
struct digits {
    uint32_t n;
    int64_t point;
    bool truncated;
    uint8_t d[DIGITS_MAX];
};

static void trim(struct digits *num)
{
    while (num->n > 0 && num->d[num->n - 1] == 0) num->n--;
    if (num->n == 0) num->point = 0;
}

/* Divides by 2^power: long division reading digits left to right. */
static void right_shift(struct digits *num, uint32_t power)
{
    uint64_t mask = (UINT64_C(1) << power) - 1;
    uint64_t rest = 0;
    uint32_t read = 0;
    uint32_t write = 0;
    for (; rest >> power == 0; read++) {
        if (read >= num->n) {
            if (rest == 0) return;
            while (rest >> power == 0) {
                rest *= 10;
                read++;
            }
            break;
        }
        rest = rest * 10 + num->d[read];
    }
    num->point -= (int64_t)read - 1;
    for (; read < num->n; read++) {
        uint8_t next = num->d[read];
        num->d[write++] = (uint8_t)(rest >> power);
        rest = (rest & mask) * 10 + next;
    }
    for (; rest > 0; rest = (rest & mask) * 10) {
        if (write < DIGITS_MAX)
            num->d[write++] = (uint8_t)(rest >> power);
        else if (rest >> power != 0)
            num->truncated = true;
    }
    num->n = write;
    trim(num);
}

/* Multiplies by 2^power, right to left; the product has at most 19 more digits. */
static void left_shift(struct digits *num, uint32_t power)
{
    uint8_t product[DIGITS_MAX + 20];
    uint32_t pos = sizeof product;
    uint64_t carry = 0;
    for (uint32_t i = num->n; i-- > 0;) {
        uint64_t value = ((uint64_t)num->d[i] << power) + carry;
        product[--pos] = (uint8_t)(value % 10);
        carry = value / 10;
    }
    for (; carry > 0; carry /= 10) product[--pos] = (uint8_t)(carry % 10);
    uint32_t len = (uint32_t)sizeof product - pos;
    num->point += (int64_t)len - num->n;
    num->n = len < DIGITS_MAX ? len : DIGITS_MAX;
    memcpy(num->d, product + pos, num->n);
    for (uint32_t i = num->n; i < len; i++) num->truncated |= product[pos + i] != 0;
    trim(num);
}

static void shift(struct digits *num, int64_t power)
{
    for (; power != 0 && num->n > 0;) {
        int64_t magnitude = power < 0 ? -power : power;
        uint32_t step = magnitude > SHIFT_MAX ? SHIFT_MAX : (uint32_t)magnitude;
        if (power > 0) left_shift(num, step);
        if (power < 0) right_shift(num, step);
        power += power > 0 ? -(int64_t)step : (int64_t)step;
    }
}

/* Rounding at digit `place` is up: above half, or exactly half (nothing truncated) with an odd digit before it. */
static bool round_up(const struct digits *num, int64_t place)
{
    if (place < 0 || place >= num->n) return false;
    if (num->d[place] == 5 && place + 1 == num->n) return num->truncated || (place > 0 && num->d[place - 1] % 2 == 1);
    return num->d[place] >= 5;
}

/* The value rounded half to even to an integer; the caller keeps it below 2^54. */
static uint64_t rounded_integer(const struct digits *num)
{
    uint64_t value = 0;
    int64_t i = 0;
    for (; i < num->point && i < num->n; i++) value = value * 10 + num->d[i];
    for (; i < num->point; i++) value *= 10;
    return value + round_up(num, num->point);
}

/* Bits of the nearest double, ties to even; false when it overflows (bits then hold the infinity). */
static bool digits_to_bits(struct digits *num, bool negative, uint64_t *bits)
{
    static const uint8_t pow2_steps[] = {1, 3, 6, 9, 13, 16, 19, 23, 26};
    uint64_t sign = negative ? UINT64_C(1) << 63 : 0;
    uint64_t infinity = sign | UINT64_C(0x7FF) << MANTISSA_BITS;
    *bits = sign;
    if (num->n == 0 || num->point < -330) return true;
    *bits = infinity;
    if (num->point > 310) return false;
    // Scale into [0.5, 1) by powers of two, then extract 53 bits.
    int64_t exp2 = 0;
    while (num->point > 0) {
        uint32_t power = num->point < 9 ? pow2_steps[num->point] : 27;
        right_shift(num, power);
        exp2 += power;
    }
    while (num->point < 0 || (num->point == 0 && num->d[0] < 5)) {
        uint32_t power = -num->point < 9 ? pow2_steps[-num->point] : 27;
        left_shift(num, power);
        exp2 -= power;
    }
    exp2--;
    if (exp2 < EXP_MIN) {
        shift(num, exp2 - EXP_MIN);
        exp2 = EXP_MIN;
    }
    if (exp2 > EXP_MAX) return false;
    left_shift(num, MANTISSA_BITS + 1);
    uint64_t mantissa = rounded_integer(num);
    if (mantissa == UINT64_C(2) << MANTISSA_BITS) {
        mantissa >>= 1;
        if (++exp2 > EXP_MAX) return false;
    }
    uint64_t biased = mantissa >> MANTISSA_BITS == 0 ? 0 : (uint64_t)(exp2 + EXP_MAX);
    *bits = sign | biased << MANTISSA_BITS | (mantissa & ((UINT64_C(1) << MANTISSA_BITS) - 1));
    return true;
}

double val_num_to_double(const struct val_num *num)
{
    enum : uint64_t { EXP100_CLAMP = 1000 };
    struct digits value = {0};
    uint64_t bits = 0;
    double result = 0;
    if (num->number_class != FMT_NUM_ZERO) {
        value.n = val_num_decimal_digits(num, value.d, DIGITS_MAX, &value.truncated);
        // Past 10^2000 either way the double is already an infinity or zero.
        int64_t exp100 = (int64_t)(num->exp_abs < EXP100_CLAMP ? num->exp_abs : EXP100_CLAMP);
        value.point = 2 * (num->exp_negative ? -exp100 : exp100) - (int64_t)num->shift;
        trim(&value);
        (void)digits_to_bits(&value, num->number_class == FMT_NUM_NEGATIVE, &bits);
    }
    memcpy(&result, &bits, sizeof result);
    return result;
}

/* Matches word at off, ASCII case kept. */
static cn_status text_is(const struct base_src *text, uint64_t off, const char *word, bool *match)
{
    uint8_t bytes[16];
    uint32_t n = 0;
    uint64_t len = strlen(word);
    *match = false;
    if (text->len - off != len) return CN_OK;
    CN_TRY(text->read_at(text, off, bytes, (uint32_t)len, &n));
    *match = n == len && memcmp(bytes, word, len) == 0;
    return CN_OK;
}

static cn_status special_value(const struct base_src *text, uint64_t off, bool negative, double *out, bool *found)
{
    bool nan = false;
    bool inf = false;
    bool infinity = false;
    CN_TRY(text_is(text, off, "NaN", &nan));
    CN_TRY(text_is(text, off, "INF", &inf));
    CN_TRY(text_is(text, off, "Infinity", &infinity));
    *found = (nan && off == 0) || inf || infinity;
    if (nan && off == 0) *out = __builtin_nan("");
    if (inf || infinity) *out = negative ? -__builtin_inf() : __builtin_inf();
    return CN_OK;
}

/* Adds a digit or a decimal exponent step to the point without overflow; far points all mean zero or overflow. */
static int64_t point_step(int64_t point, int64_t step)
{
    int64_t sum = point + step;
    return sum > POINT_LIMIT ? POINT_LIMIT : sum < -POINT_LIMIT ? -POINT_LIMIT : sum;
}

struct float_reader {
    const struct base_src *text;
    uint64_t off;
    uint32_t len;
    uint8_t chunk[256];
};

/* The byte at the reader's position; 0 at the end. */
static cn_status peek(struct float_reader *reader, uint64_t pos, uint8_t *byte)
{
    *byte = 0;
    if (pos >= reader->text->len) return CN_OK;
    if (pos < reader->off || pos >= reader->off + reader->len) {
        reader->off = pos;
        CN_TRY(reader->text->read_at(reader->text, pos, reader->chunk, sizeof reader->chunk, &reader->len));
        if (reader->len == 0) return CN_ERR_ARGUMENT;
    }
    *byte = reader->chunk[pos - reader->off];
    return CN_OK;
}

static cn_status read_exponent(struct float_reader *reader, uint64_t pos, int64_t *exponent)
{
    uint8_t byte = 0;
    bool negative = false;
    *exponent = 0;
    CN_TRY(peek(reader, pos, &byte));
    if (byte == '+' || byte == '-') {
        negative = byte == '-';
        CN_TRY(peek(reader, ++pos, &byte));
    }
    if (pos == reader->text->len) return CN_ERR_ARGUMENT;
    for (; pos < reader->text->len; pos++) {
        CN_TRY(peek(reader, pos, &byte));
        if (byte < '0' || byte > '9') return CN_ERR_ARGUMENT;
        *exponent = point_step(*exponent * 10 > POINT_LIMIT ? POINT_LIMIT : *exponent * 10, byte - '0');
    }
    if (negative) *exponent = -*exponent;
    return CN_OK;
}

/* The first 800 significant digits of [+-](digits[.[digits]]|.digits)[(e|E)[+-]digits], the rest as a flag. */
static cn_status read_digits(struct float_reader *reader, uint64_t pos, struct digits *num)
{
    uint8_t byte = 0;
    bool point_seen = false;
    bool any_digit = false;
    for (; pos < reader->text->len; pos++) {
        CN_TRY(peek(reader, pos, &byte));
        if (byte == '.' && !point_seen) {
            point_seen = true;
            continue;
        }
        if (byte < '0' || byte > '9') break;
        any_digit = true;
        if (byte == '0' && num->n == 0) {
            if (point_seen) num->point = point_step(num->point, -1);
            continue;
        }
        if (!point_seen) num->point = point_step(num->point, 1);
        if (num->n < DIGITS_MAX)
            num->d[num->n++] = (uint8_t)(byte - '0');
        else
            num->truncated |= byte != '0';
    }
    if (!any_digit) return CN_ERR_ARGUMENT;
    if (pos < reader->text->len) {
        int64_t exponent = 0;
        if (byte != 'e' && byte != 'E') return CN_ERR_ARGUMENT;
        CN_TRY(read_exponent(reader, pos + 1, &exponent));
        num->point = point_step(num->point, exponent);
    }
    trim(num);
    return CN_OK;
}

cn_status val_float_parse(const struct base_src *text, double *out)
{
    struct float_reader reader = {.text = text};
    struct digits num = {0};
    uint8_t byte = 0;
    uint64_t pos = 0;
    bool found = false;
    *out = 0;
    CN_TRY(peek(&reader, 0, &byte));
    bool negative = byte == '-';
    if (byte == '+' || byte == '-') pos++;
    CN_TRY(special_value(text, pos, negative, out, &found));
    if (found) return CN_OK;
    CN_TRY(read_digits(&reader, pos, &num));
    uint64_t bits = 0;
    bool finite = digits_to_bits(&num, negative, &bits);
    memcpy(out, &bits, sizeof bits);
    return finite ? CN_OK : CN_ERR_ARGUMENT;
}

/* The exact decimal expansion of a finite non-zero double's magnitude. */
static void exact_digits(uint64_t bits, struct digits *num)
{
    uint64_t biased = bits >> MANTISSA_BITS & 0x7FF;
    uint64_t mantissa = bits & ((UINT64_C(1) << MANTISSA_BITS) - 1);
    if (biased != 0) mantissa |= UINT64_C(1) << MANTISSA_BITS;
    int64_t exp2 = (biased == 0 ? 1 : (int64_t)biased) - EXP_MAX - MANTISSA_BITS;
    *num = (struct digits){0};
    uint8_t reversed[20];
    uint32_t len = 0;
    for (; mantissa > 0; mantissa /= 10) reversed[len++] = (uint8_t)(mantissa % 10);
    for (uint32_t i = 0; i < len; i++) num->d[i] = reversed[len - 1 - i];
    num->n = len;
    num->point = len;
    trim(num);
    shift(num, exp2);
}

/* Keeps the first `keep` digits, rounded half to even. */
static void round_to(const struct digits *exact, uint32_t keep, struct digits *out)
{
    out->n = exact->n < keep ? exact->n : keep;
    out->point = exact->point;
    out->truncated = false;
    memcpy(out->d, exact->d, out->n);
    if (exact->n <= keep || !round_up(exact, keep)) {
        trim(out);
        return;
    }
    uint32_t i = out->n;
    while (i > 0 && out->d[i - 1] == 9) i--;
    if (i == 0) {
        out->d[0] = 1;
        out->n = 1;
        out->point++;
        return;
    }
    out->d[i - 1]++;
    out->n = i;
}

static void put_ascii(struct val_out *out, const char *text)
{
    val_out_put(out, (const uint8_t *)text, strlen(text));
}

static void put_digits(struct val_out *out, const struct digits *num, int64_t from, int64_t end)
{
    for (int64_t i = from; i < end; i++) val_out_byte(out, (uint8_t)('0' + (i < num->n ? num->d[i] : 0)));
}

/* Plain between 10^-3 and 10^7, otherwise d.dddE[-]x, always with a digit after the point. */
static void put_layout(struct val_out *out, const struct digits *num)
{
    int64_t exponent = num->point - 1;
    if (exponent >= -3 && exponent < 7) {
        if (num->point <= 0) {
            put_ascii(out, "0.");
            for (int64_t i = num->point; i < 0; i++) val_out_byte(out, '0');
            put_digits(out, num, 0, num->n);
            return;
        }
        put_digits(out, num, 0, num->point);
        val_out_byte(out, '.');
        put_digits(out, num, num->point, num->n > num->point ? num->n : num->point + 1);
        return;
    }
    put_digits(out, num, 0, 1);
    val_out_byte(out, '.');
    put_digits(out, num, 1, num->n > 1 ? num->n : 2);
    val_out_byte(out, 'E');
    if (exponent < 0) val_out_byte(out, '-');
    uint8_t reversed[4];
    uint32_t len = 0;
    for (uint64_t magnitude = exponent < 0 ? (uint64_t)-exponent : (uint64_t)exponent; len == 0 || magnitude > 0;
         magnitude /= 10)
        reversed[len++] = (uint8_t)('0' + magnitude % 10);
    while (len > 0) val_out_byte(out, reversed[--len]);
}

cn_status val_float_text(double value, struct val_sink *sink)
{
    struct val_out out = {.sink = sink};
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof bits);
    bool negative = bits >> 63 != 0;
    if (__builtin_isnan(value)) {
        put_ascii(&out, "NaN");
        return val_out_flush(&out);
    }
    if (negative) val_out_byte(&out, '-');
    if (__builtin_isinf(value)) {
        put_ascii(&out, "Infinity");
        return val_out_flush(&out);
    }
    if (value == 0) {
        put_ascii(&out, "0.0");
        return val_out_flush(&out);
    }
    // The shortest of 15, 16 or 17 significant digits that reads back to the same bits; 17 always does.
    struct digits exact;
    struct digits trial;
    uint64_t magnitude = bits & ~(UINT64_C(1) << 63);
    exact_digits(magnitude, &exact);
    uint8_t kept[17];
    uint32_t kept_n = 0;
    int64_t kept_point = 0;
    for (uint32_t keep = 15; keep <= 17; keep++) {
        uint64_t back = 0;
        round_to(&exact, keep, &trial);
        memcpy(kept, trial.d, trial.n);
        kept_n = trial.n;
        kept_point = trial.point;
        if (digits_to_bits(&trial, false, &back) && back == magnitude) break;
    }
    trial = (struct digits){.n = kept_n, .point = kept_point};
    memcpy(trial.d, kept, kept_n);
    put_layout(&out, &trial);
    return val_out_flush(&out);
}
