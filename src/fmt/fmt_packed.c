/* Packed leaf blocks: column bodies and value vectors, each written in its smallest exact encoding. */
#include "fmt_cursor.h"

#ifdef __x86_64__
#include <cpuid.h>
#include <immintrin.h>
#endif

enum : uint32_t { ROWS_MAX = FMT_BLOCK_ROWS_MAX, WIDTH_MAX = 64 };

/* Marks the loops over a packed array whose size was checked when the block was read and whose rows are at most
 * ROWS_MAX: checking every pointer step would double their time. */
#define PACKED_LOOP [[gnu::no_sanitize("pointer-overflow")]]

static uint32_t bit_width(uint64_t value)
{
    return value == 0 ? 0 : 64 - (uint32_t)__builtin_clzll(value);
}

static uint64_t packed_bytes(uint32_t count, uint32_t width)
{
    return ((uint64_t)count * width + 7) / 8;
}

/* Entry i of a VAR or DICT offset array. */
PACKED_LOOP static uint16_t offset_at(const uint8_t *offsets, uint32_t index)
{
    base_cursor cur = {offsets + 2 * (size_t)index, offsets + 2 * (size_t)index + 2};
    uint16_t offset = 0;
    bool ok = base_rd_u16le(&cur, &offset);
    CN_ASSERT(ok);
    return offset;
}

/* Packed arrays hold width-bit values, low bits first, in the fewest bytes. */
PACKED_LOOP static uint64_t bits_get(const uint8_t *packed, uint32_t index, uint32_t width)
{
    uint64_t bit = (uint64_t)index * width;
    const uint8_t *bytes = packed + bit / 8;
    uint32_t shift = (uint32_t)(bit % 8);
    uint32_t needed = (shift + width + 7) / 8;
    uint64_t value = needed == 0 ? 0 : (uint64_t)bytes[0] >> shift;
    for (uint32_t i = 1; i < needed; i++) value |= (uint64_t)bytes[i] << (8 * i - shift);
    return width == WIDTH_MAX ? value : value & (((uint64_t)1 << width) - 1);
}

PACKED_LOOP static uint64_t read_u64le_at(const uint8_t *bytes)
{
    base_cursor cur = {bytes, bytes + sizeof(uint64_t)};
    uint64_t value = 0;
    bool ok = base_rd_u64le(&cur, &value);
    CN_ASSERT(ok);
    return value;
}

/* The 8 bytes that hold the bits from bit on, moved down to bit 0. The array has at least 8 bytes: near its end they
 * are its last 8, which hold every bit up to the end. */
PACKED_LOOP static inline uint64_t word_at(const uint8_t *packed, uint64_t size, uint64_t bit)
{
    const uint64_t at = bit / 8 < size - 8 ? bit / 8 : size - 8;
    return read_u64le_at(packed + at) >> (bit - 8 * at);
}

/* bits_get for a packed array of size bytes; it uses one 8-byte load wherever a single load holds the entry. */
PACKED_LOOP static inline uint64_t bits_at(const uint8_t *packed, uint64_t size, uint32_t index, uint32_t width)
{
    if (width > 57 || size < 8) return bits_get(packed, index, width);
    return word_at(packed, size, (uint64_t)index * width) & (((uint64_t)1 << width) - 1);
}

#ifdef __x86_64__
[[gnu::target("xsave")]] static bool avx2_found(void)
{
    uint32_t a = 0, b = 0, c = 0, d = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_OSXSAVE) || !(c & bit_AVX) || (_xgetbv(0) & 6) != 6) return false;
    return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_AVX2);
}

/* The CPU and the system both keep 256-bit registers. */
static bool has_avx2(void)
{
    static _Atomic uint8_t known; // 1 no, 2 yes
    uint8_t state = atomic_load_explicit(&known, memory_order_relaxed);
    if (!state) {
        state = avx2_found() ? 2 : 1;
        atomic_store_explicit(&known, state, memory_order_relaxed);
    }
    return state == 2;
}

/* Entries [index, index + 4) of a packed array of at least 8 bytes and of width at most 57, or 64. */
PACKED_LOOP [[gnu::target("avx2"), gnu::always_inline]] static inline __m256i
four_at(const uint8_t *packed, uint64_t size, uint32_t index, uint32_t width)
{
    const uint64_t bit = (uint64_t)index * width;
    if (width == WIDTH_MAX) return _mm256_loadu_si256((const __m256i *)(const void *)(packed + bit / 8));
    const __m256i mask = _mm256_set1_epi64x((long long)((1ull << width) - 1));
    // Four entries fit in one word even with seven leading bits.
    if (4 * width <= 64 - 7) {
        const __m256i shifts = _mm256_set_epi64x(3 * width, 2 * width, width, 0);
        const __m256i word = _mm256_set1_epi64x((long long)word_at(packed, size, bit));
        return _mm256_and_si256(_mm256_srlv_epi64(word, shifts), mask);
    }
    const __m256i words = _mm256_set_epi64x(
        (long long)word_at(packed, size, bit + 3ull * width), (long long)word_at(packed, size, bit + 2ull * width),
        (long long)word_at(packed, size, bit + width), (long long)word_at(packed, size, bit));
    return _mm256_and_si256(words, mask);
}

/* Unpacks the first entries for unpack, a multiple of four, and returns how many it did. */
PACKED_LOOP [[gnu::target("avx2")]] static uint32_t unpack_fours(const uint8_t *packed, uint64_t size, uint32_t first,
                                                                 uint32_t n, uint32_t width, uint64_t base,
                                                                 uint64_t *out)
{
    const __m256i add = _mm256_set1_epi64x((long long)base);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4)
        _mm256_storeu_si256((__m256i *)(void *)(out + i),
                            _mm256_add_epi64(four_at(packed, size, first + i, width), add));
    return i;
}

/* Sets bit i of mask for each entry first + i with entry - low <= range, over the first rows, a multiple of four;
 * returns how many rows it covered. */
