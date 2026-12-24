/* Packed leaf blocks: every payload form, the choice of encoding, bit-exact values and corrupt blocks. */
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

struct shape {
    uint8_t arity;
    uint8_t key_cols;
    bool has_value;
};

/* The columns and value vector of each packed keyspace, from the packed payload table. */
static struct shape shape_of(uint16_t keyspace)
{
    switch (keyspace) {
    case FMT_KS_NODE: return (struct shape){3, 1, false};
    case FMT_KS_OUT: return (struct shape){5, 4, false};
    case FMT_KS_IN:
    case FMT_KS_SPOG: return (struct shape){4, 4, false};
    case FMT_KS_NPROP:
    case FMT_KS_EPROP:
    case FMT_KS_FT_POST:
    case FMT_KS_FT_STAT: return (struct shape){2, 2, true};
    case FMT_KS_LABEL: return (struct shape){2, 2, false};
    case FMT_KS_RTYPE: return (struct shape){3, 3, false};
    case FMT_KS_ID2TERM:
    case FMT_KS_FT_DOC: return (struct shape){1, 1, true};
    case FMT_KS_STATDELTA: return (struct shape){4, 4, true};
    default: return (struct shape){0};
    }
}

/* Constructs block with keyspace, shape, keeping rows. */
static void use_keyspace(uint16_t keyspace)
{
    struct shape shape = shape_of(keyspace);
    block.keyspace = keyspace;
    block.arity = shape.arity;
    block.key_cols = shape.key_cols;
    block.has_value = shape.has_value;
}

static void block_shape(uint32_t n_rows, uint16_t keyspace)
{
    memset(&block, 0, sizeof block);
    block.n_rows = n_rows;
    use_keyspace(keyspace);
}

/* Encodes block, decodes it back, and checks every column and value and that re-encoding gives the same bytes. */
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
    struct fmt_numbers v;
    if (fmt_packed_block_decode_again(input, block.keyspace, block.n_rows, block.arity, block.key_cols, block.has_value,
                                      &back, &v) != CN_OK)
        return 0;
    for (uint32_t i = 0; !v.tag && block.has_value && i < block.n_rows; i++)
        same = same && same_value(&back.values[i], &block.values[i]);
    if (v.tag) {
        uint64_t values[FMT_BLOCK_ROWS_MAX], picked[FMT_BLOCK_ROWS_MAX];
        uint16_t odd[FMT_BLOCK_ROWS_MAX];
        fmt_numbers_read(&v, 0, v.count, values);
        for (uint32_t i = 0; i < v.count; i++) {
            const struct fmt_value_ref value = fmt_value_at(&v, i);
            same = same && same_value(&value, &block.values[i]);
        }
        v.first = v.count / 3;
        const uint32_t rows = v.count - v.first;
        const int64_t mid = (int64_t)values[v.count / 2],
                      bounds[][2] = {{-1, 100}, {mid, mid}, {mid, INT64_MAX}, {1, 0}};
        for (uint32_t b = 0; b < 4; b++) {
            const int64_t low = bounds[b][0], high = bounds[b][1];
            uint64_t mask[FMT_MASK_WORDS];
            uint32_t n_odd = 0;
            for (uint32_t i = 1; i < rows; i += 2) odd[n_odd++] = (uint16_t)i;
            fmt_numbers_pick(&v, 0, odd, n_odd, picked);
            for (uint32_t i = 0; i < n_odd; i++) same = same && picked[i] == values[v.first + odd[i]];
            fmt_numbers_mask(&v, 0, rows, low, high, mask);
            for (uint32_t i = 0; i < FMT_BLOCK_ROWS_MAX; i++) {
                const int64_t value = i < rows ? (int64_t)values[v.first + i] : 0;
                same = same && (mask[i / 64] >> (i % 64) & 1) == (i < rows && value >= low && value <= high);
            }
        }
    }
    return same ? len : 0;
}

/* The encoding byte of the value vector, which comes after the column bodies. Those bodies encode the same in KS_IN,
 * whose four key columns take the key columns of block and zeros. Each zero column is 2 bytes: its first value and a
 * CONST body. */
