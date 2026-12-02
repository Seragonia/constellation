/* Packed leaf blocks: every payload form, the encoding choice, bit-exact values and corrupt blocks. */
#include "cn_test.h"
#include "fmt.h"

enum { BLOCK_BYTES = 16384 };

static struct fmt_block block;
static struct fmt_block back;
static uint8_t encoded[BLOCK_BYTES];
static uint8_t again[BLOCK_BYTES];
static uint8_t bodies[BLOCK_BYTES];

static bool same_value(const struct fmt_value_ref *left, const struct fmt_value_ref *right)
{
    uint8_t left_bytes[8];
    uint8_t right_bytes[8];
    cn_slice left_body = left->body;
    cn_slice right_body = right->body;
    for (uint32_t i = 0; i < 8; i++) {
        left_bytes[i] = (uint8_t)(left->scalar >> (8 * i));
        right_bytes[i] = (uint8_t)(right->scalar >> (8 * i));
    }
    bool scalar_tag = left->tag == FMT_TAG_INTEGER || left->tag == FMT_TAG_FLOAT;
    if (left_body.len == 0 && scalar_tag) left_body = (cn_slice){left_bytes, 8};
    if (right_body.len == 0 && scalar_tag) right_body = (cn_slice){right_bytes, 8};
    return left->tag == right->tag && left_body.len == right_body.len &&
           (left_body.len == 0 || memcmp(left_body.ptr, right_body.ptr, left_body.len) == 0);
}

static void block_shape(uint32_t n_rows, uint8_t arity, uint8_t key_cols, bool has_value)
{
    memset(&block, 0, sizeof block);
    block.n_rows = n_rows;
    block.keyspace = FMT_KS_NPROP;
    block.arity = arity;
    block.key_cols = key_cols;
    block.has_value = has_value;
}

/* Encodes block, decodes it back, checks every column and value and that re-encoding gives the same bytes. */
static uint32_t round_trip(void)
{
    uint32_t len = 0;
    uint32_t len_again = 0;
    if (fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) != CN_OK) return 0;
    base_cursor input = {encoded, encoded + len};
    if (fmt_packed_block_decode(input, block.keyspace, block.n_rows, block.arity, block.key_cols, block.has_value,
                                &back, nullptr) != CN_OK)
        return 0;
    bool same = back.n_rows == block.n_rows && back.arity == block.arity;
    for (uint32_t col = 0; col < block.arity; col++)
        same = same && memcmp(back.columns[col], block.columns[col], block.n_rows * sizeof(uint64_t)) == 0;
    for (uint32_t i = 0; block.has_value && i < block.n_rows; i++)
        same = same && same_value(&back.values[i], &block.values[i]);
    same = same && fmt_packed_block_encode(&back, again, BLOCK_BYTES, &len_again) == CN_OK && len_again == len &&
           memcmp(encoded, again, len) == 0;
    return same ? len : 0;
}

/* The value vector encoding byte: it follows the column bodies, which encode the same without values. */
static uint8_t chosen_venc(uint32_t valued_len)
{
    uint32_t columns_len = 0;
    block.has_value = false;
    cn_status status = fmt_packed_block_encode(&block, again, BLOCK_BYTES, &columns_len);
    block.has_value = true;
    return status == CN_OK && columns_len < valued_len ? encoded[columns_len] : 0;
}

static uint64_t bodies_used;

static cn_slice string_body(const char *text, uint32_t suffix)
{
    uint8_t *start = bodies + bodies_used;
    size_t text_len = strlen(text);
    start[0] = (uint8_t)(text_len + 4);
    for (size_t i = 0; i < text_len; i++) start[1 + i] = (uint8_t)text[i];
    for (uint32_t i = 0; i < 4; i++) start[1 + text_len + i] = (uint8_t)('0' + (suffix >> (3 * i)) % 8);
    bodies_used += text_len + 5;
    return (cn_slice){start, text_len + 5};
}

/* An RDF literal body: the lexical form, datatype term id 0, an empty language tag, direction 0. */
static cn_slice literal_body(const char *text, uint32_t suffix)
{
    cn_slice lexical = string_body(text, suffix);
    memset(bodies + bodies_used, 0, 10);
    bodies_used += 10;
    return (cn_slice){lexical.ptr, lexical.len + 10};
}