PACKED_LOOP [[gnu::target("avx2")]] static uint32_t mask_fours(const uint8_t *packed, uint64_t size, uint32_t first,
                                                               uint32_t n, uint32_t width, uint64_t low, uint64_t range,
                                                               uint64_t *mask)
{
    const __m256i sign = _mm256_set1_epi64x(INT64_MIN);
    const __m256i from = _mm256_set1_epi64x((long long)(low ^ 1ull << 63));
    const __m256i most = _mm256_xor_si256(_mm256_set1_epi64x((long long)range), sign);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        // Subtracting low with its top bit flipped flips the difference's: unsigned order becomes signed order.
        const __m256i off = _mm256_sub_epi64(four_at(packed, size, first + i, width), from);
        const uint32_t above = (uint32_t)_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpgt_epi64(off, most)));
        mask[i / 64] |= (uint64_t)(above ^ 15) << (i % 64);
    }
    return i;
}
#endif

/* Unpacks entries [first, first + n) of a packed array of size bytes, each added to base. */
PACKED_LOOP static void unpack(const uint8_t *packed, uint64_t size, uint32_t first, uint32_t n, uint32_t width,
                               uint64_t base, uint64_t *out)
{
    uint32_t i = 0;
#ifdef __x86_64__
    if (width <= 57 && size >= 8 && has_avx2()) i = unpack_fours(packed, size, first, n, width, base, out);
#endif
    for (; i < n; i++) out[i] = base + bits_at(packed, size, first + i, width);
}

/* Eight plain bytes a row, not packed offsets from base. */
static bool raw_words(const struct fmt_numbers *v)
{
    return v->tag == FMT_TAG_FLOAT || v->tag == FMT_TAG_DATE;
}

PACKED_LOOP static uint64_t fmt_number_at(const struct fmt_numbers *v, uint32_t row)
{
    uint32_t i = v->first + row;
    if (raw_words(v)) return read_u64le_at(v->data + 8 * (size_t)i);
    return v->base + bits_at(v->data, packed_bytes(v->count, v->width), i, v->width);
}

PACKED_LOOP struct fmt_value_ref fmt_entry_at(const struct fmt_numbers *v, uint32_t code)
{
    const uint16_t start = offset_at(v->offsets, code - 1), end = offset_at(v->offsets, code);
    return (struct fmt_value_ref){{v->entries + start + 1, (uint64_t)end - start - 1}, code, v->entries[start]};
}

PACKED_LOOP uint32_t fmt_string_code(const struct fmt_numbers *v, cn_slice text)
{
    // Validated strings use the shortest LEB128 lengths, so the entry size determines the text size.
    const uint32_t head = 1 + base_leb128_size(text.len);
    uint32_t start = 0;
    for (uint32_t code = 1; code <= v->n_dict; code++) {
        const uint32_t end = offset_at(v->offsets, code);
        if (end - start >= head && end - start - head == text.len &&
            (!text.len ||
             (v->entries[end - 1] == text.ptr[text.len - 1] && !memcmp(v->entries + start + head, text.ptr, text.len))))
            return code;
        start = end;
    }
    return 0;
}