static uint8_t chosen_venc(uint32_t valued_len)
{
    static struct fmt_block columns;
    uint32_t columns_len = 0;
    columns = block;
    for (uint32_t col = block.arity; col < 4; col++) memset(columns.columns[col], 0, sizeof columns.columns[col]);
    columns.keyspace = FMT_KS_IN;
    columns.arity = 4;
    columns.key_cols = 4;
    columns.has_value = false;
    cn_status status = fmt_packed_block_encode(&columns, again, BLOCK_BYTES, &columns_len);
    columns_len -= 2 * (4u - block.arity);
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

/* The body of an RDF literal: the lexical form, datatype term id 0, an empty language tag and direction 0. */
static cn_slice literal_body(const char *text, uint32_t suffix)
{
    cn_slice lexical = string_body(text, suffix);
    memset(bodies + bodies_used, 0, 10);
    bodies_used += 10;
    return (cn_slice){lexical.ptr, lexical.len + 10};
}

CN_TEST(u_fmt_string_code)
{
    uint8_t long_body[130] = {128, 1};
    memset(long_body + 2, 'x', 128);
    const cn_slice strings[] = {{(const uint8_t *)"\003abc", 4}, {(const uint8_t *)"\000", 1}, {long_body, 130}};
    block_shape(128, FMT_KS_NPROP);
    for (uint32_t i = 0; i < 128; i++) {
        block.columns[0][i] = 1;
        block.columns[1][i] = i;
        block.values[i] = (struct fmt_value_ref){strings[i % 3], 0, FMT_TAG_STRING};
    }
    const uint32_t len = round_trip();
    struct fmt_numbers v;
    CN_CHECK(len && fmt_packed_block_decode_again((base_cursor){encoded, encoded + len}, block.keyspace, block.n_rows,
                                                  block.arity, block.key_cols, true, &back, &v) == CN_OK);
    CN_CHECK(v.tag == FMT_TAG_STRING && v.n_dict == 3);
    CN_CHECK(fmt_string_code(&v, (cn_slice){(const uint8_t *)"abc", 3}) == 1);
    CN_CHECK(fmt_string_code(&v, (cn_slice){0}) == 2);
    CN_CHECK(fmt_string_code(&v, (cn_slice){long_body + 2, 128}) == 3);
    CN_CHECK(fmt_string_code(&v, (cn_slice){(const uint8_t *)"axc", 3}) == 0);
    CN_CHECK(fmt_string_code(&v, (cn_slice){long_body + 2, 127}) == 0);
}

CN_TEST(u_fmt_roundtrip_packed)
{
    bodies_used = 0;
    // KS_NODE: node; label_set, prop_set.
    block_shape(128, FMT_KS_NODE);
    for (uint32_t i = 0; i < 128; i++) {
        block.columns[0][i] = ((uint64_t)1 << 33) + i;
        block.columns[1][i] = i < 100 ? 7 : 9;
        block.columns[2][i] = (uint64_t)(i * 37 % 11);
    }
    CN_CHECK(round_trip() != 0);
    // KS_OUT: src, type, dst, rel_id; prop_set. KS_IN and the quad orders: four key columns.
    block_shape(100, FMT_KS_OUT);
    for (uint32_t i = 0; i < 100; i++) {
        block.columns[0][i] = 42;
        block.columns[1][i] = i / 30;
        block.columns[2][i] = (uint64_t)i * i * 1000003;
        block.columns[3][i] = 0;
        block.columns[4][i] = i % 3 == 0 ? 0 : UINT64_MAX - i;
    }
    CN_CHECK(round_trip() != 0);
    use_keyspace(FMT_KS_IN);
    CN_CHECK(round_trip() != 0);

    // KS_NPROP: prop, node; each value vector form.
    block_shape(64, FMT_KS_NPROP);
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
    for (uint32_t i = 0; i < 64; i++) CN_CHECK(back.values[i].scalar == i % 3 + 1);

    // KS_ID2TERM: term. IRIs, literals and blank nodes in VAR or DICT.
    block_shape(30, FMT_KS_ID2TERM);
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

    // KS_FT_POST: term_id, doc; KS_FT_DOC: doc. Both hold a bytes value whose body is the registry's row value.
    block_shape(20, FMT_KS_FT_POST);
    for (uint32_t i = 0; i < 20; i++) {
        block.columns[0][i] = 3;
        block.columns[1][i] = (uint64_t)i * i;
        block.values[i] = (struct fmt_value_ref){string_body("\x02\x01\x05", i), 0, FMT_TAG_BYTES};
    }
    CN_CHECK(round_trip() != 0);
    use_keyspace(FMT_KS_FT_DOC);
    for (uint32_t i = 0; i < 20; i++) block.columns[0][i] = block.columns[1][i];
    CN_CHECK(round_trip() != 0);

    // KS_STATDELTA and KS_FT_STAT: MERGE_SUM pairs in FIXED, with w 16.
    block_shape(10, FMT_KS_STATDELTA);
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

    // A one-row block of the widest row, the 5 columns of KS_OUT. KS_EPROP is prop, rel_id and its value.
    block_shape(1, FMT_KS_OUT);
    for (uint32_t col = 0; col < 5; col++) block.columns[col][0] = UINT64_MAX - col;
    CN_CHECK(round_trip() == 10 * 5 + 5);
    block_shape(1, FMT_KS_EPROP);
    block.columns[0][0] = UINT64_MAX;
    block.columns[1][0] = UINT64_MAX;
    block.values[0] = (struct fmt_value_ref){{nullptr, 0}, 0, FMT_TAG_TRUE};
    CN_CHECK(round_trip() == 10 * 2 + 2 + 2);

    // KS_LABEL (label, node) and KS_RTYPE (type, src, rel_id) have no value. Their bytes are those of the fuzz seeds.
    static const uint8_t label_bytes[] = {5, 10, FMT_ENC_CONST, FMT_ENC_DFOR, 1, 0};
    block_shape(3, FMT_KS_LABEL);
    for (uint32_t i = 0; i < 3; i++) {
        block.columns[0][i] = 5;
        block.columns[1][i] = 10 + i;
    }
    CN_CHECK(round_trip() == sizeof label_bytes && memcmp(encoded, label_bytes, sizeof label_bytes) == 0);
    static const uint8_t rtype_bytes[] = {3, 7, 20, FMT_ENC_CONST, FMT_ENC_FOR, 7, 2, 0x08, FMT_ENC_DFOR, 1, 0};
    static const uint64_t rtype_rows[3][3] = {{3, 7, 20}, {3, 7, 21}, {3, 9, 22}};
    block_shape(3, FMT_KS_RTYPE);
    for (uint32_t i = 0; i < 3; i++)
        for (uint32_t col = 0; col < 3; col++) block.columns[col][i] = rtype_rows[i][col];
    CN_CHECK(round_trip() == sizeof rtype_bytes && memcmp(encoded, rtype_bytes, sizeof rtype_bytes) == 0);
}

/* The encoding byte of block's first column body after the first tuple. */
static uint8_t column_enc(void)
{
    uint32_t len = round_trip();
    size_t first_tuple = 0;
    for (uint32_t col = 0; col < block.arity; col++) first_tuple += base_leb128_size(block.columns[col][0]);
    return len == 0 ? 0xFF : encoded[first_tuple];
}

CN_TEST(u_fmt_packed_columns)
{
    block_shape(128, FMT_KS_IN);
    for (uint32_t i = 0; i < 128; i++) block.columns[0][i] = 10 + (uint64_t)i * 5;
    CN_CHECK(column_enc() == FMT_ENC_DFOR);
    for (uint32_t i = 0; i < 128; i++) block.columns[0][i] = UINT64_MAX - (uint64_t)(127 - i) * 5;
    CN_CHECK(column_enc() == FMT_ENC_DFOR && round_trip() != 0);
    // Packed widths 1, 63, 64 round trip.
    static const uint64_t spans[] = {1, ((uint64_t)1 << 62) + 1, UINT64_MAX - 1};
    for (uint32_t j = 0; j < 3; j++) {
        block_shape(4, FMT_KS_NODE);
        for (uint32_t i = 0; i < 4; i++) {
            block.columns[0][i] = i;
            block.columns[1][i] = i % 2 ? spans[j] : 0;
        }
        CN_CHECK(round_trip() != 0);
    }
    block_shape(60, FMT_KS_NODE);
    for (uint32_t i = 0; i < 60; i++) {
        block.columns[0][i] = i;
        block.columns[1][i] = (uint64_t)1 << (i % 64);
    }
    CN_CHECK(round_trip() != 0);
    // Every packed width at every row count: entries are read by one 8-byte load, and the last ones byte by byte.
    for (uint32_t width = 1; width <= 64; width++) {
        const uint64_t top = width == 64 ? UINT64_MAX - 1 : ((uint64_t)1 << width) - 1;
        for (uint32_t rows = 3; rows <= 128; rows += rows < 20 ? 1 : 27) {
            block_shape(rows, FMT_KS_NODE);
            for (uint32_t i = 0; i < rows; i++) {
                block.columns[0][i] = i;
                block.columns[1][i] = i == 1 ? top : i == 0 ? 0 : (i * 0x9E3779B97F4A7C15u) & top;
            }
            CN_CHECK(round_trip() != 0);
        }
    }
    block_shape(3, FMT_KS_IN);
    block.columns[0][0] = 0;
    block.columns[0][1] = UINT64_MAX - 1;
    block.columns[0][2] = UINT64_MAX;
    CN_CHECK(column_enc() == FMT_ENC_FOR);
    // A payload column of two long runs is RLE: the first tuple (1 + 8 + 1 bytes), then the 3-byte DFOR key body.
    block_shape(120, FMT_KS_NODE);
    for (uint32_t i = 0; i < 120; i++) {
        block.columns[0][i] = i;
        block.columns[1][i] = i < 60 ? (uint64_t)1 << 50 : 3;
    }
    CN_CHECK(round_trip() != 0 && encoded[10] == FMT_ENC_DFOR && encoded[13] == FMT_ENC_RLE);
    // A payload column whose values are all equal is CONST. On a size tie the lower encoding number wins (DFOR before
    // RLE).
    block_shape(2, FMT_KS_NODE);
    block.columns[0][1] = 1;
    block.columns[1][0] = 8;
    block.columns[1][1] = 8;
    CN_CHECK(round_trip() == 3 + 3 + 1 + 1 && encoded[3] == FMT_ENC_DFOR && encoded[6] == FMT_ENC_CONST);
}

/* A block of one of four column mixes. Between them, the mixes take every column encoding at several widths. */
static void mixed_block(uint32_t rows, uint32_t mix)
{
    block_shape(rows, FMT_KS_NODE);
    for (uint32_t i = 0; i < rows; i++) {
        const uint64_t noise = (i + 1) * 0x9E3779B97F4A7C15u >> (mix * 11 % 60);
        block.columns[0][i] = mix % 2 ? (uint64_t)i * 3 + (i > rows / 2) : 1000 + (uint64_t)i * 8 + (noise & 7);
        block.columns[1][i] = mix == 0 ? 7 : mix == 1 ? noise : mix == 2 ? (i < rows / 2 ? 5 : 1u << 20) : i / 3;
        block.columns[2][i] = mix == 3 ? UINT64_MAX - noise % 5 : noise & 0xFFFF;
    }
}

/* Bytes that decode are always the bytes the writer gives for the rows they decode to. Every single-byte change of an
 * encoded block is refused or changes the rows, and never gives a second form of the same rows. */
CN_TEST(u_fmt_packed_one_form)
{
    static const uint8_t flips[] = {0x01, 0x02, 0x04, 0x80, 0xFF};
    uint32_t accepted = 0, refused = 0;
    for (uint32_t mix = 0; mix < 4; mix++) {
        for (uint32_t rows = 1; rows <= 128; rows += rows < 6 ? 1 : 61) {
            mixed_block(rows, mix);
            const uint32_t len = round_trip();
            CN_CHECK(len != 0);
            for (uint32_t at = 0; at < len; at++) {
                for (uint32_t f = 0; f < sizeof flips; f++) {
                    uint32_t len_again = 0;
                    encoded[at] ^= flips[f];
                    const bool decoded = fmt_packed_block_decode((base_cursor){encoded, encoded + len}, FMT_KS_NODE,
                                                                 rows, 3, 1, false, &back, nullptr) == CN_OK;
                    if (decoded)
                        CN_CHECK(fmt_packed_block_encode(&back, again, BLOCK_BYTES, &len_again) == CN_OK &&
                                 len_again == len && memcmp(encoded, again, len) == 0);
                    accepted += decoded;
                    refused += !decoded;
                    encoded[at] ^= flips[f];
                }
            }
        }
    }
    CN_CHECK(accepted > 100 && refused > 1000);
}

CN_TEST(u_fmt_bit_exact_choice)
{
    // -0.0 and 0.0 and NaNs with different payloads and signs: a dictionary keeps all bit patterns apart.
    static const uint64_t floats[] = {0x8000000000000000, 0x0000000000000000, 0x7FF8000000000001,
                                      0x7FF8000000000002, 0xFFF8000000000001, 0x7FF0000000000000};
    block_shape(120, FMT_KS_NPROP);
    for (uint32_t i = 0; i < 120; i++) {
        block.columns[0][i] = i;
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, floats[i % 6], FMT_TAG_FLOAT};
    }
    uint32_t len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_DICT);
    for (uint32_t i = 0; i < 120; i++) CN_CHECK(back.values[i].body.len == 8 && back.values[i].tag == FMT_TAG_FLOAT);
    // Integral floats stay floats. INT_FOR would be smaller, but it takes integers only.
    for (uint32_t i = 0; i < 120; i++)
        block.values[i] = (struct fmt_value_ref){{nullptr, 0}, 0x3FF0000000000000 + ((uint64_t)i << 52), FMT_TAG_FLOAT};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_F64_RAW);
    // The integer minimum and maximum together need width 64. An integer given as an 8-byte body equals its scalar.
    static uint8_t minimum_body[8] = {0, 0, 0, 0, 0, 0, 0, 0x80};
    block_shape(3, FMT_KS_NPROP);
    block.columns[0][1] = 1;
    block.columns[0][2] = 2;
    block.values[0] = (struct fmt_value_ref){{minimum_body, 8}, 0, FMT_TAG_INTEGER};
    block.values[1] = (struct fmt_value_ref){{nullptr, 0}, (uint64_t)INT64_MAX, FMT_TAG_INTEGER};
    block.values[2] = (struct fmt_value_ref){{nullptr, 0}, 0, FMT_TAG_INTEGER};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_INT_FOR);
    CN_CHECK(back.values[0].scalar == (uint64_t)INT64_MIN && back.values[1].scalar == (uint64_t)INT64_MAX);
    // Mixed tags fall back to VAR. A value of 1,000 encoded bytes still fits, and one byte more is refused.
    static uint8_t long_body[FMT_INLINE_VALUE_MAX] = {0xE5, 0x07};
    block.values[1] = (struct fmt_value_ref){{long_body, FMT_INLINE_VALUE_MAX - 1}, 0, FMT_TAG_BYTES};
    len = round_trip();
    CN_CHECK(len != 0 && chosen_venc(len) == FMT_VENC_VAR);
    long_body[0] = 0xE6;
    block.values[1].body.len = FMT_INLINE_VALUE_MAX;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL && len == 0);
    // A value that is not a valid value encoding is refused, here an integer body of 7 bytes.
    block.values[1] = (struct fmt_value_ref){{long_body, 7}, 0, FMT_TAG_INTEGER};
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);
}