CN_TEST(u_fmt_roundtrip_packed)
{
    bodies_used = 0;
    // KS_NODE: node; label_set, prop_set.
    block_shape(128, 3, 1, false);
    block.keyspace = FMT_KS_NODE;
    for (uint32_t i = 0; i < 128; i++) {
        block.columns[0][i] = ((uint64_t)1 << 33) + i;
        block.columns[1][i] = i < 100 ? 7 : 9;
        block.columns[2][i] = (uint64_t)(i * 37 % 11);
    }
    CN_CHECK(round_trip() != 0);
    // KS_OUT: src, type, dst, rank; prop_set. KS_IN and the quad orders: four key columns.
    block_shape(100, 5, 4, false);
    for (uint32_t i = 0; i < 100; i++) {
        block.columns[0][i] = 42;
        block.columns[1][i] = i / 30;
        block.columns[2][i] = (uint64_t)i * i * 1000003;
        block.columns[3][i] = 0;
        block.columns[4][i] = i % 3 == 0 ? 0 : UINT64_MAX - i;
    }
    CN_CHECK(round_trip() != 0);
    block.arity = 4;
    CN_CHECK(round_trip() != 0);

    // KS_NPROP and KS_EPROP: prop, node; each value vector form.
    block_shape(64, 2, 2, true);
    for (uint32_t i = 0; i < 64; i++) {
        block.columns[0][i] = 5;
        block.columns[1][i] = 1000 + 3 * (uint64_t)i;
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, (uint64_t)(int64_t)(i * 7) - 100, FMT_TAG_INTEGER};
    }
    uint32_t len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_INT_FOR);
    for (uint32_t i = 0; i < 64; i++)
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, 0x400921FB54442D18 + i, FMT_TAG_FLOAT};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_F64_RAW);
    for (uint32_t i = 0; i < 64; i++)
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, 0, i % 3 ? FMT_TAG_TRUE : FMT_TAG_FALSE};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_BOOL_BITS);
    static uint8_t dates[64][8];
    for (uint32_t i = 0; i < 64; i++) {
        dates[i][0] = (uint8_t)i;
        dates[i][1] = (uint8_t)(i * 13);
        block.values[i] = (struct fmt_value_ref){{dates[i], 8}, 0, FMT_TAG_DATE};
    }
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_FIXED);
    for (uint32_t i = 0; i < 64; i++)
        block.values[i] = (struct fmt_value_ref){string_body("name", i), 0, FMT_TAG_STRING};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_VAR);
    for (uint32_t i = 0; i < 64; i++)
        block.values[i] = (struct fmt_value_ref){string_body("a much longer repeated name", i % 3), 0, FMT_TAG_STRING};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_DICT);

    // KS_ID2TERM: term; IRIs, literals and blank nodes in VAR or DICT.
    block_shape(30, 1, 1, true);
    block.keyspace = FMT_KS_ID2TERM;
    static uint8_t blanks[30][8];
    for (uint32_t i = 0; i < 30; i++) {
        block.columns[0][i] = 77 + (uint64_t)i * 2;
        blanks[i][0] = (uint8_t)i;
        uint8_t tag = i % 3 == 0 ? FMT_TAG_IRI : i % 3 == 1 ? FMT_TAG_RDF_LITERAL : FMT_TAG_BLANK_NODE;
        cn_slice body = tag == FMT_TAG_BLANK_NODE ? (cn_slice){blanks[i], 8}
                        : tag == FMT_TAG_IRI      ? string_body("http://x/", i)
                                                  : literal_body("chat", i);
        block.values[i] = (struct fmt_value_ref){body, 0, tag};
    }
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_VAR);

    // KS_FT_POST: term_id, doc; KS_FT_DOC: doc. Both a bytes value whose body is the registry's row value.
    block_shape(20, 2, 2, true);
    block.keyspace = FMT_KS_FT_POST;
    for (uint32_t i = 0; i < 20; i++) {
        block.columns[0][i] = 3;
        block.columns[1][i] = (uint64_t)i * i;
        block.values[i] = (struct fmt_value_ref){string_body("\x02\x01\x05", i), 0, FMT_TAG_BYTES};
    }
    CN_CHECK(round_trip() != 0);
    block.keyspace = FMT_KS_FT_DOC;
    block.arity = 1;
    block.key_cols = 1;
    for (uint32_t i = 0; i < 20; i++) block.columns[0][i] = block.columns[1][i];
    CN_CHECK(round_trip() != 0);

    // KS_STATDELTA and KS_FT_STAT: MERGE_SUM pairs in FIXED, w 16.
    block_shape(10, 4, 4, true);
    block.keyspace = FMT_KS_STATDELTA;
    static uint8_t pairs[10][16];
    for (uint32_t i = 0; i < 10; i++) {
        block.columns[0][i] = 2;
        block.columns[1][i] = i;
        pairs[i][0] = (uint8_t)i;
        pairs[i][15] = 0xFF;
        block.values[i] = (struct fmt_value_ref){{pairs[i], 16}, 0, FMT_TAG_MERGE_SUM};
    }
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_FIXED);

    // One-row blocks and the full 6 columns.
    block_shape(1, FMT_ARITY_MAX, 3, false);
    for (uint32_t col = 0; col < FMT_ARITY_MAX; col++) block.columns[col][0] = UINT64_MAX - col;
    CN_CHECK(round_trip() == 10 * FMT_ARITY_MAX + FMT_ARITY_MAX);
}