PACKED_LOOP struct fmt_value_ref fmt_value_at(const struct fmt_numbers *v, uint32_t row)
{
    if (v->tag == FMT_TAG_DATE)
        return (struct fmt_value_ref){{v->data + 8 * (size_t)(v->first + row), 8}, 0, FMT_TAG_DATE};
    const uint64_t number = fmt_number_at(v, row);
    if (v->tag == FMT_TAG_STRING) return fmt_entry_at(v, (uint32_t)number);
    if (v->tag == FMT_TAG_TRUE) return (struct fmt_value_ref){.tag = number ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    return (struct fmt_value_ref){.scalar = number, .tag = v->tag};
}

PACKED_LOOP void fmt_numbers_read(const struct fmt_numbers *v, uint32_t at, uint32_t n, uint64_t *out)
{
    if (raw_words(v)) {
        memcpy(out, v->data + 8 * (size_t)(v->first + at), 8 * (size_t)n);
        return;
    }
    unpack(v->data, packed_bytes(v->count, v->width), v->first + at, n, v->width, v->base, out);
}

PACKED_LOOP void fmt_numbers_pick(const struct fmt_numbers *v, uint32_t at, const uint16_t *sel, uint32_t n,
                                  uint64_t *out)
{
    const uint64_t size = packed_bytes(v->count, v->width);
    if (raw_words(v)) {
        for (uint32_t i = 0; i < n; i++) out[i] = read_u64le_at(v->data + 8 * (size_t)(v->first + at + sel[i]));
        return;
    }
    // The rows are picked densely, so unpacking the whole stretch and taking the picked ones costs less than one load
    // for each.
    const uint32_t span = n ? sel[n - 1] + 1u : 0;
    if (span <= FMT_BLOCK_ROWS_MAX && 2 * n >= span) {
        // Written before it is read, so it needs no zero fill on each call.
        __attribute__((uninitialized)) uint64_t all[FMT_BLOCK_ROWS_MAX];
        unpack(v->data, size, v->first + at, span, v->width, v->base, all);
        for (uint32_t i = 0; i < n; i++) out[i] = all[sel[i]];
        return;
    }
    for (uint32_t i = 0; i < n; i++) out[i] = v->base + bits_at(v->data, size, v->first + at + sel[i], v->width);
}

PACKED_LOOP void fmt_numbers_mask(const struct fmt_numbers *v, uint32_t at, uint32_t n, int64_t lo, int64_t hi,
                                  uint64_t mask[FMT_MASK_WORDS])
{
    memset(mask, 0, FMT_MASK_WORDS * sizeof *mask);
    if (lo > hi) return;
    // value - lo <= hi - lo, modulo 2^64, is the same as lo <= value <= hi in signed order.
    const uint64_t range = (uint64_t)hi - (uint64_t)lo;
    uint32_t i = 0;
#ifdef __x86_64__
    const uint32_t width = raw_words(v) ? WIDTH_MAX : v->width;
    const uint64_t size = packed_bytes(v->count, width);
    if ((width <= 57 || width == WIDTH_MAX) && size >= 8 && has_avx2())
        i = mask_fours(v->data, size, v->first + at, n, width, (uint64_t)lo - (raw_words(v) ? 0 : v->base), range,
                       mask);
#endif
    for (; i < n; i++) mask[i / 64] |= (uint64_t)(fmt_number_at(v, at + i) - (uint64_t)lo <= range) << (i % 64);
}

static void bits_put(uint8_t *packed, uint32_t index, uint32_t width, uint64_t value)
{
    uint64_t bit = (uint64_t)index * width;
    for (uint32_t done = 0; done < width;) {
        uint32_t shift = (uint32_t)(bit % 8);
        uint32_t take = 8 - shift < width - done ? 8 - shift : width - done;
        packed[bit / 8] |= (uint8_t)(((value >> done) & ((1u << take) - 1)) << shift);
        bit += take;
        done += take;
    }
}

/* The unused bits of the last byte must be zero, so that every packed array has a single encoding. */
static bool packed_read(base_cursor *cur, uint32_t count, uint32_t width, const uint8_t **packed)
{
    uint64_t size = packed_bytes(count, width);
    if (width > WIDTH_MAX || !base_rd_bytes(cur, size, packed)) return false;
    uint32_t used = (uint32_t)((uint64_t)count * width % 8);
    return used == 0 || ((*packed)[size - 1] >> used) == 0;
}

/* Writes the width byte, then zeroes the packed area that bits_put fills. */
static bool packed_reserve(base_wcursor *cur, uint32_t count, uint32_t width, uint8_t **packed)
{
    if (!base_wr_u8(cur, (uint8_t)width)) return false;
    *packed = cur->p;
    return fmt_wr_zeros(cur, packed_bytes(count, width));
}

/* The index of the smallest size, the lower one on a tie; count when every size is UINT64_MAX (no encoding applies). */
static uint32_t smallest(const uint64_t *sizes, uint32_t count)
{
    uint32_t best = count;
    for (uint32_t i = 0; i < count; i++)
        if (sizes[i] != UINT64_MAX && (best == count || sizes[i] < sizes[best])) best = i;
    return best;
}

/* Fills column[1, n_rows) from one column body; column[0] holds the value of the first tuple. */
PACKED_LOOP static bool column_read(base_cursor *cur, uint64_t *column, uint32_t n_rows)
{
    uint8_t enc = 0;
    uint8_t width = 0;
    uint64_t base = 0;
    const uint8_t *packed = nullptr;
    uint32_t rest = n_rows - 1;
    if (!base_rd_u8(cur, &enc)) return false;
    switch (enc) {
    case FMT_ENC_CONST:
        for (uint32_t i = 1; i < n_rows; i++) column[i] = column[0];
        return true;
    case FMT_ENC_FOR:
    case FMT_ENC_DFOR:
        if (!base_rd_leb128(cur, &base) || !base_rd_u8(cur, &width) || (enc == FMT_ENC_FOR && width == 0) ||
            !packed_read(cur, rest, width, &packed))
            return false;
        if (width == 0) {
            uint64_t delta = 0;
            if (ckd_mul(&delta, base, rest) || delta > UINT64_MAX - column[0]) return false;
            for (uint64_t i = 1, value = column[0] + base; i < n_rows; i++, value += base) column[i] = value;
            return true;
        }
        // The largest sum that the widths allow fits, so no sum below needs its own check.
        const uint64_t most = width < WIDTH_MAX ? (1ull << width) - 1 : UINT64_MAX;
        uint64_t step = 0, all = 0;
        if (enc == FMT_ENC_FOR
                ? !ckd_add(&step, base, most)
                : !ckd_add(&step, base, most) && !ckd_mul(&all, step, rest) && !ckd_add(&all, all, column[0])) {
            unpack(packed, packed_bytes(rest, width), 0, rest, width, base, column + 1);
            for (uint32_t i = 1; enc == FMT_ENC_DFOR && i < n_rows; i++) column[i] += column[i - 1];
            return true;
        }
        for (uint32_t i = 1; i < n_rows; i++) {
            const uint64_t add = bits_at(packed, packed_bytes(rest, width), i - 1, width);
            if (enc == FMT_ENC_FOR ? ckd_add(&column[i], base, add)
                                   : ckd_add(&column[i], column[i - 1], base) || ckd_add(&column[i], column[i], add))
                return false;
        }
        return true;
    case FMT_ENC_RLE:
        for (uint32_t row = 1; row < n_rows;) {
            uint64_t value = 0;
            uint64_t run = 0;
            if (!base_rd_leb128(cur, &value) || !base_rd_leb128(cur, &run) || run == 0 || run > n_rows - row)
                return false;
            for (uint64_t i = 0; i < run; i++) column[row++] = value;
        }
        return true;
    default: return false;
    }
}

struct column_plan {
    uint64_t sizes[FMT_ENC_RLE + 1];
    uint64_t min;
    uint64_t min_delta;
    uint32_t for_width;
    uint32_t dfor_width;
};

/* Whether an RLE run of column[1, n_rows) ends at row. */
static bool run_ends_at(const uint64_t *column, uint32_t n_rows, uint32_t row)
{
    return row + 1 == n_rows || column[row + 1] != column[row];
}

static void column_plan_make(const uint64_t *column, uint32_t n_rows, struct column_plan *plan)
{
    *plan = (struct column_plan){.min = UINT64_MAX, .min_delta = UINT64_MAX};
    uint64_t max = 0;
    uint64_t max_delta = 0;
    bool all_first = true;
    bool rising = true;
    uint64_t rle_bytes = 0;
    for (uint32_t i = 1, run_start = 1; i < n_rows; i++) {
        uint64_t value = column[i];
        all_first = all_first && value == column[0];
        plan->min = value < plan->min ? value : plan->min;
        max = value > max ? value : max;
        rising = rising && value >= column[i - 1];
        uint64_t delta = value - column[i - 1];
        plan->min_delta = rising && delta < plan->min_delta ? delta : plan->min_delta;
        max_delta = rising && delta > max_delta ? delta : max_delta;
        if (run_ends_at(column, n_rows, i)) {
            rle_bytes += base_leb128_size(value) + base_leb128_size(i + 1 - run_start);
            run_start = i + 1;
        }
    }
    uint32_t rest = n_rows - 1;
    for (uint32_t enc = 0; enc <= FMT_ENC_RLE; enc++) plan->sizes[enc] = UINT64_MAX;
    if (all_first) plan->sizes[FMT_ENC_CONST] = 1;
    if (rest == 0) return;
    plan->for_width = bit_width(max - plan->min) ? bit_width(max - plan->min) : 1;
    plan->sizes[FMT_ENC_FOR] = 2 + base_leb128_size(plan->min) + packed_bytes(rest, plan->for_width);
    if (rising) {
        plan->dfor_width = bit_width(max_delta - plan->min_delta);
        plan->sizes[FMT_ENC_DFOR] = 2 + base_leb128_size(plan->min_delta) + packed_bytes(rest, plan->dfor_width);
    }
    plan->sizes[FMT_ENC_RLE] = 1 + rle_bytes;
}

/* Write the column body in smallest encoding. */
static bool column_encode(base_wcursor *cur, const uint64_t *column, uint32_t n_rows)
{
    struct column_plan plan;
    column_plan_make(column, n_rows, &plan);
    uint8_t enc = (uint8_t)smallest(plan.sizes, FMT_ENC_RLE + 1);
    uint8_t *packed = nullptr;
    bool ok = base_wr_u8(cur, enc);
    switch (enc) {
    case FMT_ENC_FOR:
        ok = ok && base_wr_leb128(cur, plan.min) && packed_reserve(cur, n_rows - 1, plan.for_width, &packed);
        for (uint32_t i = 1; ok && i < n_rows; i++) bits_put(packed, i - 1, plan.for_width, column[i] - plan.min);
        return ok;
    case FMT_ENC_DFOR:
        ok = ok && base_wr_leb128(cur, plan.min_delta) && packed_reserve(cur, n_rows - 1, plan.dfor_width, &packed);
        for (uint32_t i = 1; ok && i < n_rows; i++)
            bits_put(packed, i - 1, plan.dfor_width, column[i] - column[i - 1] - plan.min_delta);
        return ok;
    case FMT_ENC_RLE:
        for (uint32_t i = 1, run_start = 1; ok && i < n_rows; i++) {
            if (!run_ends_at(column, n_rows, i)) continue;
            ok = base_wr_leb128(cur, column[i]) && base_wr_leb128(cur, i + 1 - run_start);
            run_start = i + 1;
        }
        return ok;
    default: return ok;
    }
}

/* One block has a single byte form, so a column body must be the one that column_encode writes for the decoded column.
 * Since the body decoded to the column, its packed entries and runs are those of the column. It is therefore the
 * writer's body when its encoding and size are the ones that the writer picks, with the writer's base and width for FOR
 * and DFOR. A run cut in two, or a base or count in more bytes than it needs, makes the body longer. */
static bool column_canonical(const uint8_t *body, size_t len, const uint64_t *column, uint32_t n_rows)
{
    struct column_plan plan;
    column_plan_make(column, n_rows, &plan);
    const uint32_t enc = smallest(plan.sizes, FMT_ENC_RLE + 1);
    if (body[0] != enc || plan.sizes[enc] != len) return false;
    if (enc != FMT_ENC_FOR && enc != FMT_ENC_DFOR) return true;
    base_cursor cur = {body + 1, body + len};
    uint64_t base = 0;
    uint8_t width = 0;
    return base_rd_leb128(&cur, &base) && base_rd_u8(&cur, &width) &&
           base == (enc == FMT_ENC_FOR ? plan.min : plan.min_delta) &&
           width == (enc == FMT_ENC_FOR ? plan.for_width : plan.dfor_width);
}

static bool fixed_vector_tag(uint8_t tag)
{
    switch (tag) {
    case FMT_TAG_DATE:
    case FMT_TAG_LOCAL_TIME:
    case FMT_TAG_TIME:
    case FMT_TAG_LOCAL_DATETIME:
    case FMT_TAG_DATETIME:
    case FMT_TAG_DURATION:
    case FMT_TAG_UUID:
    case FMT_TAG_MERGE_SUM: return true;
    default: return false;
    }
}

/* Where the parts of a parsed value vector lie in the page. */
struct vector_view {
    const uint8_t *offsets;
    const uint8_t *data;
    const uint8_t *packed;
    uint64_t min;
    uint32_t width;
    uint32_t n_dict;
    uint8_t venc;
    uint8_t tag;
    uint16_t codes[ROWS_MAX];
};

/* Reads the offsets, which start from 0 and give each entry one value encoding of 1 to 1,000 bytes, and then the
 * entries. */
static bool entries_read(base_cursor *cur, uint32_t n_entries, struct vector_view *view)
{
    if (!base_rd_bytes(cur, 2 * ((uint64_t)n_entries + 1), &view->offsets) || offset_at(view->offsets, 0) != 0)
        return false;
    for (uint32_t i = 0; i < n_entries; i++) {
        uint16_t start = offset_at(view->offsets, i);
        uint16_t end = offset_at(view->offsets, i + 1);
        if (end <= start || (uint32_t)(end - start) > FMT_INLINE_VALUE_MAX) return false;
    }
    return base_rd_bytes(cur, offset_at(view->offsets, n_entries), &view->data);
}

PACKED_LOOP static bool vector_read(base_cursor *cur, uint32_t n_rows, struct vector_view *view)
{
    *view = (struct vector_view){0};
    uint8_t width = 0;
    uint16_t n_dict = 0;
    bool ok = base_rd_u8(cur, &view->venc);
    switch (view->venc) {
    case FMT_VENC_INT_FOR:
        ok = ok && base_rd_u64le(cur, &view->min) && base_rd_u8(cur, &width) &&
             packed_read(cur, n_rows, width, &view->packed);
        break;
    case FMT_VENC_F64_RAW: ok = ok && base_rd_bytes(cur, (uint64_t)n_rows * 8, &view->data); break;
    case FMT_VENC_BOOL_BITS: ok = ok && packed_read(cur, n_rows, 1, &view->packed); break;
    case FMT_VENC_FIXED:
        ok = ok && base_rd_u8(cur, &view->tag) && base_rd_u8(cur, &width) && fixed_vector_tag(view->tag) &&
             width == (fmt_value_head_layout(view->tag) & FMT_HEAD_FIXED_MASK) &&
             base_rd_bytes(cur, (uint64_t)n_rows * width, &view->data);
        break;
    case FMT_VENC_VAR: ok = ok && entries_read(cur, n_rows, view); break;
    case FMT_VENC_DICT:
        ok = ok && base_rd_u16le(cur, &n_dict) && entries_read(cur, n_dict, view) && base_rd_u8(cur, &width) &&
             packed_read(cur, n_rows, width, &view->packed);
        for (uint32_t i = 0; ok && i < n_rows; i++) {
            const uint64_t code = bits_at(view->packed, packed_bytes(n_rows, width), i, width);
            if (code >= n_dict) return false;
            view->codes[i] = (uint16_t)code;
        }
        break;
    default: ok = false;
    }
    view->width = width;
    view->n_dict = n_dict;
    return ok;
}

PACKED_LOOP static struct fmt_value_ref entry_at(const struct vector_view *view, uint32_t index)
{
    uint16_t start = offset_at(view->offsets, index);
    uint16_t end = offset_at(view->offsets, index + 1);
    return (struct fmt_value_ref){{view->data + start + 1, (uint64_t)end - start - 1}, 0, view->data[start]};
}

PACKED_LOOP static struct fmt_value_ref vector_get(const struct vector_view *view, uint32_t row, uint32_t n_rows)
{
    switch (view->venc) {
    case FMT_VENC_INT_FOR:
        return (struct fmt_value_ref){{nullptr, 0},
                                      view->min +
                                          bits_at(view->packed, packed_bytes(n_rows, view->width), row, view->width),
                                      FMT_TAG_INTEGER};
    case FMT_VENC_F64_RAW:
        return (struct fmt_value_ref){{nullptr, 0}, read_u64le_at(view->data + 8 * (size_t)row), FMT_TAG_FLOAT};
    case FMT_VENC_BOOL_BITS:
        return (struct fmt_value_ref){{nullptr, 0}, 0, bits_get(view->packed, row, 1) ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    case FMT_VENC_FIXED:
        return (struct fmt_value_ref){{view->data + (uint64_t)row * view->width, view->width}, 0, view->tag};
    case FMT_VENC_VAR: return entry_at(view, row);
    default: {
        uint32_t code = view->codes[row];
        struct fmt_value_ref value = entry_at(view, code);
        if (value.tag == FMT_TAG_STRING) value.scalar = code + 1;
        return value;
    }
    }
}

/* The encoding body of a value: the borrowed body, or the 8 scalar bytes of an integer or a float. */
static cn_slice value_body(const struct fmt_value_ref *value, uint8_t scalar[8])
{
    if (value->body.len != 0 || (value->tag != FMT_TAG_INTEGER && value->tag != FMT_TAG_FLOAT)) return value->body;
    for (uint32_t i = 0; i < 8; i++) scalar[i] = (uint8_t)(value->scalar >> (8 * i));
    return (cn_slice){scalar, 8};
}

/* A stored value is never unbound, and a large value that it names is a database one. */
static bool value_valid(const struct fmt_value_ref *value)
{
    uint8_t bytes[8];
    base_cursor lob_bytes = {value->body.ptr, value->body.ptr + value->body.len};
    struct fmt_lob lob;
    return value->tag != FMT_TAG_UNBOUND && fmt_value_body_valid(value->tag, value_body(value, bytes)) &&
           (value->tag != FMT_TAG_LOB_REF || fmt_lob_decode(&lob_bytes, &lob));
}

static bool value_same(const struct fmt_value_ref *left, const struct fmt_value_ref *right)
{
    uint8_t left_scalar[8];
    uint8_t right_scalar[8];
    cn_slice left_body = value_body(left, left_scalar);
    cn_slice right_body = value_body(right, right_scalar);
    return left->tag == right->tag && left_body.len == right_body.len &&
           (left_body.len == 0 || memcmp(left_body.ptr, right_body.ptr, left_body.len) == 0);
}

static bool value_scalar(const struct fmt_value_ref *value, uint8_t tag, uint64_t *scalar)
{
    uint8_t bytes[8];
    cn_slice body = value_body(value, bytes);
    if (value->tag != tag || body.len != 8) return false;
    *scalar = read_u64le_at(body.ptr);
    return true;
}

/* The row of a keyspace in the packed payload table: whether its leaves are packed, its column count and number of key
 * columns, and whether its blocks carry a value vector (all from the registry), then the encodings that the vector may
 * take and the tags that its values may have, as bit sets. */
struct payload_form {
    bool packed;
    uint8_t arity;
    uint8_t key_cols;
    bool has_value;
    uint32_t vencs;
    uint32_t tags;
};

static struct payload_form payload_form(uint16_t keyspace)
{
    enum : uint32_t {
        ALL_VENCS = (2u << FMT_VENC_DICT) - (1u << FMT_VENC_INT_FOR),
        NOT_PROPERTY = (1u << FMT_TAG_RDF_TRIPLE) | (1u << FMT_TAG_LOB_REF) | (1u << FMT_TAG_UNBOUND) |
            (1u << FMT_TAG_MERGE_SUM),
        PROPERTY_TAGS = ((2u << FMT_TAG_MERGE_SUM) - 1) & ~NOT_PROPERTY,
        TERM_TAGS = (1u << FMT_TAG_IRI) | (1u << FMT_TAG_BLANK_NODE) | (1u << FMT_TAG_RDF_LITERAL),
    };
    const struct fmt_keyspace_info *info = fmt_keyspace(keyspace);
    if (info == nullptr || info->leaf_kind != FMT_PAGE_LEAF_PACKED) return (struct payload_form){0};
    struct payload_form form = {true, info->arity, info->key_cols, info->has_value, 0, 0};
    switch (keyspace) {
    case FMT_KS_NPROP:
    case FMT_KS_EPROP: form.vencs = ALL_VENCS, form.tags = PROPERTY_TAGS; break;
    case FMT_KS_ID2TERM: form.vencs = (1u << FMT_VENC_VAR) | (1u << FMT_VENC_DICT), form.tags = TERM_TAGS; break;
    case FMT_KS_FT_POST:
    case FMT_KS_FT_DOC: form.vencs = 1u << FMT_VENC_VAR, form.tags = 1u << FMT_TAG_BYTES; break;
    case FMT_KS_STATDELTA:
    case FMT_KS_FT_STAT: form.vencs = 1u << FMT_VENC_FIXED, form.tags = 1u << FMT_TAG_MERGE_SUM; break;
    default: break;
    }
    return form;
}

/* A value fits its row when its tag does; a large-value reference is judged by the tag of its content. */
static bool form_holds(struct payload_form form, const struct fmt_value_ref *value)
{
    uint8_t tag = value->tag;
    struct fmt_lob lob;
    base_cursor lob_bytes = {value->body.ptr, value->body.ptr + value->body.len};
    if (tag == FMT_TAG_LOB_REF && fmt_lob_decode(&lob_bytes, &lob)) tag = lob.inner_tag;
    return tag < 32 && (form.tags >> tag & 1);
}

/* A large value belongs to exactly one tree entry, so no two rows of a block name the same root page. The values were
 * checked first, so a reference is 32 bytes. For entries of other blocks, bt keeps them apart: it frees a value with
 * its entry, and drain copies it. */
static bool lob_shared(const struct fmt_value_ref *values, uint32_t n_rows)
{
    for (uint32_t i = 0; i < n_rows; i++)
        for (uint32_t j = 0; j < i && values[i].tag == FMT_TAG_LOB_REF; j++)
            if (values[j].tag == FMT_TAG_LOB_REF && memcmp(values[i].body.ptr, values[j].body.ptr, 8) == 0) return true;
    return false;
}

struct vector_plan {
    uint64_t sizes[FMT_VENC_DICT + 1];
    int64_t min;
    int64_t max;
    uint32_t n_dict;
    uint8_t dict_rows[ROWS_MAX];
    uint8_t codes[ROWS_MAX];
};

/* The sizes of the encodings that the keyspace allows and that hold every value. There are none when a value is not a
 * valid value encoding, does not have a tag of the keyspace, or shares a large value with another row. DICT entries are
 * in first-use order. */
static void vector_plan_make(const struct fmt_value_ref *values, uint32_t n_rows, uint16_t keyspace,
                             struct vector_plan *plan)
{
    *plan = (struct vector_plan){.min = INT64_MAX, .max = INT64_MIN};
    struct payload_form form = payload_form(keyspace);
    uint8_t fixed_width = (uint8_t)(fmt_value_head_layout(values[0].tag) & FMT_HEAD_FIXED_MASK);
    bool all_int = true;
    bool all_float = true;
    bool all_bool = true;
    bool all_fixed = fixed_vector_tag(values[0].tag);
    bool encodable = true;
    uint64_t var_bytes = 0;
    uint64_t dict_bytes = 0;
    uint8_t slots[2 * ROWS_MAX] = {0};
    for (uint32_t i = 0; i < n_rows; i++) {
        const struct fmt_value_ref *value = &values[i];
        uint64_t scalar = 0;
        uint8_t bytes[8];
        if (value_scalar(value, FMT_TAG_INTEGER, &scalar)) {
            plan->min = (int64_t)scalar < plan->min ? (int64_t)scalar : plan->min;
            plan->max = (int64_t)scalar > plan->max ? (int64_t)scalar : plan->max;
        } else {
            all_int = false;
        }
        all_float = all_float && value_scalar(value, FMT_TAG_FLOAT, &scalar);
        all_bool = all_bool && (value->tag == FMT_TAG_FALSE || value->tag == FMT_TAG_TRUE) && value->body.len == 0;
        all_fixed = all_fixed && value->tag == values[0].tag && value->body.len == fixed_width;
        cn_slice body = value_body(value, bytes);
        uint64_t body_len = body.len;
        encodable = encodable && body_len < FMT_INLINE_VALUE_MAX && value_valid(value) && form_holds(form, value);
        uint64_t entry = encodable ? 1 + body_len : 0;
        var_bytes += entry;
        // Keeps first-use order, including for scalars supplied as encoded bytes.
        uint32_t slot = (body_len ? base_crc32c(value->tag, body.ptr, body_len) : value->tag) % sizeof slots;
        while (slots[slot] && !value_same(&values[plan->dict_rows[slots[slot] - 1]], value))
            slot = (slot + 1) % sizeof slots;
        uint32_t code = slots[slot] ? (uint32_t)slots[slot] - 1 : plan->n_dict;
        if (code == plan->n_dict) {
            slots[slot] = (uint8_t)(code + 1);
            plan->dict_rows[plan->n_dict++] = (uint8_t)i;
            dict_bytes += entry;
        }
        plan->codes[i] = (uint8_t)code;
    }
    for (uint32_t venc = 0; venc <= FMT_VENC_DICT; venc++) plan->sizes[venc] = UINT64_MAX;
    if (!encodable || lob_shared(values, n_rows)) return;
    if (all_int)
        plan->sizes[FMT_VENC_INT_FOR] = 10 + packed_bytes(n_rows, bit_width((uint64_t)plan->max - (uint64_t)plan->min));
    if (all_float) plan->sizes[FMT_VENC_F64_RAW] = 1 + (uint64_t)n_rows * 8;
    if (all_bool) plan->sizes[FMT_VENC_BOOL_BITS] = 1 + packed_bytes(n_rows, 1);
    if (all_fixed) plan->sizes[FMT_VENC_FIXED] = 3 + (uint64_t)n_rows * fixed_width;
    if (var_bytes <= UINT16_MAX) plan->sizes[FMT_VENC_VAR] = 1 + 2 * ((uint64_t)n_rows + 1) + var_bytes;
    if (dict_bytes <= UINT16_MAX)
        plan->sizes[FMT_VENC_DICT] =
            4 + 2 * ((uint64_t)plan->n_dict + 1) + dict_bytes + packed_bytes(n_rows, bit_width(plan->n_dict - 1));
    for (uint32_t venc = 0; venc <= FMT_VENC_DICT; venc++)
        if ((form.vencs >> venc & 1) == 0) plan->sizes[venc] = UINT64_MAX;
}

/* Writes the offsets and then the value encodings of values[rows[i]], or of values[i] when rows is nullptr. */
static bool entries_write(base_wcursor *cur, const struct fmt_value_ref *values, const uint8_t *rows, uint32_t count)
{
    uint8_t bytes[8];
    uint16_t offset = 0;
    bool ok = base_wr_u16le(cur, 0);
    for (uint32_t i = 0; ok && i < count; i++) {
        offset = (uint16_t)(offset + 1 + value_body(&values[rows ? rows[i] : i], bytes).len);
        ok = base_wr_u16le(cur, offset);
    }
    for (uint32_t i = 0; ok && i < count; i++) {
        const struct fmt_value_ref *value = &values[rows ? rows[i] : i];
        cn_slice body = value_body(value, bytes);
        ok = base_wr_u8(cur, value->tag) && base_wr_bytes(cur, body.ptr, body.len);
    }
    return ok;
}

/* Writes the value vector in the smallest encoding that the keyspace allows; false when no encoding holds the
 * values. */
static bool vector_encode(base_wcursor *cur, const struct fmt_value_ref *values, uint32_t n_rows, uint16_t keyspace)
{
    struct vector_plan plan;
    vector_plan_make(values, n_rows, keyspace, &plan);
    uint8_t venc = (uint8_t)smallest(plan.sizes, FMT_VENC_DICT + 1);
    uint8_t *packed = nullptr;
    uint32_t width = 0;
    uint64_t scalar = 0;
    bool ok = venc <= FMT_VENC_DICT && base_wr_u8(cur, venc);
    switch (venc) {
    case FMT_VENC_INT_FOR:
        width = bit_width((uint64_t)plan.max - (uint64_t)plan.min);
        ok = ok && base_wr_u64le(cur, (uint64_t)plan.min) && packed_reserve(cur, n_rows, width, &packed);
        for (uint32_t i = 0; ok && i < n_rows; i++) {
            ok = value_scalar(&values[i], FMT_TAG_INTEGER, &scalar);
            bits_put(packed, i, width, scalar - (uint64_t)plan.min);
        }
        return ok;
    case FMT_VENC_F64_RAW:
        for (uint32_t i = 0; ok && i < n_rows; i++)
            ok = value_scalar(&values[i], FMT_TAG_FLOAT, &scalar) && base_wr_u64le(cur, scalar);
        return ok;
    case FMT_VENC_BOOL_BITS:
        packed = cur->p;
        ok = ok && fmt_wr_zeros(cur, packed_bytes(n_rows, 1));
        for (uint32_t i = 0; ok && i < n_rows; i++) bits_put(packed, i, 1, values[i].tag == FMT_TAG_TRUE);
        return ok;
    case FMT_VENC_FIXED:
        width = (uint32_t)(fmt_value_head_layout(values[0].tag) & FMT_HEAD_FIXED_MASK);
        ok = ok && base_wr_u8(cur, values[0].tag) && base_wr_u8(cur, (uint8_t)width);
        for (uint32_t i = 0; ok && i < n_rows; i++) ok = base_wr_bytes(cur, values[i].body.ptr, width);
        return ok;
    case FMT_VENC_VAR: return ok && entries_write(cur, values, nullptr, n_rows);
    case FMT_VENC_DICT:
        width = bit_width(plan.n_dict - 1);
        ok = ok && base_wr_u16le(cur, (uint16_t)plan.n_dict) &&
             entries_write(cur, values, plan.dict_rows, plan.n_dict) && packed_reserve(cur, n_rows, width, &packed);
        for (uint32_t i = 0; ok && i < n_rows; i++) bits_put(packed, i, width, plan.codes[i]);
        return ok;
    default: return false;
    }
}

/* Whether a decoded vector of size bytes is the one that vector_encode writes for its values: the same encoding and
 * width, the INT_FOR minimum, and DICT entries in first-use order without duplicates or unused ones. An INT_FOR row
 * whose min + v exceeds INT64_MAX wraps to min + v - 2^64, which is below min, so the minimum check refuses every
 * overflow. */
static bool vector_canonical(const struct vector_view *view, const struct fmt_value_ref *values, uint32_t n_rows,
                             uint16_t keyspace, uint64_t size)
{
    struct vector_plan plan;
    vector_plan_make(values, n_rows, keyspace, &plan);
    bool same = smallest(plan.sizes, FMT_VENC_DICT + 1) == view->venc && plan.sizes[view->venc] == size;
    if (view->venc == FMT_VENC_INT_FOR)
        same = same && view->min == (uint64_t)plan.min &&
               view->width == bit_width((uint64_t)plan.max - (uint64_t)plan.min);
    if (view->venc == FMT_VENC_DICT) {
        same = same && view->n_dict == plan.n_dict && view->width == bit_width(plan.n_dict - 1);
        for (uint32_t i = 0; same && i < n_rows; i++) same = view->codes[i] == plan.codes[i];
    }
    return same;
}

static bool rows_valid(uint32_t n_rows)
{
    return n_rows >= 1 && n_rows <= ROWS_MAX;
}

static bool keys_increasing(const struct fmt_block *block, uint32_t n_rows, uint8_t key_cols)
{
    for (uint32_t i = 1; i < n_rows; i++) {
        uint32_t col = 0;
        while (col < key_cols && block->columns[col][i] == block->columns[col][i - 1]) col++;
        if (col == key_cols || block->columns[col][i] < block->columns[col][i - 1]) return false;
    }
    return true;
}

/* The vector of an already checked block, left packed. Returns false, with nothing read, for a vector that no tag of
 * fmt_numbers names. */
PACKED_LOOP static bool vector_borrow(base_cursor *input, uint32_t n_rows, struct fmt_numbers *out)
{
    base_cursor cur = *input;
    struct fmt_numbers view = {.count = n_rows};
    uint8_t venc = 0, tag = 0;
    if (!base_rd_u8(&cur, &venc)) return false;
    switch (venc) {
    case FMT_VENC_INT_FOR:
        view.tag = FMT_TAG_INTEGER;
        if (!base_rd_u64le(&cur, &view.base) || !base_rd_u8(&cur, &view.width)) return false;
        break;
    case FMT_VENC_F64_RAW: view.tag = FMT_TAG_FLOAT; break;
    case FMT_VENC_BOOL_BITS:
        view.tag = FMT_TAG_TRUE;
        view.width = 1;
        break;
    case FMT_VENC_FIXED:
        if (!base_rd_u8(&cur, &tag) || tag != FMT_TAG_DATE || !base_rd_u8(&cur, &view.width) || view.width != 8)
            return false;
        view.tag = FMT_TAG_DATE;
        break;
    case FMT_VENC_DICT:
        view.tag = FMT_TAG_STRING;
        view.base = 1;
        if (!base_rd_u16le(&cur, &view.n_dict) || view.n_dict == 0 ||
            !base_rd_bytes(&cur, 2 * ((uint64_t)view.n_dict + 1), &view.offsets) ||
            !base_rd_bytes(&cur, offset_at(view.offsets, view.n_dict), &view.entries))
            return false;
        for (uint32_t i = 0; i < view.n_dict; i++)
            if (view.entries[offset_at(view.offsets, i)] != FMT_TAG_STRING) return false;
        if (!base_rd_u8(&cur, &view.width)) return false;
        break;
    default: return false;
    }
    const uint64_t size = raw_words(&view) ? 8 * (uint64_t)n_rows : packed_bytes(n_rows, view.width);
    if (view.width > WIDTH_MAX || !base_rd_bytes(&cur, size, &view.data)) return false;
    *out = view;
    *input = cur;
    return true;
}

/* Reads a block into out; returns the broken rule, or nullptr. */
static const char *block_read(base_cursor *input, uint16_t keyspace, uint32_t n_rows, uint8_t arity, uint8_t key_cols,
                              bool has_value, bool checked, struct fmt_block *out, struct fmt_numbers *numbers)
{
    struct payload_form form = payload_form(keyspace);
    if (!form.packed) return "packed: keyspace without packed leaves";
    if (has_value != form.has_value) return "packed: value vector presence not the keyspace's";
    if (arity != form.arity || key_cols != form.key_cols) return "packed: arity or key_cols not the keyspace's";
    if (!rows_valid(n_rows)) return "packed: n_rows out of range";
    for (uint32_t col = 0; col < arity; col++)
        if (!base_rd_leb128(input, &out->columns[col][0])) return "packed: first tuple";
    for (uint32_t col = 0; col < arity; col++) {
        const uint8_t *body = input->p;
        if (!column_read(input, out->columns[col], n_rows)) return "packed: column body";
        if (!checked && !column_canonical(body, (size_t)(input->p - body), out->columns[col], n_rows))
            return "packed: column body not in the encoding the writer picks";
    }
    if (!checked && !keys_increasing(out, n_rows, key_cols)) return "packed: key columns not strictly increasing";
    if (has_value) {
        struct vector_view view;
        const uint8_t *vector = input->p;
        if (numbers && vector_borrow(input, n_rows, numbers))
            return input->p == input->end ? nullptr : "packed: bytes after the block's last part";
        if (!vector_read(input, n_rows, &view)) return "packed: value vector";
        if ((form.vencs >> view.venc & 1) == 0) return "packed: value vector encoding not the keyspace's";
        for (uint32_t i = 0; i < n_rows; i++) {
            out->values[i] = vector_get(&view, i, n_rows);
            if (checked) continue;
            if (!value_valid(&out->values[i])) return "packed: value entry not a valid value encoding";
            if (!form_holds(form, &out->values[i])) return "packed: value tag not the keyspace's";
        }
        if (!checked && lob_shared(out->values, n_rows)) return "packed: large value in two rows";
        if (!checked && !vector_canonical(&view, out->values, n_rows, keyspace, (uint64_t)(input->p - vector)))
            return "packed: value vector not in the encoding the writer picks";
    }
    return input->p == input->end ? nullptr : "packed: bytes after the block's last part";
}

static cn_status block_decode(base_cursor input, uint16_t keyspace, uint32_t n_rows, uint8_t arity, uint8_t key_cols,
                              bool has_value, bool checked, struct fmt_block *out, struct base_error *err,
                              struct fmt_numbers *numbers)
{
    out->n_rows = 0;
    out->keyspace = 0;
    out->arity = 0;
    out->key_cols = 0;
    out->has_value = false;
    const char *broken = block_read(&input, keyspace, n_rows, arity, key_cols, has_value, checked, out, numbers);
    if (broken != nullptr) return base_error_set(err, CN_ERR_CORRUPT_PAGE, 0, broken);
    out->n_rows = n_rows;
    out->keyspace = keyspace;
    out->arity = arity;
    out->key_cols = key_cols;
    out->has_value = has_value;
    return CN_OK;
}

cn_status fmt_packed_block_decode(base_cursor input, uint16_t keyspace, uint32_t n_rows, uint8_t arity,
                                  uint8_t key_cols, bool has_value, struct fmt_block *out, struct base_error *err)
{
    return block_decode(input, keyspace, n_rows, arity, key_cols, has_value, false, out, err, nullptr);
}

cn_status fmt_packed_block_decode_again(base_cursor input, uint16_t keyspace, uint32_t n_rows, uint8_t arity,
                                        uint8_t key_cols, bool has_value, struct fmt_block *out,
                                        struct fmt_numbers *numbers)
{
    if (numbers) numbers->tag = 0;
    return block_decode(input, keyspace, n_rows, arity, key_cols, has_value, true, out, nullptr, numbers);
}

cn_status fmt_packed_block_encode(const struct fmt_block *block, uint8_t *dst, uint32_t cap, uint32_t *len)
{
    *len = 0;
    uint32_t n_rows = block->n_rows;
    struct payload_form form = payload_form(block->keyspace);
    if (!form.packed || block->has_value != form.has_value || block->arity != form.arity ||
        block->key_cols != form.key_cols || !rows_valid(n_rows) || !keys_increasing(block, n_rows, block->key_cols))
        return CN_ERR_INTERNAL;
    base_wcursor cur = {dst, dst + cap};
    bool ok = true;
    for (uint32_t col = 0; ok && col < block->arity; col++) ok = base_wr_leb128(&cur, block->columns[col][0]);
    for (uint32_t col = 0; ok && col < block->arity; col++) ok = column_encode(&cur, block->columns[col], n_rows);
    if (!ok || (block->has_value && !vector_encode(&cur, block->values, n_rows, block->keyspace)))
        return CN_ERR_INTERNAL;
    *len = (uint32_t)(cur.p - dst);
    return CN_OK;
}