static struct base_error err;

/* Decodes bytes as a block of keyspace, in the shape that the keyspace's row names. */
static cn_status decode_in(uint16_t keyspace, const uint8_t *bytes, size_t len, uint32_t n_rows)
{
    struct shape shape = shape_of(keyspace);
    base_cursor input = {bytes, bytes + len};
    return fmt_packed_block_decode(input, keyspace, n_rows, shape.arity, shape.key_cols, shape.has_value, &back, &err);
}

/* Hand-made blocks spell out only the columns that a case is about: a key column, a key and a payload column, or a key
 * column and values. Each first value is one LEB128 byte. Zero columns, each with a first value of 0 and a CONST body,
 * fit them to a keyspace: KS_IN after the key column, KS_NODE after the payload column, and KS_NPROP (prop 0) before
 * the key column. */
static cn_status decode_bytes(const uint8_t *bytes, size_t len, uint32_t n_rows, uint8_t arity, bool has_value)
{
    static uint8_t fitted[BLOCK_BYTES];
    uint32_t zeros = !has_value && arity == 1 ? 3 : 1;
    size_t n = 0;
    if (has_value) fitted[n++] = 0;
    memcpy(fitted + n, bytes, arity);
    n += arity;
    for (uint32_t i = 0; !has_value && i < zeros; i++) fitted[n++] = 0;
    if (has_value) fitted[n++] = FMT_ENC_CONST;
    memcpy(fitted + n, bytes + arity, len - arity);
    n += len - arity;
    for (uint32_t i = 0; !has_value && i < zeros; i++) fitted[n++] = FMT_ENC_CONST;
    return decode_in(has_value ? FMT_KS_NPROP : arity == 1 ? FMT_KS_IN : FMT_KS_NODE, fitted, n, n_rows);
}