/* Column encoding byte of a one-column block without values. */
static uint8_t column_enc(void)
{
    uint32_t len = round_trip();
    return len == 0 ? 0xFF : encoded[base_leb128_size(block.columns[0][0])];
}

CN_TEST(u_fmt_packed_columns)
{
    block_shape(128, 1, 1, false);
    for (uint32_t i = 0; i < 128; i++) block.columns[0][i] = 10 + (uint64_t)i * 5;
    CN_CHECK(column_enc() == FMT_ENC_DFOR);
    // Packed widths 1, 63 and 64 round trip.
    static const uint64_t spans[] = {1, ((uint64_t)1 << 62) + 1, UINT64_MAX - 1};
    for (uint32_t j = 0; j < 3; j++) {
        block_shape(4, 2, 1, false);
        for (uint32_t i = 0; i < 4; i++) {
            block.columns[0][i] = i;
            block.columns[1][i] = i % 2 ? spans[j] : 0;
        }
        CN_CHECK(round_trip() != 0);
    }
    block_shape(60, 2, 1, false);
    for (uint32_t i = 0; i < 60; i++) {
        block.columns[0][i] = i;
        block.columns[1][i] = (uint64_t)1 << (i % 64);
    }
    CN_CHECK(round_trip() != 0);
    block_shape(3, 1, 1, false);
    block.columns[0][0] = 0;
    block.columns[0][1] = UINT64_MAX - 1;
    block.columns[0][2] = UINT64_MAX;
    CN_CHECK(column_enc() == FMT_ENC_FOR);
    // A payload column of two long runs is RLE: first tuple (1 + 8 bytes), then the 3-byte DFOR key body.
    block_shape(120, 2, 1, false);
    for (uint32_t i = 0; i < 120; i++) {
        block.columns[0][i] = i;
        block.columns[1][i] = i < 60 ? (uint64_t)1 << 50 : 3;
    }
    CN_CHECK(round_trip() != 0 && encoded[9] == FMT_ENC_DFOR && encoded[12] == FMT_ENC_RLE);
    // An all-equal payload column is CONST; on a size tie the lower encoding number wins (DFOR before RLE).
    block_shape(2, 2, 1, false);
    block.columns[0][1] = 1;
    block.columns[1][0] = 8;
    block.columns[1][1] = 8;
    CN_CHECK(round_trip() == 2 + 3 + 1 && encoded[2] == FMT_ENC_DFOR && encoded[5] == FMT_ENC_CONST);
}

CN_TEST(u_fmt_bit_exact_choice)
{
    // -0.0 and 0.0, NaNs with different payloads and signs: a dictionary keeps every bit pattern apart.
    static const uint64_t floats[] = {0x8000000000000000, 0x0000000000000000, 0x7FF8000000000001,
                                      0x7FF8000000000002, 0xFFF8000000000001, 0x7FF0000000000000};
    block_shape(120, 1, 1, true);
    for (uint32_t i = 0; i < 120; i++) {
        block.columns[0][i] = i;
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, floats[i % 6], FMT_TAG_FLOAT};
    }
    uint32_t len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_DICT);
    for (uint32_t i = 0; i < 120; i++) CN_CHECK(back.values[i].body.len == 8 && back.values[i].tag == FMT_TAG_FLOAT);
    // Integral floats stay floats: INT_FOR would be smaller but takes integers only.
    for (uint32_t i = 0; i < 120; i++)
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, 0x3FF0000000000000 + ((uint64_t)i << 52), FMT_TAG_FLOAT};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_F64_RAW);
    // The integer minimum and maximum together need width 64; an integer given as an 8-byte body equals its scalar.
    static uint8_t minimum_body[8] = {0, 0, 0, 0, 0, 0, 0, 0x80};
    block_shape(3, 1, 1, true);
    block.columns[0][1] = 1;
    block.columns[0][2] = 2;
    block.values[0] = (struct fmt_value_ref){{minimum_body, 8}, 0, FMT_TAG_INTEGER};
    block.values[1] = (struct fmt_value_ref){{nullptr, 0}, (uint64_t)INT64_MAX, FMT_TAG_INTEGER};
    block.values[2] = (struct fmt_value_ref){{nullptr, 0}, 0, FMT_TAG_INTEGER};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_INT_FOR);
    CN_CHECK(back.values[0].scalar == (uint64_t)INT64_MIN && back.values[1].scalar == (uint64_t)INT64_MAX);
    // Mixed tags fall back to VAR; a value of 1,000 encoded bytes still fits, one more is refused.
    static uint8_t long_body[FMT_INLINE_VALUE_MAX] = {0xE5, 0x07};
    block.values[1] = (struct fmt_value_ref){{long_body, FMT_INLINE_VALUE_MAX - 1}, 0, FMT_TAG_BYTES};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_VAR);
    long_body[0] = 0xE6;
    block.values[1].body.len = FMT_INLINE_VALUE_MAX;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL && len == 0);
    // A value that is not a valid value encoding is refused: an integer body of 7 bytes.
    block.values[1] = (struct fmt_value_ref){{long_body, 7}, 0, FMT_TAG_INTEGER};
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);
}

static struct base_error err;

static cn_status decode_in(uint16_t keyspace, const uint8_t *bytes, size_t len, uint32_t n_rows, uint8_t arity,
                           bool has_value)
{
    base_cursor input = {bytes, bytes + len};
    return fmt_packed_block_decode(input, keyspace, n_rows, arity, 1, has_value, &back, &err);
}

static cn_status decode_bytes(const uint8_t *bytes, size_t len, uint32_t n_rows, uint8_t arity, bool has_value)
{
    return decode_in(FMT_KS_NPROP, bytes, len, n_rows, arity, has_value);
}