CN_TEST(u_fmt_packed_corrupt)
{
    // Every cut of a valid block fails.
    block_shape(40, FMT_KS_NPROP);
    for (uint32_t i = 0; i < 40; i++) {
        block.columns[0][i] = i * (uint64_t)i;
        block.columns[1][i] = i % 4;
        block.values[i] = (struct fmt_value_ref){string_body("v", i % 5), 0, FMT_TAG_STRING};
    }
    uint32_t len = round_trip();
    CN_CHECK(len != 0);
    for (uint32_t cut = 0; cut < len; cut++) CN_CHECK(decode_in(FMT_KS_NPROP, encoded, cut, 40) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(back.n_rows == 0);
    // The directory gives the length of the block. A byte after its last part is refused, with or without values.
    encoded[len] = 0;
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len + 1, 40) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: bytes after the block's last part") == 0);
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len, 40) == CN_OK);
    static const uint8_t trailing[] = {5, FMT_ENC_FOR, 6, 2, 0x0C, 0};
    CN_CHECK(decode_bytes(trailing, sizeof trailing, 3, 1, false) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(decode_bytes(trailing, sizeof trailing - 1, 3, 1, false) == CN_OK);
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len, 0) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: n_rows out of range") == 0);
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len, FMT_BLOCK_ROWS_MAX + 1) == CN_ERR_CORRUPT_PAGE);
    // arity and key_cols are those of the keyspace: KS_NPROP has 2 columns, both of them key columns.
    static const uint8_t shapes[][2] = {{2, 1}, {3, 2}, {1, 1}, {FMT_ARITY_MAX + 1, 2}, {2, 3}};
    for (uint32_t i = 0; i < sizeof shapes / sizeof shapes[0]; i++) {
        base_cursor whole = {encoded, encoded + len};
        CN_CHECK(fmt_packed_block_decode(whole, FMT_KS_NPROP, 40, shapes[i][0], shapes[i][1], true, &back, &err) ==
                 CN_ERR_CORRUPT_PAGE);
        CN_CHECK(strcmp(err.message, "packed: arity or key_cols not the keyspace's") == 0);
    }

    // Hand-made one-column blocks of 3 rows: first value 5, then a column body. Each case breaks one rule alone. The
    // width-65 body holds all 17 bytes that its width implies, so only the width rule refuses it.
    static const char column_body[] = "packed: column body";
    static const char not_increasing[] = "packed: key columns not strictly increasing";
    static const struct {
        uint8_t bytes[24];
        uint8_t len;
        const char *rule;
    } broken[] = {
        {{5, FMT_ENC_CONST}, 2, not_increasing},        // all rows 5
        {{5, 4}, 2, column_body},                       // unknown column encoding
        {{5, FMT_ENC_FOR, 6, 0}, 4, column_body},       // FOR width 0
        {{5, FMT_ENC_FOR, 6, 65}, 21, column_body},     // width above 64
        {{5, FMT_ENC_FOR, 6, 2, 0x40}, 5, column_body}, // packed padding bit set
        {{5, FMT_ENC_RLE, 6, 2}, 4, not_increasing},    // rows 6 and 6
        {{5, FMT_ENC_RLE, 6, 0}, 4, column_body},       // run 0
        {{5, FMT_ENC_RLE, 6, 3}, 4, column_body},       // a run past n - 1
        {{5, FMT_ENC_RLE, 6, 1, 7, 2}, 6, column_body}, // a second run past n - 1
        {{5, FMT_ENC_DFOR, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01, 0}, 13, column_body}, // overflow
    };
    for (uint32_t i = 0; i < sizeof broken / sizeof broken[0]; i++) {
        cn_status status = decode_bytes(broken[i].bytes, broken[i].len, 3, 1, false);
        if (status != CN_ERR_CORRUPT_PAGE || strcmp(err.message, broken[i].rule) != 0)
            printf("  case %u: %s\n", i, err.message);
        CN_CHECK(status == CN_ERR_CORRUPT_PAGE && strcmp(err.message, broken[i].rule) == 0);
    }
    // The encoder refuses equal and falling keys: rows (5, 0, 0, 0) twice, then (5, 0, 0, 1) and (4, 0, 0, 0).
    block_shape(2, FMT_KS_IN);
    block.columns[0][0] = 5;
    block.columns[0][1] = 5;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);
    block.columns[3][1] = 1;
    CN_CHECK(round_trip() != 0);
    block.columns[0][1] = 4;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL);
    // 5, 6, 9: FOR from 6 at width 2 (0 then 3) is the smallest body.
    static const uint8_t valid[] = {5, FMT_ENC_FOR, 6, 2, 0x0C};
    CN_CHECK(decode_bytes(valid, sizeof valid, 3, 1, false) == CN_OK && back.columns[0][2] == 9);

    // Value vectors behind a block with one row: first value 1, CONST, followed by the vector.
    static const char vector[] = "packed: value vector";
    static const char not_picked[] = "packed: value vector not in the encoding the writer picks";
    static const struct {
        uint8_t bytes[24];
        uint8_t len;
        const char *rule;
    } vectors[] = {
        {{1, 0, 0}, 3, vector},                                                                           // venc 0
        {{1, 0, 7}, 3, vector},                                                                           // venc 7
        {{1, 0, FMT_VENC_INT_FOR, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 1, 1}, 13, not_picked}, // wraps
        {{1, 0, FMT_VENC_INT_FOR, 0, 0, 0, 0, 0, 0, 0, 0, 65}, 21, vector},              // width above 64
        {{1, 0, FMT_VENC_BOOL_BITS, 0x02}, 4, vector},                                   // padding bit
        {{1, 0, FMT_VENC_FIXED, FMT_TAG_STRING, 8, 1, 2, 3, 4, 5, 6, 7, 8}, 13, vector}, // tag not fixed
        {{1, 0, FMT_VENC_FIXED, FMT_TAG_DATE, 7, 1, 2, 3, 4, 5, 6, 7}, 12, vector},      // width not the tag's
        {{1, 0, FMT_VENC_VAR, 1, 0, 1, 0, FMT_TAG_TRUE}, 8, vector},                     // first offset not 0
        {{1, 0, FMT_VENC_VAR, 0, 0, 0, 0}, 7, vector},                                   // empty value
        {{1, 0, FMT_VENC_DICT, 0, 0, 0, 0}, 7, vector},                                  // empty dictionary
        {{1, 0, FMT_VENC_DICT, 1, 0, 0, 0, 1, 0, FMT_TAG_TRUE, 1, 0x01}, 12, vector},    // code 1 of 1 entry
    };
    for (uint32_t i = 0; i < sizeof vectors / sizeof vectors[0]; i++) {
        cn_status status = decode_bytes(vectors[i].bytes, vectors[i].len, 1, 1, true);
        if (status != CN_ERR_CORRUPT_PAGE || strcmp(err.message, vectors[i].rule) != 0)
            printf("  vector %u: %s\n", i, err.message);
        CN_CHECK(status == CN_ERR_CORRUPT_PAGE && strcmp(err.message, vectors[i].rule) == 0);
    }
    // A VAR entry of 1,001 bytes, which is a bytes value of 998. The entry length rule refuses it before any value is
    // read.
    static uint8_t long_entry[7 + 1001] = {1, 0, FMT_VENC_VAR, 0, 0, 0xE9, 0x03, FMT_TAG_BYTES, 0xE6, 0x07};
    CN_CHECK(decode_bytes(long_entry, sizeof long_entry, 1, 1, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(strcmp(err.message, "packed: value vector") == 0);
    static const uint8_t one_true[] = {1, 0, FMT_VENC_BOOL_BITS, 0x01};
    CN_CHECK(decode_bytes(one_true, sizeof one_true, 1, 1, true) == CN_OK && back.values[0].tag == FMT_TAG_TRUE);

    // Encoding refuses unsorted keys, a shape other than the keyspace's, and a short buffer. The KS_IN block of rows
    // (2, 0, 0, 0) and (3, 0, 0, 0) is the first tuple, a 3-byte DFOR body and three CONST bodies: 10 bytes.
    block_shape(2, FMT_KS_IN);
    block.columns[0][0] = 2;
    block.columns[0][1] = 1;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL && len == 0);
    block.columns[0][1] = 3;
    static const uint8_t bad_shapes[][2] = {{4, 0}, {4, 3}, {5, 4}, {3, 3}};
    for (uint32_t i = 0; i < sizeof bad_shapes / sizeof bad_shapes[0]; i++) {
        block.arity = bad_shapes[i][0];
        block.key_cols = bad_shapes[i][1];
        CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL && len == 0);
    }
    use_keyspace(FMT_KS_IN);
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_OK && len == 10);
    for (uint32_t cap = 0; cap < 10; cap++)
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
    // Key column 0, 1, 2 (DFOR), and payload 7, 7, 7 in FOR and in RLE where CONST applies.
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
    // One row TRUE as VAR where BOOL_BITS applies, and integer 5 as INT_FOR from 4 at width 1 and from 5 at width 1.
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
    // Rows 1 to 4 with "abc", "abd", "abc", "abd": codes that are not in first-use order, then a code width of 2.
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
    uint8_t bytes[48];
    uint8_t len;
} not_values[] = {
    {{1, 0, FMT_VENC_VAR, 0, 0, 8, 0, FMT_TAG_INTEGER, 1, 2, 3, 4, 5, 6, 7}, 15}, // integer body of 7 bytes
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_RDF_TRIPLE}, 8},                    // RDF triple term
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_OBJECT_PATH + 1}, 8},               // unknown tag
    {{1, 0, FMT_VENC_VAR, 0, 0, 3, 0, FMT_TAG_STRING, 5, 'a'}, 10},               // length 5 with 1 byte
    {{1, 0, FMT_VENC_VAR, 0, 0, 2, 0, FMT_TAG_TRUE, 0}, 9},                       // a byte after true
    {{1, 0, FMT_VENC_VAR, 0, 0, 2, 0, FMT_TAG_NULL, 1}, 9},                       // trailing byte
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_UNBOUND}, 8},                       // unbound
    // Decimals: a limb of 10^9, sign 1 with no limbs (negative zero), and a top limb of 0.
    {{1, 0, FMT_VENC_VAR, 0, 0, 15, 0, FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0x00, 0xCA, 0x9A, 0x3B}, 22},
    {{1, 0, FMT_VENC_VAR, 0, 0, 11, 0, FMT_TAG_DECIMAL, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 18},
    {{1, 0, FMT_VENC_VAR, 0, 0, 15, 0, FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0}, 22},
    {{1, 0, FMT_VENC_VAR, 0, 0, 4, 0, FMT_TAG_LIST, 2, 1, FMT_TAG_TRUE}, 11},    // 2 items in 1 byte
    {{1, 0, FMT_VENC_VAR, 0, 0, 3, 0, FMT_TAG_RDF_LITERAL, 5, 'a'}, 10},         // lexical form past the body
    {{1, 0, FMT_VENC_VAR, 0, 0, 1, 0, FMT_TAG_PROPERTY}, 8},                     // property without an owner
    {{1, 0, FMT_VENC_VAR, 0, 0, 6, 0, FMT_TAG_MAP, 0, 3, 0xFF, 0xFF, 0xFF}, 13}, // no items in 3 bytes
    // Each body kind with one byte after its last part.
    {{1, 0, FMT_VENC_VAR, 0, 0, 4, 0, FMT_TAG_STRING, 1, 'a', 0}, 11},
    {{1, 0, FMT_VENC_VAR, 0, 0, 5, 0, FMT_TAG_LIST, 1, 1, FMT_TAG_TRUE, 0}, 12},
    {{1, 0, FMT_VENC_VAR, 0, 0, 16, 0, FMT_TAG_DECIMAL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0}, 23},
    {{1, 0, FMT_VENC_VAR, 0, 0, 8, 0, FMT_TAG_VECTOR, FMT_VEC_I8, 1, 0, 0, 0, 7, 0}, 15},
    {{1, 0, FMT_VENC_VAR, 0, 0, 14, 0, FMT_TAG_RDF_LITERAL, 1, 'a', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 21},
    {{1, 0, FMT_VENC_VAR, 0, 0, 35, 0, FMT_TAG_PROPERTY, FMT_TAG_NODE}, 42},
    // Strings are UTF-8: an overlong string, an IRI byte FF, and the lexical form and language tag of an RDF literal.
    {{1, 0, FMT_VENC_VAR, 0, 0, 4, 0, FMT_TAG_STRING, 2, 0xC0, 0x80}, 11},
    {{1, 0, FMT_VENC_VAR, 0, 0, 3, 0, FMT_TAG_IRI, 1, 0xFF}, 10},
    {{1, 0, FMT_VENC_VAR, 0, 0, 13, 0, FMT_TAG_RDF_LITERAL, 1, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 20},
    {{1, 0, FMT_VENC_VAR, 0, 0, 14, 0, FMT_TAG_RDF_LITERAL, 1, 'a', 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xFF, 0}, 21},
    // The direction of an RDF literal is none, ltr or rtl, and only a literal with a language tag has one.
    {{1, 0, FMT_VENC_VAR, 0, 0, 15, 0, FMT_TAG_RDF_LITERAL, 1, 'a', 0, 0, 0, 0, 0, 0, 0, 0, 2, 'e', 'n', 3}, 22},
    {{1, 0, FMT_VENC_VAR, 0, 0, 13, 0, FMT_TAG_RDF_LITERAL, 1, 'a', 0, 0, 0, 0, 0, 0, 0, 0, 0, FMT_DIR_LTR}, 20},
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
        {{1, 0, FMT_VENC_VAR, 0, 0, 4, 0, FMT_TAG_STRING, 2, 0xC3, 0xA9}, 11, 1, 1, true},
        {{1, 0, FMT_VENC_VAR, 0,   0,          15, 0, FMT_TAG_RDF_LITERAL, 1, 'a', 0, 0, 0, 0, 0, 0, 0,
          0, 2, 'e',          'n', FMT_DIR_RTL},
         22,
         1,
         1,
         true},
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

/* The value vector encoding of block in keyspace, in the shape of that keyspace. */
static uint8_t keyspace_venc(uint16_t keyspace)
{
    use_keyspace(keyspace);
    uint32_t len = round_trip();
    return len == 0 ? 0 : chosen_venc(len);
}

/* Encoding block in keyspace's shape is refused. */
static bool refused(uint16_t keyspace)
{
    uint32_t len = 1;
    use_keyspace(keyspace);
    return fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) == CN_ERR_INTERNAL && len == 0;
}

/* Encodes block in from, then decodes those bytes as a block of keyspace into back. Returns the rule that the decoder
 * names, or "". */
static const char *decoded_as(uint16_t from, uint16_t keyspace)
{
    uint32_t len = 0;
    use_keyspace(from);
    if (fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &len) != CN_OK) return "not encoded";
    return decode_in(keyspace, encoded, len, block.n_rows) == CN_OK ? "" : err.message;
}

static bool rule_is(const char *message, const char *rule)
{
    if (strcmp(message, rule) != 0) printf("  got: %s\n", message);
    return strcmp(message, rule) == 0;
}

static uint8_t lob_slots[2][32];

/* A large-value reference in slot to len content bytes of content_tag at root page root, written field by field so that
 * it can break any rule. */
static struct fmt_value_ref lob_value(uint32_t slot, uint64_t root, uint64_t len, uint8_t content_tag)
{
    uint8_t *bytes = lob_slots[slot];
    memset(bytes, 0, 32);
    base_wcursor out = {bytes, bytes + 32};
    bool ok = base_wr_u64le(&out, root) && base_wr_u64le(&out, 1) && base_wr_u64le(&out, len) &&
              base_wr_u8(&out, len > FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES) && base_wr_u8(&out, content_tag);
    CN_ASSERT(ok);
    return (struct fmt_value_ref){{bytes, 32}, 0, FMT_TAG_LOB_REF};
}

CN_TEST(u_fmt_packed_payload_forms)
{
    block_shape(1, FMT_KS_NPROP);
    block.values[0] = (struct fmt_value_ref){.tag = FMT_TAG_NULL};
    CN_CHECK(!refused(FMT_KS_NPROP) && !refused(FMT_KS_EPROP) && refused(FMT_KS_ID2TERM));
    static const char tag_rule[] = "packed: value tag not the keyspace's";
    static const char venc_rule[] = "packed: value vector encoding not the keyspace's";
    static const char entry_rule[] = "packed: value entry not a valid value encoding";
    // Ten equal MERGE_SUM pairs: DICT would be smaller, but KS_STATDELTA and KS_FT_STAT keep FIXED. A pair belongs only
    // in those SUM base trees.
    static uint8_t pair[16] = {1, 2, 3};
    block_shape(10, FMT_KS_NPROP);
    for (uint32_t i = 0; i < 10; i++) {
        block.columns[0][i] = i;
        block.values[i] = (struct fmt_value_ref){{pair, 16}, 0, FMT_TAG_MERGE_SUM};
    }
    CN_CHECK(keyspace_venc(FMT_KS_STATDELTA) == FMT_VENC_FIXED && keyspace_venc(FMT_KS_FT_STAT) == FMT_VENC_FIXED);
    CN_CHECK(refused(FMT_KS_NPROP) && refused(FMT_KS_EPROP) && refused(FMT_KS_ID2TERM));
    CN_CHECK(rule_is(decoded_as(FMT_KS_FT_STAT, FMT_KS_NPROP), tag_rule));
    // Equal dates are DICT in KS_NPROP, an encoding that KS_FT_STAT refuses. Distinct dates are FIXED, with a tag that
    // it refuses.
    static uint8_t dates[10][8];
    for (uint32_t i = 0; i < 10; i++) block.values[i] = (struct fmt_value_ref){{dates[0], 8}, 0, FMT_TAG_DATE};
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_DICT);
    CN_CHECK(rule_is(decoded_as(FMT_KS_NPROP, FMT_KS_FT_STAT), venc_rule));
    for (uint32_t i = 0; i < 10; i++) {
        dates[i][0] = (uint8_t)i;
        block.values[i] = (struct fmt_value_ref){{dates[i], 8}, 0, FMT_TAG_DATE};
    }
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_FIXED);
    CN_CHECK(rule_is(decoded_as(FMT_KS_NPROP, FMT_KS_FT_STAT), tag_rule) && refused(FMT_KS_STATDELTA));

    // Equal bytes values stay VAR in KS_FT_POST and KS_FT_DOC.
    static const uint8_t posting[4] = {3, 1, 1, 0};
    for (uint32_t i = 0; i < 10; i++) block.values[i] = (struct fmt_value_ref){{posting, 4}, 0, FMT_TAG_BYTES};
    CN_CHECK(keyspace_venc(FMT_KS_NPROP) == FMT_VENC_DICT);
    CN_CHECK(keyspace_venc(FMT_KS_FT_POST) == FMT_VENC_VAR && keyspace_venc(FMT_KS_FT_DOC) == FMT_VENC_VAR);
    CN_CHECK(rule_is(decoded_as(FMT_KS_NPROP, FMT_KS_FT_POST), venc_rule));

    // One row, where VAR is smallest everywhere: a string is not a posting, a posting is not a term, and an integer (a
    // one-column INT_FOR block) is neither.
    bodies_used = 0;
    block_shape(1, FMT_KS_NPROP);
    block.values[0] = (struct fmt_value_ref){string_body("abc", 0), 0, FMT_TAG_STRING};
    CN_CHECK(refused(FMT_KS_FT_POST) && refused(FMT_KS_FT_DOC) && refused(FMT_KS_ID2TERM));
    CN_CHECK(rule_is(decoded_as(FMT_KS_NPROP, FMT_KS_FT_POST), tag_rule));
    block.values[0] = (struct fmt_value_ref){{posting, 4}, 0, FMT_TAG_BYTES};
    CN_CHECK(refused(FMT_KS_ID2TERM) && rule_is(decoded_as(FMT_KS_FT_DOC, FMT_KS_ID2TERM), tag_rule));
    block.values[0] = (struct fmt_value_ref){{nullptr, 0}, 5, FMT_TAG_INTEGER};
    CN_CHECK(refused(FMT_KS_ID2TERM));
    static const uint8_t int_term[] = {1, FMT_ENC_CONST, FMT_VENC_INT_FOR, 5, 0, 0, 0, 0, 0, 0, 0, 0};
    CN_CHECK(decode_in(FMT_KS_ID2TERM, int_term, sizeof int_term, 1) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(rule_is(err.message, venc_rule));
    block.values[0] = (struct fmt_value_ref){string_body("http://x/", 0), 0, FMT_TAG_IRI};
    CN_CHECK(keyspace_venc(FMT_KS_ID2TERM) == FMT_VENC_VAR);

    // A posting or a term above 1,000 bytes is a large-value reference whose content has the tag of the row.
    block.values[0] = lob_value(0, 9, 5000, FMT_TAG_BYTES);
    CN_CHECK(keyspace_venc(FMT_KS_FT_POST) == FMT_VENC_VAR && keyspace_venc(FMT_KS_FT_DOC) == FMT_VENC_VAR);
    CN_CHECK(refused(FMT_KS_ID2TERM) && rule_is(decoded_as(FMT_KS_FT_DOC, FMT_KS_ID2TERM), tag_rule));
    block.values[0] = lob_value(0, 9, 5000, FMT_TAG_RDF_LITERAL);
    CN_CHECK(keyspace_venc(FMT_KS_ID2TERM) == FMT_VENC_VAR);
    CN_CHECK(refused(FMT_KS_FT_DOC) && rule_is(decoded_as(FMT_KS_ID2TERM, FMT_KS_FT_DOC), tag_rule));

    // A large-value reference entry follows the fmt_lob rules (depth 1 here, not 0) and holds a value that does not
    // fit inline: len at least 1,000, the bytes after the tag.
    block.values[0] = lob_value(0, 9, 5000, FMT_TAG_STRING);
    use_keyspace(FMT_KS_NPROP);
    uint32_t len = round_trip();
    CN_CHECK(len != 0);
    encoded[len - 32 + 24] = 0;
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len, 1) == CN_ERR_CORRUPT_PAGE && rule_is(err.message, entry_rule));
    lob_slots[0][24] = 0;
    CN_CHECK(refused(FMT_KS_NPROP));
    block.values[0] = lob_value(0, 9, FMT_INLINE_VALUE_MAX, FMT_TAG_STRING);
    len = round_trip();
    CN_CHECK(len != 0);
    encoded[len - 32 + 16] = (uint8_t)((FMT_INLINE_VALUE_MAX - 1) & 0xFF);
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len, 1) == CN_ERR_CORRUPT_PAGE && rule_is(err.message, entry_rule));
    block.values[0] = lob_value(0, 9, FMT_INLINE_VALUE_MAX - 1, FMT_TAG_STRING);
    CN_CHECK(refused(FMT_KS_NPROP));
    // A temp large value may be short and start at temp page 0. Its head round trips, but no database entry holds it.
    uint8_t temp_head[33] = {FMT_TAG_LOB_REF};
    block.values[0] = lob_value(0, 0, FMT_INLINE_VALUE_MAX - 1, FMT_TAG_STRING);
    memcpy(temp_head + 1, lob_slots[0], 32);
    base_cursor head_in = {temp_head, temp_head + sizeof temp_head};
    struct fmt_value_head head;
    uint8_t head_out[33];
    base_wcursor head_wr = {head_out, head_out + sizeof head_out};
    CN_CHECK(fmt_value_head_decode(&head_in, &head) && head_in.p == head_in.end &&
             fmt_value_head_encode(&head, &head_wr) && memcmp(head_out, temp_head, sizeof temp_head) == 0);
    CN_CHECK(refused(FMT_KS_NPROP));
    block.values[0] = lob_value(0, 0, 5000, FMT_TAG_STRING);
    CN_CHECK(refused(FMT_KS_NPROP));
    block.values[0] = lob_value(0, 9, 5000, FMT_TAG_STRING);
    len = round_trip();
    encoded[len - 32] = 0;
    CN_CHECK(decode_in(FMT_KS_NPROP, encoded, len, 1) == CN_ERR_CORRUPT_PAGE && rule_is(err.message, entry_rule));
    // Its 32 bytes end the entry, and one more is refused.
    uint8_t lob_entry[7 + 34] = {1, 0, FMT_VENC_VAR, 0, 0, 34, 0, FMT_TAG_LOB_REF};
    lob_value(1, 9, 5000, FMT_TAG_STRING);
    memcpy(lob_entry + 8, lob_slots[1], 32);
    CN_CHECK(decode_bytes(lob_entry, sizeof lob_entry, 1, 1, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(rule_is(err.message, entry_rule));
    lob_entry[5] = 33;
    CN_CHECK(decode_bytes(lob_entry, sizeof lob_entry - 1, 1, 1, true) == CN_OK);

    // A large value belongs to one entry: two rows of a block never name the same root page, in any encoding.
    block_shape(2, FMT_KS_NPROP);
    block.columns[0][1] = 1;
    block.values[0] = lob_value(0, 9, 5000, FMT_TAG_STRING);
    block.values[1] = lob_value(1, 10, 5000, FMT_TAG_STRING);
    CN_CHECK(round_trip() != 0);
    block.values[1] = lob_value(1, 9, 6000, FMT_TAG_STRING);
    CN_CHECK(refused(FMT_KS_NPROP));
    block.values[1] = lob_value(1, 9, 5000, FMT_TAG_STRING);
    CN_CHECK(refused(FMT_KS_NPROP));
    uint8_t shared[12 + 32 + 1] = {1, FMT_ENC_DFOR, 1, 0, FMT_VENC_DICT, 1, 0, 0, 0, 33, 0, FMT_TAG_LOB_REF};
    memcpy(shared + 12, lob_slots[0], 32);
    CN_CHECK(decode_bytes(shared, sizeof shared, 2, 1, true) == CN_ERR_CORRUPT_PAGE);
    CN_CHECK(rule_is(err.message, "packed: large value in two rows"));

    // The value vector is present exactly when the keyspace's row has one. A keyspace without a row has no packed leaf.
    // arity and key_cols are those of the row. One KS_NODE row is 3 first values and 3 CONST bodies. One KS_NPROP row
    // is 2 and 2, then a true value.
    static const char presence_rule[] = "packed: value vector presence not the keyspace's";
    static const char shape_rule[] = "packed: arity or key_cols not the keyspace's";
    static const uint8_t node_row[] = {1, 0, 0, 0, 0, 0};
    static const uint8_t nprop_row[] = {0, 1, 0, 0, FMT_VENC_BOOL_BITS, 1};
    struct {
        const uint8_t *bytes;
        const char *rule;
        uint16_t keyspace;
        uint8_t len;
        uint8_t arity;
        uint8_t key_cols;
        bool has_value;
    } const rows[] = {
        {node_row, "", FMT_KS_NODE, sizeof node_row, 3, 1, false},
        {node_row, presence_rule, FMT_KS_NPROP, sizeof node_row, 3, 1, false},
        {node_row, "packed: keyspace without packed leaves", FMT_KS_KEY, sizeof node_row, 3, 1, false},
        {node_row, shape_rule, FMT_KS_NODE, sizeof node_row, 3, 3, false},
        {node_row, shape_rule, FMT_KS_IN, sizeof node_row, 3, 3, false},
        {nprop_row, "", FMT_KS_NPROP, sizeof nprop_row, 2, 2, true},
        {nprop_row, presence_rule, FMT_KS_NODE, sizeof nprop_row, 2, 2, true},
        {nprop_row, shape_rule, FMT_KS_ID2TERM, sizeof nprop_row, 2, 2, true},
        {nprop_row, shape_rule, FMT_KS_NPROP, sizeof nprop_row, 2, 1, true},
    };
    for (uint32_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        base_cursor input = {rows[i].bytes, rows[i].bytes + rows[i].len};
        cn_status status = fmt_packed_block_decode(input, rows[i].keyspace, 1, rows[i].arity, rows[i].key_cols,
                                                   rows[i].has_value, &back, &err);
        CN_CHECK(rule_is(status == CN_OK ? "" : err.message, rows[i].rule));
    }
    block_shape(1, FMT_KS_NPROP);
    block.values[0] = (struct fmt_value_ref){{nullptr, 0}, 0, FMT_TAG_TRUE};
    CN_CHECK(round_trip() != 0);
    block.keyspace = FMT_KS_NODE;
    uint32_t written = 1;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &written) == CN_ERR_INTERNAL && written == 0);
    block.keyspace = FMT_KS_KEY;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &written) == CN_ERR_INTERNAL);
    block.keyspace = FMT_KS_FT_STAT;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &written) == CN_ERR_INTERNAL);
    block.keyspace = FMT_KS_ID2TERM;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &written) == CN_ERR_INTERNAL);
    block.keyspace = FMT_KS_NPROP;
    block.has_value = false;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &written) == CN_ERR_INTERNAL);
    block.keyspace = FMT_KS_KEY;
    block.arity = 0;
    block.key_cols = 0;
    CN_CHECK(fmt_packed_block_encode(&block, encoded, BLOCK_BYTES, &written) == CN_ERR_INTERNAL);

    // The owner of a property is a node or a relationship value, followed by the key and the ordinal.
    static uint8_t property[1 + 16 + 16] = {FMT_TAG_NODE};
    block_shape(1, FMT_KS_NPROP);
    block.values[0] = (struct fmt_value_ref){{property, sizeof property}, 0, FMT_TAG_PROPERTY};
    CN_CHECK(round_trip() != 0);
    property[0] = FMT_TAG_UUID;
    CN_CHECK(refused(FMT_KS_NPROP));
}