CN_TEST(u_fmt_packed_corrupt)
{
    // Every cut of a valid block fails.
    block_shape(40, 2, 1, true);
    for (uint32_t i = 0; i < 40; i++) {
        block.columns[0][i] = i * (uint64_t)i;
        block.columns[1][i] = i % 4;
        block.values[i] = (struct fmt_value_ref){string_body("v", i % 5), 0, FMT_TAG_STRING};
    }
    uint32_t len = round_trip();
    CN_CHECK(len != 0);
    for (uint32_t cut = 0; cut < len; cut++) CN_CHECK(decode_bytes(encoded, cut, 40, 2, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(back.n_rows == 0);
    // The directory gives the block's length; a byte after its last part is refused, with or without values.
    encoded[len] = 0;
    CN_CHECK(decode_bytes(encoded, len + 1, 40, 2, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: bytes after the block's last part") == 0);
    CN_CHECK(decode_bytes(encoded, len, 40, 2, true) == CN_OK);
    static const uint8_t trailing[] = {5, FMT_ENC_FOR, 6, 2, 0x0C, 0};
    CN_CHECK(decode_bytes(trailing, sizeof trailing, 3, 1, false) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(decode_bytes(trailing, sizeof trailing - 1, 3, 1, false) == CN_OK);
    CN_CHECK(decode_bytes(encoded, len, 0, 2, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(decode_bytes(encoded, len, FMT_BLOCK_ROWS_MAX + 1, 2, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(decode_bytes(encoded, len, 40, FMT_ARITY_MAX + 1, true) == CN_ERR_CORRUPT_PAGE);
    base_cursor whole = {encoded, encoded + len};
    CN_CHECK(fmt_packed_block_decode(whole, FMT_KS_NPROP, 40, 2, 3, true, &back, &err) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: n_rows, arity or key_cols out of range") == 0);

    // Hand-made one-column blocks of 3 rows: first value 5, then a column body.
    static const struct {
        uint8_t bytes[16];
        uint8_t len;
    } broken[] = {
        {{5, FMT_ENC_CONST}, 2},           // key column not increasing
        {{5, 4}, 2},                       // unknown column encoding
        {{5, FMT_ENC_FOR, 6, 0}, 4},       // FOR width 0
        {{5, FMT_ENC_FOR, 6, 65, 0}, 5},   // width above 64
        {{5, FMT_ENC_FOR, 6, 2, 0x40}, 5}, // packed padding bit set
        {{5, FMT_ENC_FOR, 6, 4, 0x00}, 5}, // rows 6 and 6: not increasing
        {{5, FMT_ENC_RLE, 6, 0}, 4},       // run 0
        {{5, FMT_ENC_RLE, 6, 3}, 4},       // runs past n - 1
        {{5, FMT_ENC_DFOR, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0}, 13}, // overflow
    };
    for (uint32_t i = 0; i < sizeof broken / sizeof broken[0]; i++) {
        if (decode_bytes(broken[i].bytes, broken[i].len, 3, 1, false) != CN_ERR_CORRUPT_PAGE) printf("  case %u\n", i);
        CN_CHECK(decode_bytes(broken[i].bytes, broken[i].len, 3, 1, false) == CN_ERR_CORRUPT_PAGE);
    }
    // 5, 6, 9: FOR from 6 at width 2 (0 then 3) is the smallest body.
    static const uint8_t valid[] = {5, FMT_ENC_FOR, 6, 2, 0x0C};
    CN_CHECK(decode_bytes(valid, sizeof valid, 3, 1, false) == CN_OK && back.columns[0][2] == 9);

    // Value vectors behind a one-row block: first value 1, CONST, then the vector.
    static const struct {
        uint8_t bytes[24];
        uint8_t len;
    } vectors[] = {
        {{1, 0, 0}, 3},                                                                       // venc 0
        {{1, 0, 7}, 3},                                                                       // venc 7
        {{1, 0, FMT_VENC_INT_FOR, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 1, 1}, 13}, // above INT64_MAX
        {{1, 0, FMT_VENC_BOOL_BITS, 0x02}, 4},                                                // padding bit
        {{1, 0, FMT_VENC_FIXED, FMT_TAG_STRING, 8, 1, 2, 3, 4, 5, 6, 7, 8}, 13},              // tag not fixed
        {{1, 0, FMT_VENC_FIXED, FMT_TAG_DATE, 7, 1, 2, 3, 4, 5, 6, 7}, 12},                   // width not the tag's
        {{1, 0, FMT_VENC_VAR, 1, 0, 1, 0, FMT_TAG_TRUE}, 8},                                  // first offset not 0
        {{1, 0, FMT_VENC_VAR, 0, 0, 0, 0}, 7},                                                // empty value
        {{1, 0, FMT_VENC_DICT, 0, 0, 0, 0}, 7},                                               // empty dictionary
        {{1, 0, FMT_VENC_DICT, 1, 0, 0, 0, 1, 0, FMT_TAG_TRUE, 1, 0x01}, 12},                 // code 1 of 1 entry
    };
    for (uint32_t i = 0; i < sizeof vectors / sizeof vectors[0]; i++) {
        if (decode_bytes(vectors[i].bytes, vectors[i].len, 1, 1, true) != CN_ERR_CORRUPT_PAGE)
            printf("  vector %u\n", i);
        CN_CHECK(decode_bytes(vectors[i].bytes, vectors[i].len, 1, 1, true) == CN_ERR_CORRUPT_PAGE);
    }
    // A VAR entry of 1,001 bytes, a bytes value of 998: the entry length rule refuses it before any value is read.
    static uint8_t long_entry[7 + 1001] = {1, 0, FMT_VENC_VAR, 0, 0, 0xE9, 0x03, FMT_TAG_BYTES, 0xE6, 0x07};
    CN_CHECK(decode_bytes(long_entry, sizeof long_entry, 1, 1, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: value vector") == 0);
    static const uint8_t one_true[] = {1, 0, FMT_VENC_BOOL_BITS, 0x01};
    CN_CHECK(decode_bytes(one_true, sizeof one_true, 1, 1, true) == CN_OK && back.values[0].tag == FMT_TAG_TRUE);

    // Encoding refuses unsorted keys, a bad shape and a short buffer.
    block_shape(2, 1, 1, false);
    block.columns[0][0] = 2;
    block.columns[0][1] = 1;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL && len == 0);
    block.columns[0][1] = 3;
    block.key_cols = 0;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);
    block.key_cols = 1;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_OK && len == 4);
    for (uint32_t cap = 0; cap < 4; cap++)
        CN_CHECK(fmt_packed_block_encode(&block, encoded, cap, &len) == CN_ERR_INTERNAL);
}

/* Bytes that decode to valid rows but that the writer would not produce, and value entries that are not values. */
static const struct {
    uint8_t bytes[40];
    uint8_t len;
    uint8_t n_rows;
    uint8_t arity;
    bool has_value;
} non_canonical[] = {
    // Key column 0, 1, 2 (DFOR); payload 7, 7, 7 in FOR and RLE where CONST applies.
    {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_FOR, 7, 1, 0}, 9, 3, 2, false},
    {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_RLE, 7, 2}, 8, 3, 2, false},
    // Payload 7, 9, 8: FOR from 8 at width 2 instead of 1, then from 7 instead of the minimum 8.
    {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_FOR, 8, 2, 0x01}, 9, 3, 2, false},
    {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_FOR, 7, 2, 0x06}, 9, 3, 2, false},
    // Payload 7, 2^50, 2^50: one RLE run split in two.
    {{0,    7, FMT_ENC_DFOR, 1,    0,    FMT_ENC_RLE, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
      0x02, 1, 0x80,         0x80, 0x80, 0x80,        0x80, 0x80, 0x80, 0x02, 1},
     24,
     3,
     2,
     false},
    // One row TRUE as VAR where BOOL_BITS applies; integer 5 as INT_FOR from 4 at width 1, and from 5 at width 1.
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_TRUE}, 8, 1, 1, true},
    {{1, 0, FMT_VENC_INT_FOR, 4, 0, 0, 0, 0, 0, 0, 0, 1, 0x01}, 13, 1, 1, true},
    {{1, 0, FMT_VENC_INT_FOR, 5, 0, 0, 0, 0, 0, 0, 0, 1, 0x00}, 13, 1, 1, true},
    // Rows 1, 2 with the same size as the writer's form: 5 and 7 from 4 at width 2, then 5 and 6 from 5 at width 2.
    {{1, FMT_ENC_DFOR, 1, 0, FMT_VENC_INT_FOR, 4, 0, 0, 0, 0, 0, 0, 0, 2, 0x0D}, 15, 2, 1, true},
    {{1, FMT_ENC_DFOR, 1, 0, FMT_VENC_INT_FOR, 5, 0, 0, 0, 0, 0, 0, 0, 2, 0x04}, 15, 2, 1, true},
    // Rows 1, 2 with "abc" twice: a duplicate DICT entry, then an unused one.
    {{1, FMT_ENC_DFOR, 1,   0,   FMT_VENC_DICT,  2, 0,   0,   0,   5, 0,   10, 0, FMT_TAG_STRING,
      3, 'a',          'b', 'c', FMT_TAG_STRING, 3, 'a', 'b', 'c', 1, 0x02},
     25,
     2,
     1,
     true},
    {{1, FMT_ENC_DFOR, 1,   0,   FMT_VENC_DICT,  2, 0,   0,   0,   5, 0,   10, 0, FMT_TAG_STRING,
      3, 'a',          'b', 'c', FMT_TAG_STRING, 3, 'a', 'b', 'd', 1, 0x00},
     25,
     2,
     1,
     true},
    // Rows 1 to 4 with "abc", "abd", "abc", "abd": codes not in first-use order, then a code width of 2.
    {{1, FMT_ENC_DFOR, 1,   0,   FMT_VENC_DICT,  2, 0,   0,   0,   5, 0,   10, 0, FMT_TAG_STRING,
      3, 'a',          'b', 'd', FMT_TAG_STRING, 3, 'a', 'b', 'c', 1, 0x05},
     25,
     4,
     1,
     true},
    {{1, FMT_ENC_DFOR, 1,   0,   FMT_VENC_DICT,  2, 0,   0,   0,   5, 0,   10, 0, FMT_TAG_STRING,
      3, 'a',          'b', 'c', FMT_TAG_STRING, 3, 'a', 'b', 'd', 2, 0x44},
     25,
     4,
     1,
     true},
};

static const struct {
    uint8_t bytes[24];
    uint8_t len;
} not_values[] = {
    {{1, 0, FMT_VENC_VAR, 0, 0, 8, 0, FMT_TAG_INTEGER, 1, 2, 3, 4, 5, 6, 7}, 15}, // integer body of 7 bytes
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_RDF_TRIPLE}, 8},                    // RDF triple term
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_MERGE_SUM + 1}, 8},                 // unknown tag
    {{1, 0, FMT_VENC_VAR, 0, 0, 3, 0, FMT_TAG_STRING, 5, 'a'}, 10},               // length 5 with 1 byte
    {{1, 0, FMT_VENC_VAR, 0, 0, 2, 0, FMT_TAG_TRUE, 0}, 9},                       // a byte after true
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_NULL}, 8},                          // null
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_UNBOUND}, 8},                       // unbound
    // Decimals: limb 10^9, sign 1 with no limbs (negative zero), top limb 0.
    {{1, 0, FMT_VENC_VAR, 0, 0, 15, 0, FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x00, 0xCA, 0x9A, 0x3B}, 22},
    {{1, 0, FMT_VENC_VAR, 0, 0, 11, 0, FMT_TAG_DECIMAL, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 18},
    {{1, 0, FMT_VENC_VAR, 0, 0, 15, 0, FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0}, 22},
    {{1, 0, FMT_VENC_VAR, 0, 0, 4, 0, FMT_TAG_LIST, 2, 1, FMT_TAG_TRUE}, 11}, // 2 items in 1 byte
    {{1, 0, FMT_VENC_VAR, 0, 0, 3, 0, FMT_TAG_RDF_LITERAL, 5, 'a'}, 10},      // lexical form past the body
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_PROPERTY}, 8},                  // property without an owner
};

CN_TEST(u_fmt_packed_canonical)
{
    for (uint32_t i = 0; i < sizeof non_canonical / sizeof non_canonical[0]; i++) {
        cn_status status = decode_bytes(non_canonical[i].bytes, non_canonical[i].len, non_canonical[i].n_rows,
                                        non_canonical[i].arity, non_canonical[i].has_value);
        if (status != CN_ERR_CORRUPT_PAGE || strstr(err.message, "the writer picks") == nullptr)
            printf("  case %u: %s\n", i, err.message);
        CN_CHECK(status == CN_ERR_CORRUPT_PAGE && strstr(err.message, "the writer picks") != nullptr);
    }
    for (uint32_t i = 0; i < sizeof not_values / sizeof not_values[0]; i++) {
        CN_CHECK(decode_bytes(not_values[i].bytes, not_values[i].len, 1, 1, true) == CN_ERR_CORRUPT_PAGE);
        CN_CHECK(strcmp(err.message, "packed: value entry not a valid value encoding") == 0);
    }

    // The writer's own forms of the same rows decode.
    static const struct {
        uint8_t bytes[24];
        uint8_t len;
        uint8_t n_rows;
        uint8_t arity;
        bool has_value;
    } canonical[] = {
        {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_CONST}, 6, 3, 2, false},
        {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_FOR, 8, 1, 0x01}, 9, 3, 2, false},
        {{0, 7, FMT_ENC_DFOR, 1, 0, FMT_ENC_RLE, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x02, 2}, 15, 3, 2, false},
        {{1, 0, FMT_VENC_INT_FOR, 5, 0, 0, 0, 0, 0, 0, 0, 0}, 12, 1, 1, true},
        {{1, FMT_ENC_DFOR, 1, 0, FMT_VENC_DICT, 1, 0, 0, 0, 5, 0, FMT_TAG_STRING, 3, 'a', 'b', 'c', 0}, 17, 2, 1, true},
        {{1, FMT_ENC_DFOR, 1, 0, FMT_VENC_INT_FOR, 5, 0, 0, 0, 0, 0, 0, 0, 2, 0x08}, 15, 2, 1, true},
        {{1, 0, FMT_VENC_VAR, 0, 0, 15, 0, FMT_TAG_DECIMAL, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0}, 22, 1, 1, true},
    };
    for (uint32_t i = 0; i < sizeof canonical / sizeof canonical[0]; i++) {
        cn_status status = decode_bytes(canonical[i].bytes, canonical[i].len, canonical[i].n_rows, canonical[i].arity,
                                        canonical[i].has_value);
        if (status != CN_OK) printf("  canonical %u: %s\n", i, err.message);
        CN_CHECK(status == CN_OK);
    }
    static const uint8_t first_use[] = {
        1, FMT_ENC_DFOR, 1,   0,   FMT_VENC_DICT,  2, 0,   0,   0,   5, 0,   10, 0, FMT_TAG_STRING,
        3, 'a',          'b', 'c', FMT_TAG_STRING, 3, 'a', 'b', 'd', 1, 0x0A};
    CN_CHECK(decode_bytes(first_use, sizeof first_use, 4, 1, true) == CN_OK && back.values[3].body.ptr[3] == 'd');
}

/* Value vector encoding of block with values; the columns are those of block without them. */
static uint8_t keyspace_venc(uint16_t keyspace)
{
    block.keyspace = keyspace;
    uint32_t len = round_trip();
    return len == 0 ? 0 : chosen_venc(len);
}

CN_TEST(u_fmt_packed_payload_forms)
{
    // Ten equal MERGE_SUM pairs: DICT is smallest, but KS_STATDELTA and KS_FT_STAT keep FIXED.
    static uint8_t pair[16] = {1, 2, 3};
    block_shape(10, 1, 1, true);
    for (uint32_t i = 0; i < 10; i++) {
        block.columns[0][i] = i;
        block.values[i] = (struct fmt_value_ref){{pair, 16}, 0, FMT_TAG_MERGE_SUM};
    }
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_DICT);
    uint32_t len = round_trip();
    base_cursor dict_form = {encoded, encoded + len};
    CN_CHECK(fmt_packed_block_decode(dict_form, FMT_KS_STATDELTA, 10, 1, 1, true, &back, &err) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: value vector encoding not the keyspace's") == 0);
    CN_CHECK(keyspace_venc(FMT_KS_STATDELTA) == FMT_VENC_FIXED && keyspace_venc(FMT_KS_FT_STAT) == FMT_VENC_FIXED);
    // A FIXED vector of dates is not a MERGE_SUM vector.
    static uint8_t dates[10][8];
    for (uint32_t i = 0; i < 10; i++) {
        dates[i][0] = (uint8_t)i;
        block.values[i] = (struct fmt_value_ref){{dates[i], 8}, 0, FMT_TAG_DATE};
    }
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_FIXED);
    len = round_trip();
    base_cursor date_form = {encoded, encoded + len};
    CN_CHECK(fmt_packed_block_decode(date_form, FMT_KS_STATDELTA, 10, 1, 1, true, &back, &err) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: value tag not the keyspace's") == 0);
    block.keyspace = FMT_KS_STATDELTA;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);

    // Equal bytes values: KS_FT_POST and KS_FT_DOC keep VAR; a string is not their bytes value.
    static const uint8_t posting[4] = {3, 1, 1, 0};
    for (uint32_t i = 0; i < 10; i++) block.values[i] = (struct fmt_value_ref){{posting, 4}, 0, FMT_TAG_BYTES};
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_DICT);
    CN_CHECK(keyspace_venc(FMT_KS_FT_POST) == FMT_VENC_VAR && keyspace_venc(FMT_KS_FT_DOC) == FMT_VENC_VAR);
    block.values[4].tag = FMT_TAG_STRING;
    block.keyspace = FMT_KS_FT_POST;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);

    // Integer terms in KS_ID2TERM stay in VAR or DICT.
    for (uint32_t i = 0; i < 10; i++) block.values[i] = (struct fmt_value_ref){{nullptr, 0}, i, FMT_TAG_INTEGER};
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_INT_FOR && keyspace_venc(FMT_KS_ID2TERM) == FMT_VENC_VAR);

    // A large-value reference entry follows the fmt_lob rules: its depth here must be 1, not 0.
    static uint8_t lob[32];
    base_wcursor lob_out = {lob, lob + sizeof lob};
    CN_CHECK(fmt_lob_encode(&(struct fmt_lob){{9, 1}, 5000, 1, FMT_TAG_STRING, {0}}, &lob_out));
    block_shape(1, 1, 1, true);
    block.values[0] = (struct fmt_value_ref){{lob, 32}, 0, FMT_TAG_LOB_REF};
    len = round_trip();
    CN_CHECK(len != 0);
    encoded[len - 32 + 24] = 0;
    CN_CHECK(decode_bytes(encoded, len, 1, 1, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: value entry not a valid value encoding") == 0);
    lob[24] = 0;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);

    // A property's owner is a node or a relationship value, then key and ordinal.
    static uint8_t property[1 + 16 + 16] = {FMT_TAG_NODE};
    block.values[0] = (struct fmt_value_ref){{property, sizeof property}, 0, FMT_TAG_PROPERTY};
    CN_CHECK(round_trip() != 0);
    property[0] = FMT_TAG_UUID;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);
}
