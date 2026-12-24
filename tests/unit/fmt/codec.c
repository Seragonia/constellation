/* Sub-structure codecs: round trips, truncation at every length, rules and byte layout. */
#include "cn_test.h"
#include "fmt.h"

static const uint8_t pattern[1100] = {
    1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
    17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
};

static bool all_zero(const void *object, size_t size)
{
    const uint8_t *bytes = object;
    uint8_t any = 0;
    for (size_t i = 0; i < size; i++) any |= bytes[i];
    return any == 0;
}

/* Each codec gets its samples, an encoder of sample i, and a decoder that re-encodes what it read. */
#define CODEC_CASE(codec, type, ...)                                                                                   \
    static const type codec##_samples[] = {__VA_ARGS__};                                                               \
    static bool codec##_encode_sample(uint32_t sample, base_wcursor *out)                                              \
    {                                                                                                                  \
        return fmt_##codec##_encode(&codec##_samples[sample], out);                                                    \
    }                                                                                                                  \
    static bool codec##_redo(base_cursor *input, base_wcursor *out, bool *zeroed)                                      \
    {                                                                                                                  \
        type value;                                                                                                    \
        memset(&value, 0xA5, sizeof value);                                                                            \
        bool ok = fmt_##codec##_decode(input, &value);                                                                 \
        *zeroed = all_zero(&value, sizeof value);                                                                      \
        return ok && fmt_##codec##_encode(&value, out);                                                                \
    }

#define CODEC_ENTRY(codec, whole)                                                                                      \
    {#codec, codec##_encode_sample, codec##_redo, sizeof codec##_samples / sizeof codec##_samples[0], whole}

static constexpr uint64_t big = (uint64_t)1 << 40;
/* Sign 0 and the largest scale, INT64_MAX. */
static const uint8_t zero_sign[9] = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F};
static constexpr uint64_t leaf_pages = FMT_SM_LEAF_PAGES;
/* A large value of 5,000 bytes: root page 1, depth 1, string content. */
static const uint8_t lob_5000[32] = {1, 0, 0, 0,    0,    0, 0, 0, 0, 0, 0, 0, 0,
                                     0, 0, 0, 0x88, 0x13, 0, 0, 0, 0, 0, 0, 1, FMT_TAG_STRING};
/* The summary of a slotted tree's child, and a summary of an unknown kind that is as long as a summary may be. */
static const uint8_t no_summary[1] = {FMT_SUMMARY_NONE};
static const uint8_t wide_summary[FMT_INNER_SUMMARY_MAX] = {FMT_SUMMARY_SIGNATURE + 1};

CODEC_CASE(pref, fmt_pref, {0, 0}, {1, UINT64_MAX}, {big + 5, (uint64_t)1 << 62})
CODEC_CASE(lob, struct fmt_lob, {{1, 0}, 1000, 0, FMT_TAG_PATH, {0}}, {{7, 9}, 4064, 0, FMT_TAG_BYTES, {0}},
           {{7, 9}, 4065, 1, FMT_TAG_LIST, {0}}, {{7, 9}, UINT64_MAX, 7, FMT_TAG_STRING, {0}})
CODEC_CASE(tree_ref, struct fmt_tree_ref, {.arity = 0},
           {{3, 4}, 2, FMT_PAGE_LEAF_PACKED, FMT_ARITY_MAX, 0, 4, {0}, big, UINT64_MAX},
           {{big, 1}, FMT_TREE_HEIGHT_MAX, FMT_PAGE_LEAF_SLOTTED, 0, 0, 0, {0}, 1, 0})
CODEC_CASE(log_record, struct fmt_log_record, {.type = FMT_REC_END},
           {.type = FMT_REC_TXN_BEGIN, .txn_id = big, .nonce = UINT64_MAX},
           {.type = FMT_REC_PUT, .key = {pattern, 2}, .value_len = 1},
           {.type = FMT_REC_PUT, .key = {pattern, FMT_KEY_MAX}, .value_len = FMT_BATCH_PAYLOAD_MAX - 518},
           {.type = FMT_REC_DEL, .key = {pattern, 128}},
           {.type = FMT_REC_SEQ, .seq = FMT_SEQ_TXN, .graph = big, .next = UINT64_MAX},
           {.type = FMT_REC_SEQ, .seq = FMT_SEQ_STAGING_OWNER},
           {.type = FMT_REC_TXN_COMMIT, .txn_id = 1, .csn = big, .n_changes = UINT64_MAX, .txn_crc = UINT32_MAX},
           {.type = FMT_REC_ADD, .key = {pattern, 10}, .delta = INT64_MIN})
CODEC_CASE(value_head, struct fmt_value_head, {.tag = FMT_TAG_NULL}, {.tag = FMT_TAG_FALSE}, {.tag = FMT_TAG_TRUE},
           {{pattern, 8}, .tag = FMT_TAG_INTEGER}, {{pattern, 8}, .tag = FMT_TAG_FLOAT},
           {.count = 0, .tag = FMT_TAG_STRING}, {.count = UINT64_MAX, .tag = FMT_TAG_BYTES},
           {.count = big, .byte_len = UINT64_MAX, .tag = FMT_TAG_LIST}, {.count = 1, .byte_len = 3, .tag = FMT_TAG_MAP},
           {{pattern, 16}, .tag = FMT_TAG_NODE}, {{pattern, 40}, .tag = FMT_TAG_RELATIONSHIP},
           {.count = 127, .tag = FMT_TAG_PATH}, {{pattern, 8}, .tag = FMT_TAG_DATE},
           {{pattern, 8}, .tag = FMT_TAG_LOCAL_TIME}, {{pattern, 12}, .tag = FMT_TAG_TIME},
           {{pattern, 12}, .tag = FMT_TAG_LOCAL_DATETIME}, {{pattern, 18}, .tag = FMT_TAG_DATETIME},
           {{pattern, 28}, .tag = FMT_TAG_DURATION}, {{pattern, 9}, .count = 128, .tag = FMT_TAG_DECIMAL},
           {{zero_sign, 9}, .count = 1, .tag = FMT_TAG_DECIMAL}, {.count = 5, .tag = FMT_TAG_IRI},
           {{pattern, 8}, .tag = FMT_TAG_BLANK_NODE}, {.count = 64, .tag = FMT_TAG_RDF_LITERAL},
           {{pattern, 16}, .tag = FMT_TAG_UUID}, {{pattern, 5}, .tag = FMT_TAG_VECTOR},
           {.count = 2, .byte_len = big, .tag = FMT_TAG_SET}, {{lob_5000, 32}, .tag = FMT_TAG_LOB_REF},
           {.tag = FMT_TAG_PROPERTY}, {.tag = FMT_TAG_UNBOUND}, {{pattern, 16}, .tag = FMT_TAG_MERGE_SUM})
CODEC_CASE(inner_cell, struct fmt_inner_cell, {.key = {pattern, 0}, .summary = {no_summary, 1}},
           {{big, UINT64_MAX}, UINT64_MAX, {pattern, FMT_INNER_KEY_MAX}, {wide_summary, FMT_INNER_SUMMARY_MAX}})
CODEC_CASE(leaf_cell, struct fmt_leaf_cell, {{pattern, 0}, {pattern, 0}, false}, {{pattern, 3}, {pattern, 32}, true},
           {{pattern, 3}, {pattern, 33}, true},
           {{pattern, FMT_LEAF_KEY_MAX}, {pattern, FMT_INLINE_VALUE_MAX + 1}, false})
CODEC_CASE(sm_leaf_hdr, struct fmt_sm_leaf_hdr, {0, 0}, {FMT_SM_LEAF_PAGES, FMT_SM_LEAF_PAGES - 1})
CODEC_CASE(sm_index_entry, struct fmt_sm_index_entry, {{0, 0}, 0}, {{big, UINT64_MAX}, FMT_SM_LEAF_PAGES})
CODEC_CASE(summary, struct fmt_summary, {.kind = FMT_SUMMARY_NONE},
           {.min = (uint64_t)INT64_MIN, .max = INT64_MAX, .type_mask = FMT_CLASS_INTEGER, .kind = FMT_SUMMARY_INT},
           {.min = 1, .max = UINT64_MAX, .type_mask = FMT_CLASS_FLOAT, .kind = FMT_SUMMARY_FLOAT, .has_nan = true},
           {.min = 0x6162630000000000, .max = big, .type_mask = 0xFFF, .kind = FMT_SUMMARY_PREFIX},
           {.sig = UINT64_MAX, .kind = FMT_SUMMARY_SIGNATURE})
CODEC_CASE(node_row, struct fmt_node_row, {0, 0}, {big, UINT64_MAX})
CODEC_CASE(graphs_row, struct fmt_graphs_row, {0, 0, 0}, {big, FMT_GRAPHS_EXPLICIT | FMT_GRAPHS_DROPPED, UINT64_MAX})
CODEC_CASE(status_row, struct fmt_status_row, {big, 7, 0}, {UINT64_MAX, UINT64_MAX, FMT_STATUS_OUTCOME_ONLY})
CODEC_CASE(freed_row, struct fmt_freed_row,
           {.start_page = FMT_SM_PAGES_MAX - leaf_pages, .n_pages = leaf_pages, .kind = FMT_FREED_RUN},
           {.write_gen = UINT64_MAX, .start_page = 2 * leaf_pages - 1, .n_pages = 1, .kind = FMT_FREED_RUN},
           {.lob = {{big, 3}, big * 4096, 6, FMT_TAG_BYTES, {0}}, .write_gen = 3, .kind = FMT_FREED_LOB})
CODEC_CASE(drain_row, struct fmt_drain_row, {{pattern, 0}, 0}, {{pattern, FMT_LEAF_KEY_MAX}, UINT64_MAX})
CODEC_CASE(vec_owner_row, struct fmt_vec_owner_row, {0, 1}, {big, UINT64_MAX})
CODEC_CASE(posting_head, struct fmt_posting_head, {0, 0}, {1, 127}, {UINT64_MAX, big})
CODEC_CASE(ft_doc_tail, struct fmt_ft_doc_tail, {0, 0}, {big, UINT64_MAX})
CODEC_CASE(vec_cent_tail, struct fmt_vec_cent_tail, {0, 0}, {big, FMT_VEC_CENT_NO_SPLIT})

static const struct {
    const char *name;
    bool (*encode)(uint32_t sample, base_wcursor *out);
    bool (*redo)(base_cursor *input, base_wcursor *out, bool *zeroed);
    uint32_t n_samples;
    bool whole_value;
} codecs[] = {
    CODEC_ENTRY(pref, false),          CODEC_ENTRY(lob, false),          CODEC_ENTRY(tree_ref, false),
    CODEC_ENTRY(log_record, false),    CODEC_ENTRY(value_head, false),   CODEC_ENTRY(inner_cell, false),
    CODEC_ENTRY(leaf_cell, false),     CODEC_ENTRY(sm_leaf_hdr, false),  CODEC_ENTRY(sm_index_entry, false),
    CODEC_ENTRY(summary, false),       CODEC_ENTRY(node_row, false),     CODEC_ENTRY(graphs_row, false),
    CODEC_ENTRY(status_row, false),    CODEC_ENTRY(freed_row, false),    CODEC_ENTRY(drain_row, true),
    CODEC_ENTRY(vec_owner_row, false), CODEC_ENTRY(posting_head, false), CODEC_ENTRY(ft_doc_tail, false),
    CODEC_ENTRY(vec_cent_tail, false),
};

enum { CODEC_COUNT = sizeof codecs / sizeof codecs[0], BUFFER_BYTES = 1600 };

CN_TEST(u_fmt_roundtrip)
{
    static uint8_t first[BUFFER_BYTES];
    static uint8_t second[BUFFER_BYTES];
    for (uint32_t i = 0; i < CODEC_COUNT; i++) {
        for (uint32_t j = 0; j < codecs[i].n_samples; j++) {
            base_wcursor out = {first, first + BUFFER_BYTES};
            CN_CHECK(codecs[i].encode(j, &out));
            size_t len = (size_t)(out.p - first);
            base_cursor input = {first, first + len};
            base_wcursor again = {second, second + BUFFER_BYTES};
            bool zeroed = true;
            if (!codecs[i].redo(&input, &again, &zeroed)) printf("  %s sample %u\n", codecs[i].name, j);
            CN_CHECK(input.p == input.end && (size_t)(again.p - second) == len && memcmp(first, second, len) == 0);
        }
    }
}

CN_TEST(u_fmt_truncation)
{
    static uint8_t first[BUFFER_BYTES];
    static uint8_t second[BUFFER_BYTES];
    for (uint32_t i = 0; i < CODEC_COUNT; i++) {
        for (uint32_t j = 0; j < codecs[i].n_samples; j++) {
            base_wcursor out = {first, first + BUFFER_BYTES};
            CN_CHECK(codecs[i].encode(j, &out));
            size_t len = (size_t)(out.p - first);
            // A whole-value decoder reads any input at least as long as its fixed tail as some value.
            size_t cut_end = codecs[i].whole_value ? sizeof(uint64_t) : len;
            for (size_t cut = 0; cut < cut_end; cut++) {
                base_cursor input = {first, first + cut};
                base_wcursor again = {second, second + BUFFER_BYTES};
                bool zeroed = false;
                if (codecs[i].redo(&input, &again, &zeroed)) printf("  %s sample %u cut %zu\n", codecs[i].name, j, cut);
                CN_CHECK(input.p == first && again.p == second && zeroed);
            }
            for (size_t cap = 0; cap < len; cap++) {
                base_wcursor short_out = {second, second + cap};
                CN_CHECK(!codecs[i].encode(j, &short_out) && short_out.p == second);
            }
        }
    }
}

static size_t encoded_len(bool encoded, base_wcursor out, const uint8_t *start)
{
    return encoded ? (size_t)(out.p - start) : 0;
}

CN_TEST(u_fmt_ids_past_2_32)
{
    static uint8_t bytes[BUFFER_BYTES];
    const uint64_t past = ((uint64_t)1 << 32) + 3;
    base_wcursor out = {bytes, bytes + BUFFER_BYTES};
    struct fmt_tree_ref ref = {{past, past + 1}, 4, FMT_PAGE_LEAF_PACKED, 4, 0, 4, {0}, past + 2, past + 3};
    struct fmt_freed_row run = {.write_gen = past + 4, .start_page = past, .n_pages = 1, .kind = FMT_FREED_RUN};
    struct fmt_log_record put = {.type = FMT_REC_PUT, .key = {pattern, 12}, .value_len = FMT_BATCH_PAYLOAD_MAX - 17};
    struct fmt_value_head decimal = {{pattern, 9}, .count = past, .tag = FMT_TAG_DECIMAL};
    struct fmt_inner_cell cell = {{past, past}, past, {pattern, 1}, {no_summary, 1}};
    struct fmt_posting_head posting = {past, past + 1};
    bool ok = fmt_tree_ref_encode(&ref, &out) && fmt_freed_row_encode(&run, &out) &&
              fmt_log_record_encode(&put, &out) && fmt_value_head_encode(&decimal, &out) &&
              fmt_inner_cell_encode(&cell, &out) && fmt_posting_head_encode(&posting, &out);
    base_cursor input = {bytes, bytes + encoded_len(ok, out, bytes)};
    struct fmt_tree_ref ref_back;
    struct fmt_freed_row run_back;
    struct fmt_log_record put_back;
    struct fmt_value_head decimal_back;
    struct fmt_inner_cell cell_back;
    struct fmt_posting_head posting_back;
    CN_CHECK(fmt_tree_ref_decode(&input, &ref_back) && ref_back.root.page_id == past &&
             ref_back.root.write_gen == past + 1 && ref_back.n_pages == past + 2 && ref_back.n_entries == past + 3);
    CN_CHECK(fmt_freed_row_decode(&input, &run_back) && run_back.start_page == past && run_back.n_pages == 1 &&
             run_back.write_gen == past + 4);
    CN_CHECK(fmt_log_record_decode(&input, &put_back) && put_back.value_len == FMT_BATCH_PAYLOAD_MAX - 17 &&
             put_back.key.len == 12);
    CN_CHECK(fmt_value_head_decode(&input, &decimal_back) && decimal_back.count == past);
    CN_CHECK(fmt_inner_cell_decode(&input, &cell_back) && cell_back.rows == past && cell_back.child.page_id == past);
    CN_CHECK(fmt_posting_head_decode(&input, &posting_back) && posting_back.tf == past);
    CN_CHECK(input.p == input.end);
}

CN_TEST(u_fmt_codec_layout)
{
    uint8_t bytes[64] = {0};
    base_wcursor out = {bytes, bytes + sizeof bytes};
    struct fmt_graphs_row graphs = {0x0102030405060708, FMT_GRAPHS_DROPPED, 0x1112131415161718};
    CN_CHECK(fmt_graphs_row_encode(&graphs, &out) && out.p == bytes + FMT_GRAPHS_ROW_BYTES);
    CN_CHECK(bytes[0] == FMT_GRAPHS_DROPPED && bytes[1] == 0x08 && bytes[8] == 0x01 && bytes[9] == 0x18 &&
             bytes[16] == 0x11);

    out = (base_wcursor){bytes, bytes + sizeof bytes};
    struct fmt_leaf_cell lob_cell = {{pattern, 2}, {pattern, 32}, true};
    CN_CHECK(fmt_leaf_cell_encode(&lob_cell, &out) && bytes[0] == 2 && bytes[2] == 32 && bytes[3] == 0x80);

    out = (base_wcursor){bytes, bytes + sizeof bytes};
    struct fmt_summary prefix = {.min = 0x6162636465666768, .type_mask = FMT_CLASS_STRING, .kind = FMT_SUMMARY_PREFIX};
    CN_CHECK(fmt_summary_encode(&prefix, &out) && out.p == bytes + FMT_SUMMARY_PREFIX_BYTES);
    CN_CHECK(bytes[0] == FMT_SUMMARY_PREFIX && bytes[1] == FMT_CLASS_STRING && memcmp(bytes + 3, "abcdefgh", 8) == 0);

    static const struct {
        struct fmt_summary summary;
        size_t size;
    } summaries[] = {{{.kind = FMT_SUMMARY_NONE}, FMT_SUMMARY_NONE_BYTES},
                     {{.kind = FMT_SUMMARY_INT}, FMT_SUMMARY_INT_BYTES},
                     {{.kind = FMT_SUMMARY_FLOAT}, FMT_SUMMARY_FLOAT_BYTES},
                     {{.kind = FMT_SUMMARY_SIGNATURE}, FMT_SUMMARY_SIGNATURE_BYTES}};
    for (uint32_t i = 0; i < sizeof summaries / sizeof summaries[0]; i++) {
        out = (base_wcursor){bytes, bytes + sizeof bytes};
        CN_CHECK(fmt_summary_encode(&summaries[i].summary, &out) && out.p == bytes + summaries[i].size);
    }

    struct fmt_freed_row lob_row = {.lob = {{1, 0}, 5000, 1, FMT_TAG_STRING, {0}}, .kind = FMT_FREED_LOB};
    struct fmt_status_row status = {1, 2, FMT_STATUS_OUTCOME_ONLY};
    struct fmt_vec_cent_tail tail = {3, 1};
    out = (base_wcursor){bytes, bytes + sizeof bytes};
    CN_CHECK(fmt_freed_row_encode(&lob_row, &out) && out.p == bytes + FMT_FREED_LOB_ROW_BYTES);
    struct fmt_sm_index_entry entry = {{5, 6}, 300};
    out = (base_wcursor){bytes, bytes + sizeof bytes};
    CN_CHECK(fmt_sm_index_entry_encode(&entry, &out) && out.p == bytes + FMT_SM_INDEX_ENTRY_BYTES && bytes[0] == 5 &&
             bytes[8] == 6 && bytes[16] == 0x2C && bytes[17] == 1);
    out = (base_wcursor){bytes, bytes + sizeof bytes};
    CN_CHECK(fmt_status_row_encode(&status, &out) && out.p == bytes + FMT_STATUS_ROW_BYTES);
    CN_CHECK(bytes[16] == FMT_STATUS_OUTCOME_ONLY);
    out = (base_wcursor){bytes, bytes + sizeof bytes};
    CN_CHECK(fmt_vec_cent_tail_encode(&tail, &out) && out.p == bytes + FMT_VEC_CENT_TAIL_BYTES);

    // The range end of the drain row is every byte before the trailing horizon.
    static const uint8_t drain[11] = {0xAA, 0xBB, 0xCC, 1, 0, 0, 0, 0, 0, 0, 0};
    base_cursor input = {drain, drain + sizeof drain};
    struct fmt_drain_row row;
    CN_CHECK(fmt_drain_row_decode(&input, &row) && row.range_end.len == 3 && row.range_end.ptr == drain);
    CN_CHECK(row.horizon == 1 && input.p == input.end);
}

/* Decoding bytes that break a rule fails and leaves the cursor unchanged. */
static bool decode_fails(bool (*decode)(base_cursor *input, void *out), const uint8_t *bytes, size_t len)
{
    uint64_t value[16];
    base_cursor input = {bytes, bytes + len};
    return !decode(&input, value) && input.p == bytes;
}

static bool lob_decode(base_cursor *input, void *out)
{
    return fmt_lob_decode(input, out);
}

static bool tree_ref_decode(base_cursor *input, void *out)
{
    return fmt_tree_ref_decode(input, out);
}

static bool inner_cell_decode(base_cursor *input, void *out)
{
    return fmt_inner_cell_decode(input, out);
}

static bool leaf_cell_decode(base_cursor *input, void *out)
{
    return fmt_leaf_cell_decode(input, out);
}

static bool summary_decode(base_cursor *input, void *out)
{
    return fmt_summary_decode(input, out);
}

static bool log_record_decode(base_cursor *input, void *out)
{
    return fmt_log_record_decode(input, out);
}

static bool value_head_decode(base_cursor *input, void *out)
{
    return fmt_value_head_decode(input, out);
}

static bool freed_row_decode(base_cursor *input, void *out)
{
    return fmt_freed_row_decode(input, out);
}

static bool sm_leaf_hdr_decode(base_cursor *input, void *out)
{
    return fmt_sm_leaf_hdr_decode(input, out);
}

static bool sm_index_entry_decode(base_cursor *input, void *out)
{
    return fmt_sm_index_entry_decode(input, out);
}

static bool graphs_row_decode(base_cursor *input, void *out)
{
    return fmt_graphs_row_decode(input, out);
}

static bool status_row_decode(base_cursor *input, void *out)
{
    return fmt_status_row_decode(input, out);
}

static bool drain_row_decode(base_cursor *input, void *out)
{
    return fmt_drain_row_decode(input, out);
}

static bool vec_cent_tail_decode(base_cursor *input, void *out)
{
    return fmt_vec_cent_tail_decode(input, out);
}

/* Each case breaks one rule, so both its encoding and its bytes, written field by field, are refused. */
static bool tree_ref_refused(const struct fmt_tree_ref *ref)
{
    uint8_t bytes[40] = {0};
    base_wcursor fields = {bytes, bytes + sizeof bytes};
    bool ok = base_wr_u64le(&fields, ref->root.page_id) && base_wr_u64le(&fields, ref->root.write_gen) &&
              base_wr_u8(&fields, ref->height) && base_wr_u8(&fields, ref->leaf_kind) &&
              base_wr_u8(&fields, ref->arity) && base_wr_u8(&fields, ref->flags) &&
              base_wr_u8(&fields, ref->key_cols) && base_wr_u8(&fields, 0) && base_wr_u16le(&fields, 0) &&
              base_wr_u64le(&fields, ref->n_pages) && base_wr_u64le(&fields, ref->n_entries);
    uint8_t written[40];
    base_wcursor out = {written, written + sizeof written};
    return ok && !fmt_tree_ref_encode(ref, &out) && out.p == written &&
           decode_fails(tree_ref_decode, bytes, sizeof bytes);
}

/* Each case breaks one rule, so both its encoding and its bytes are refused. */
static bool lob_refused(const struct fmt_lob *lob)
{
    uint8_t bytes[32] = {0};
    base_wcursor fields = {bytes, bytes + sizeof bytes};
    bool ok = base_wr_u64le(&fields, lob->root.page_id) && base_wr_u64le(&fields, lob->root.write_gen) &&
              base_wr_u64le(&fields, lob->len) && base_wr_u8(&fields, lob->depth) &&
              base_wr_u8(&fields, lob->inner_tag);
    base_wcursor out = {bytes, bytes + sizeof bytes};
    return ok && !fmt_lob_encode(lob, &out) && out.p == bytes && decode_fails(lob_decode, bytes, sizeof bytes);
}

static bool record_refused(const struct fmt_log_record *record, const uint8_t *bytes, size_t len)
{
    uint8_t written[64];
    base_wcursor out = {written, written + sizeof written};
    return !fmt_log_record_encode(record, &out) && out.p == written && decode_fails(log_record_decode, bytes, len);
}

static bool freed_run_refused(uint64_t start_page, uint64_t n_pages)
{
    uint8_t bytes[FMT_FREED_RUN_ROW_BYTES] = {FMT_FREED_RUN};
    base_wcursor fields = {bytes + 9, bytes + sizeof bytes};
    bool ok = base_wr_u64le(&fields, start_page) && base_wr_u64le(&fields, n_pages);
    struct fmt_freed_row row = {.start_page = start_page, .n_pages = n_pages, .kind = FMT_FREED_RUN};
    uint8_t written[FMT_FREED_RUN_ROW_BYTES];
    base_wcursor out = {written, written + sizeof written};
    return ok && !fmt_freed_row_encode(&row, &out) && decode_fails(freed_row_decode, bytes, sizeof bytes);
}

CN_TEST(u_fmt_field_rules)
{
    // A database large value holds at least 1,000 bytes and has a root past page 0; its depth is the one its length
    // needs; its content tag is one whose value can pass 1,000 bytes, so never null, unbound, a fixed-size value or a
    // large-value reference.
    static const struct fmt_lob bad_lobs[] = {
        {{1, 0}, 4064, 1, FMT_TAG_BYTES, {0}},       {{1, 0}, 4065, 0, FMT_TAG_BYTES, {0}},
        {{1, 0}, UINT64_MAX, 8, FMT_TAG_BYTES, {0}}, {{1, 0}, 1000, 0, FMT_TAG_LOB_REF, {0}},
        {{1, 0}, 1000, 0, FMT_TAG_RDF_TRIPLE, {0}},  {{1, 0}, 1000, 0, FMT_TAG_MERGE_SUM + 1, {0}},
        {{1, 0}, 0, 0, FMT_TAG_BYTES, {0}},          {{0, 9}, 1000, 0, FMT_TAG_BYTES, {0}},
        {{1, 0}, 1000, 0, FMT_TAG_NULL, {0}},        {{1, 0}, 1000, 0, FMT_TAG_UNBOUND, {0}},
        {{1, 0}, 4000, 0, FMT_TAG_INTEGER, {0}},     {{1, 0}, 4000, 0, FMT_TAG_PROPERTY, {0}},
        {{1, 0}, 999, 0, FMT_TAG_BYTES, {0}}};
    for (uint32_t i = 0; i < sizeof bad_lobs / sizeof bad_lobs[0]; i++) CN_CHECK(lob_refused(&bad_lobs[i]));
    static const uint8_t large_tags[] = {FMT_TAG_STRING, FMT_TAG_BYTES,   FMT_TAG_LIST, FMT_TAG_MAP,
                                         FMT_TAG_PATH,   FMT_TAG_DECIMAL, FMT_TAG_IRI,  FMT_TAG_RDF_LITERAL,
                                         FMT_TAG_VECTOR, FMT_TAG_SET};
    for (uint32_t i = 0; i < sizeof large_tags; i++)
        CN_CHECK(!lob_refused(&(struct fmt_lob){{1, 0}, 1000, 0, large_tags[i], {0}}));
    // The 6 pad bytes are 0.
    uint8_t padded[32] = {1};
    padded[16] = 0xE8;
    padded[17] = 0x03;
    padded[25] = FMT_TAG_BYTES;
    base_cursor padded_in = {padded, padded + sizeof padded};
    struct fmt_lob padded_lob;
    CN_CHECK(fmt_lob_decode(&padded_in, &padded_lob));
    padded[31] = 1;
    CN_CHECK(decode_fails(lob_decode, padded, sizeof padded));
    // A freed large value shrinks from its end, below 1,000 bytes too, and keeps its index pages: a KS_FREED row takes
    // any depth from the one its length needs up to 7, the depth of the largest length.
    static const struct {
        uint64_t len;
        uint8_t depth;
        bool valid;
    } freed_lobs[] = {{3000, 1, true},       {3000, 7, true},  {500, 1, true},
                      {UINT64_MAX, 7, true}, {3000, 8, false}, {5000, 0, false}};
    for (uint32_t i = 0; i < sizeof freed_lobs / sizeof freed_lobs[0]; i++) {
        struct fmt_freed_row row = {.lob = {{1, 0}, freed_lobs[i].len, freed_lobs[i].depth, FMT_TAG_BYTES, {0}},
                                    .kind = FMT_FREED_LOB};
        uint8_t written[FMT_FREED_LOB_ROW_BYTES];
        base_wcursor out = {written, written + sizeof written};
        uint8_t raw[FMT_FREED_LOB_ROW_BYTES] = {FMT_FREED_LOB};
        base_wcursor fields = {raw + 9, raw + sizeof raw};
        CN_CHECK(base_wr_u64le(&fields, 1) && base_wr_u64le(&fields, 0) && base_wr_u64le(&fields, freed_lobs[i].len) &&
                 base_wr_u8(&fields, freed_lobs[i].depth) && base_wr_u8(&fields, FMT_TAG_BYTES));
        CN_CHECK(fmt_freed_row_encode(&row, &out) == freed_lobs[i].valid);
        CN_CHECK(decode_fails(freed_row_decode, raw, sizeof raw) != freed_lobs[i].valid);
    }
    // Every other large value: exact depth.
    CN_CHECK(lob_refused(&(struct fmt_lob){{1, 0}, 3000, 1, FMT_TAG_BYTES, {0}}));
    // Tree reference pad bytes are 0.
    uint8_t tree_bytes[40];
    base_wcursor tree_out = {tree_bytes, tree_bytes + sizeof tree_bytes};
    CN_CHECK(
        fmt_tree_ref_encode(&(struct fmt_tree_ref){{3, 4}, 2, FMT_PAGE_LEAF_PACKED, 3, 0, 1, {0}, 5, 6}, &tree_out));
    CN_CHECK(!decode_fails(tree_ref_decode, tree_bytes, sizeof tree_bytes));
    tree_bytes[23] = 1;
    CN_CHECK(decode_fails(tree_ref_decode, tree_bytes, sizeof tree_bytes));
    // A tree reference either names no tree and is all zero, or names a slotted or packed tree of height 1 to 35 with
    // no flag set. A slotted tree has no columns, and a packed one has 1 <= key_cols <= arity.
    static const struct fmt_tree_ref bad_refs[] = {
        {{3, 4}, 2, FMT_PAGE_INNER, 0, 0, 0, {0}, 5, 6},
        {{3, 4}, 2, FMT_PAGE_INNER, 2, 0, 1, {0}, 5, 6},
        {{3, 4}, 2, FMT_PAGE_LEAF_SLOTTED, 0, 1, 0, {0}, 5, 6},
        {{3, 4}, 0, FMT_PAGE_LEAF_SLOTTED, 0, 0, 0, {0}, 5, 6},
        {{3, 4}, FMT_TREE_HEIGHT_MAX + 1, FMT_PAGE_LEAF_SLOTTED, 0, 0, 0, {0}, 5, 6},
        {{3, 4}, 2, FMT_PAGE_LEAF_SLOTTED, 1, 0, 1, {0}, 5, 6},
        {{3, 4}, 2, FMT_PAGE_LEAF_SLOTTED, 0, 0, 1, {0}, 5, 6},
        {{3, 4}, 2, FMT_PAGE_LEAF_PACKED, 3, 0, 0, {0}, 5, 6},
        {{0, 4}, 0, 0, 0, 0, 0, {0}, 0, 0},
        {{0, 0}, 0, 0, 0, 0, 0, {0}, 0, 1},
        {{0, 0}, 1, FMT_PAGE_LEAF_SLOTTED, 0, 0, 0, {0}, 0, 0},
    };
    for (uint32_t i = 0; i < sizeof bad_refs / sizeof bad_refs[0]; i++) {
        if (!tree_ref_refused(&bad_refs[i])) printf("  tree reference %u\n", i);
        CN_CHECK(tree_ref_refused(&bad_refs[i]));
    }
    CN_CHECK(!tree_ref_refused(&(struct fmt_tree_ref){
        {3, 4}, FMT_TREE_HEIGHT_MAX, FMT_PAGE_LEAF_PACKED, FMT_ARITY_MAX, 0, FMT_ARITY_MAX, {0}, 5, 6}));
    CN_CHECK(!tree_ref_refused(&(struct fmt_tree_ref){{3, 4}, 1, FMT_PAGE_LEAF_SLOTTED, 0, 0, 0, {0}, 0, 0}));
    CN_CHECK(!tree_ref_refused(&(struct fmt_tree_ref){0}));

    // A large-value cell holds 32 bytes, or 33 with the delta flag byte.
    uint8_t lob_cell[40] = {0, 0, 31, 0x80};
    CN_CHECK(decode_fails(leaf_cell_decode, lob_cell, sizeof lob_cell));
    lob_cell[2] = 34;
    CN_CHECK(decode_fails(leaf_cell_decode, lob_cell, sizeof lob_cell));
    uint8_t written[64];
    base_wcursor out = {written, written + sizeof written};
    struct fmt_leaf_cell short_lob = {{pattern, 0}, {pattern, 31}, true};
    CN_CHECK(!fmt_leaf_cell_encode(&short_lob, &out) && out.p == written);

    // The sign of a decimal is 0 or 1, and its scale is never INT64_MIN.
    uint8_t decimal[16] = {FMT_TAG_DECIMAL, 2};
    CN_CHECK(decode_fails(value_head_decode, decimal, sizeof decimal));
    decimal[1] = 0;
    decimal[9] = 0x80;
    CN_CHECK(decode_fails(value_head_decode, decimal, sizeof decimal));
    struct fmt_value_head head = {{decimal + 1, 9}, .tag = FMT_TAG_DECIMAL};
    CN_CHECK(!fmt_value_head_encode(&head, &out) && out.p == written);
    decimal[9] = 0x7F;
    CN_CHECK(fmt_value_head_encode(&head, &out));

    // Sequence ids are 1 to 11, keys are at least the 2-byte keyspace tag, and a PUT value is no larger than a batch.
    static const uint8_t seq_zero[FMT_SEQ_RECORD_BYTES] = {FMT_REC_SEQ, 0};
    static const uint8_t seq_twelve[FMT_SEQ_RECORD_BYTES] = {FMT_REC_SEQ, 12};
    CN_CHECK(record_refused(&(struct fmt_log_record){.type = FMT_REC_SEQ}, seq_zero, sizeof seq_zero));
    CN_CHECK(record_refused(&(struct fmt_log_record){.type = FMT_REC_SEQ, .seq = 12}, seq_twelve, sizeof seq_twelve));
    static const uint8_t empty_key[4] = {FMT_REC_PUT, 0, 0};
    static const uint8_t short_key[4] = {FMT_REC_DEL, 1, 0x01};
    CN_CHECK(record_refused(&(struct fmt_log_record){.type = FMT_REC_PUT, .key = {pattern, 0}}, empty_key, 4));
    CN_CHECK(record_refused(&(struct fmt_log_record){.type = FMT_REC_DEL, .key = {pattern, 1}}, short_key, 4));
    // A whole PUT record fits in a batch. With a 2-byte key, a value_len of 1,038,314 (LEB128 EA AF 3F) is one byte too
    // many.
    static const uint8_t big_put[8] = {FMT_REC_PUT, 2, 1, 1, 0xEA, 0xAF, 0x3F};
    struct fmt_log_record big_value = {
        .type = FMT_REC_PUT, .key = {pattern, 2}, .value_len = FMT_BATCH_PAYLOAD_MAX - 6};
    CN_CHECK(record_refused(&big_value, big_put, sizeof big_put));
    // A PUT holds a whole value encoding, so at least its tag byte.
    static const uint8_t empty_put[5] = {FMT_REC_PUT, 2, 1, 1, 0};
    CN_CHECK(record_refused(&(struct fmt_log_record){.type = FMT_REC_PUT, .key = {pattern, 2}}, empty_put, 5));
    uint8_t fits_put[8] = {FMT_REC_PUT, 2, 1, 1, 0xE9, 0xAF, 0x3F};
    base_cursor input = {fits_put, fits_put + 7};
    struct fmt_log_record record;
    CN_CHECK(fmt_log_record_decode(&input, &record) && record.value_len == FMT_BATCH_PAYLOAD_MAX - 7);

    // Unknown KS_GRAPHS and KS_STATUS flag bits.
    uint8_t graphs[FMT_GRAPHS_ROW_BYTES] = {4};
    CN_CHECK(decode_fails(graphs_row_decode, graphs, sizeof graphs));
    uint8_t status[FMT_STATUS_ROW_BYTES] = {0};
    status[16] = 2;
    CN_CHECK(decode_fails(status_row_decode, status, sizeof status));
    out = (base_wcursor){written, written + sizeof written};
    struct fmt_graphs_row graphs_row = {1, 4, 1};
    struct fmt_status_row status_row = {1, 2, 2};
    CN_CHECK(!fmt_graphs_row_encode(&graphs_row, &out) && !fmt_status_row_encode(&status_row, &out) &&
             out.p == written);

    // Bits 12 to 15 of a summary's type_mask name no class, in the min/max kinds and in the prefix kind.
    for (uint8_t kind = FMT_SUMMARY_INT; kind <= FMT_SUMMARY_PREFIX; kind++) {
        uint8_t summary[FMT_SUMMARY_FLOAT_BYTES] = {kind, 0x00, 0x10};
        CN_CHECK(decode_fails(summary_decode, summary, sizeof summary));
        summary[2] = 0x0F;
        CN_CHECK(!decode_fails(summary_decode, summary, sizeof summary));
        out = (base_wcursor){written, written + sizeof written};
        struct fmt_summary wide = {.type_mask = 0x1000, .kind = kind};
        CN_CHECK(!fmt_summary_encode(&wide, &out) && out.p == written);
    }

    // A freed run holds at least one page and lies inside one SM_LEAF, after the root area and below the size of the
    // largest file.
    const uint64_t first_page = FMT_LOG_RUN_OFFSET / FMT_PAGE_SIZE;
    CN_CHECK(freed_run_refused(leaf_pages, 0) && freed_run_refused(leaf_pages - 1, 2) &&
             freed_run_refused(leaf_pages, leaf_pages + 1));
    CN_CHECK(!freed_run_refused(leaf_pages - 1, 1) && !freed_run_refused(leaf_pages, leaf_pages));
    CN_CHECK(freed_run_refused(0, 1) && freed_run_refused(first_page - 1, 1) && !freed_run_refused(first_page, 1));
    CN_CHECK(freed_run_refused(FMT_SM_PAGES_MAX, 1) && freed_run_refused(UINT64_MAX - 15, 16) &&
             !freed_run_refused(FMT_SM_PAGES_MAX - 1, 1));

    // The range end of a KS_DRAIN row is a key of at most 524 bytes, before the 8-byte horizon.
    static uint8_t drain[FMT_LEAF_KEY_MAX + 1 + sizeof(uint64_t)];
    struct fmt_drain_row drain_row = {{pattern, FMT_LEAF_KEY_MAX}, 7};
    base_wcursor drain_out = {drain, drain + sizeof drain};
    CN_CHECK(fmt_drain_row_encode(&drain_row, &drain_out));
    CN_CHECK(!decode_fails(drain_row_decode, drain, sizeof drain - 1) && decode_fails(drain_row_decode, drain, 7));
    CN_CHECK(decode_fails(drain_row_decode, drain, sizeof drain));
    drain_row.range_end.len = FMT_LEAF_KEY_MAX + 1;
    drain_out = (base_wcursor){drain, drain + sizeof drain};
    CN_CHECK(!fmt_drain_row_encode(&drain_row, &drain_out) && drain_out.p == drain);

    // A KS_VEC_CENT flags byte names NO_SPLIT only.
    uint8_t cent[FMT_VEC_CENT_TAIL_BYTES] = {0};
    cent[8] = FMT_VEC_CENT_NO_SPLIT;
    CN_CHECK(!decode_fails(vec_cent_tail_decode, cent, sizeof cent));
    cent[8] = 2;
    CN_CHECK(decode_fails(vec_cent_tail_decode, cent, sizeof cent));
    out = (base_wcursor){written, written + sizeof written};
    CN_CHECK(!fmt_vec_cent_tail_encode(&(struct fmt_vec_cent_tail){1, 2}, &out) && out.p == written);

    // The head of a large-value reference holds a structurally valid fmt_lob. A temp one may be short or start at page
    // 0.
    uint8_t lob_head[33] = {FMT_TAG_LOB_REF};
    memcpy(lob_head + 1, lob_5000, 32);
    CN_CHECK(!decode_fails(value_head_decode, lob_head, sizeof lob_head));
    lob_head[25] = 0;
    CN_CHECK(decode_fails(value_head_decode, lob_head, sizeof lob_head));
    out = (base_wcursor){written, written + sizeof written};
    CN_CHECK(!fmt_value_head_encode(&(struct fmt_value_head){{lob_head + 1, 32}, .tag = FMT_TAG_LOB_REF}, &out) &&
             out.p == written);
    lob_head[17] = 0xE7;
    lob_head[18] = 0x03;
    lob_head[1] = 0;
    CN_CHECK(!decode_fails(value_head_decode, lob_head, sizeof lob_head));
    lob_head[17] = 0;
    lob_head[18] = 0;
    CN_CHECK(decode_fails(value_head_decode, lob_head, sizeof lob_head));

    // The summary of an inner cell is exactly one summary: kind 0 alone for none, never 0 bytes, and nothing after a
    // known kind.
    static const struct {
        uint8_t summary[24];
        uint8_t len;
        bool valid;
    } summaries[] = {
        {{0}, 0, false},
        {{FMT_SUMMARY_NONE}, 1, true},
        {{FMT_SUMMARY_NONE}, 2, false},
        {{FMT_SUMMARY_INT, FMT_CLASS_INTEGER}, FMT_SUMMARY_INT_BYTES, true},
        {{FMT_SUMMARY_INT, FMT_CLASS_INTEGER}, FMT_SUMMARY_INT_BYTES + 1, false},
        {{FMT_SUMMARY_INT, 0x00, 0x10}, FMT_SUMMARY_INT_BYTES, false},
        {{FMT_SUMMARY_SIGNATURE + 1, 1, 2}, 5, true},
    };
    for (uint32_t i = 0; i < sizeof summaries / sizeof summaries[0]; i++) {
        uint8_t cell[4 + 16 + 8 + 24] = {0, 0, summaries[i].len};
        memcpy(cell + 28, summaries[i].summary, summaries[i].len);
        if (decode_fails(inner_cell_decode, cell, 28u + summaries[i].len) == summaries[i].valid)
            printf("  summary %u\n", i);
        CN_CHECK(decode_fails(inner_cell_decode, cell, 28u + summaries[i].len) != summaries[i].valid);
        struct fmt_inner_cell inner = {.key = {pattern, 0}, .summary = {summaries[i].summary, summaries[i].len}};
        out = (base_wcursor){written, written + sizeof written};
        CN_CHECK(fmt_inner_cell_encode(&inner, &out) == summaries[i].valid);
    }
}

CN_TEST(u_fmt_codec_rules)
{
    static uint8_t bytes[BUFFER_BYTES];
    static const uint8_t zero[64] = {0};

    uint8_t lob[32] = {0};
    lob[24] = FMT_LOB_DEPTH_MAX + 1;
    CN_CHECK(decode_fails(lob_decode, lob, sizeof lob));
    base_wcursor out = {bytes, bytes + BUFFER_BYTES};
    struct fmt_lob deep = {.depth = FMT_LOB_DEPTH_MAX + 1};
    CN_CHECK(!fmt_lob_encode(&deep, &out) && out.p == bytes);

    // A packed tree of 7 columns, then one with more key columns than columns.
    uint8_t ref[40] = {1, [16] = 2, FMT_PAGE_LEAF_PACKED, FMT_ARITY_MAX, 0, 1};
    CN_CHECK(!decode_fails(tree_ref_decode, ref, sizeof ref));
    ref[18] = FMT_ARITY_MAX + 1;
    CN_CHECK(decode_fails(tree_ref_decode, ref, sizeof ref));
    ref[18] = 2;
    ref[20] = 3;
    CN_CHECK(decode_fails(tree_ref_decode, ref, sizeof ref));

    // Inner cell key_len 525 with a kind-0 summary, then a 41-byte summary of an unknown kind, with every byte present.
    static uint8_t inner[4 + 16 + 8 + FMT_INNER_KEY_MAX + 1 + 1] = {0x0D, 0x02, 1};
    CN_CHECK(decode_fails(inner_cell_decode, inner, sizeof inner));
    inner[0] = 0x0C;
    CN_CHECK(!decode_fails(inner_cell_decode, inner, sizeof inner - 1));
    static uint8_t inner_summary[4 + 16 + 8 + FMT_INNER_SUMMARY_MAX + 1] = {0, 0, 41, 0,
                                                                            [28] = FMT_SUMMARY_SIGNATURE + 1};
    CN_CHECK(decode_fails(inner_cell_decode, inner_summary, sizeof inner_summary));
    inner_summary[2] = 40;
    CN_CHECK(!decode_fails(inner_cell_decode, inner_summary, sizeof inner_summary - 1));
    struct fmt_inner_cell long_key = {.key = {pattern, FMT_INNER_KEY_MAX + 1}, .summary = {no_summary, 1}};
    CN_CHECK(!fmt_inner_cell_encode(&long_key, &out) && out.p == bytes);
    static const uint8_t long_summary[FMT_INNER_SUMMARY_MAX + 1] = {FMT_SUMMARY_SIGNATURE + 1};
    struct fmt_inner_cell wide = {.key = {pattern, 0}, .summary = {long_summary, sizeof long_summary}};
    CN_CHECK(!fmt_inner_cell_encode(&wide, &out) && out.p == bytes);

    // Leaf cell key_len 525 with every byte present, both ways.
    static uint8_t leaf_key[4 + FMT_LEAF_KEY_MAX + 1] = {0x0D, 0x02};
    CN_CHECK(decode_fails(leaf_cell_decode, leaf_key, sizeof leaf_key));
    leaf_key[0] = 0x0C;
    CN_CHECK(!decode_fails(leaf_cell_decode, leaf_key, sizeof leaf_key - 1));
    struct fmt_leaf_cell long_leaf_key = {.key = {pattern, FMT_LEAF_KEY_MAX + 1}, .value = {pattern, 0}};
    CN_CHECK(!fmt_leaf_cell_encode(&long_leaf_key, &out) && out.p == bytes);

    // A leaf value of 1,002 bytes, with and without the large-value flag.
    static uint8_t leaf[1100] = {0, 0, 0xEA, 0x03};
    CN_CHECK(decode_fails(leaf_cell_decode, leaf, sizeof leaf));
    leaf[3] = 0x83;
    CN_CHECK(decode_fails(leaf_cell_decode, leaf, sizeof leaf));
    struct fmt_leaf_cell long_value = {.value = {pattern, FMT_INLINE_VALUE_MAX + 2}};
    CN_CHECK(!fmt_leaf_cell_encode(&long_value, &out) && out.p == bytes);

    uint8_t float_summary[FMT_SUMMARY_FLOAT_BYTES] = {FMT_SUMMARY_FLOAT};
    float_summary[19] = 2;
    CN_CHECK(decode_fails(summary_decode, float_summary, sizeof float_summary));
    // Unknown kind, read as kind, never written.
    uint8_t unknown_kind[4] = {9, 1, 2, 3};
    base_cursor input = {unknown_kind, unknown_kind + sizeof unknown_kind};
    struct fmt_summary summary;
    CN_CHECK(fmt_summary_decode(&input, &summary) && summary.kind == 9 && input.p == unknown_kind + 1);
    CN_CHECK(!fmt_summary_encode(&summary, &out) && out.p == bytes);

    // Log records: a key of 513 bytes, then unknown types.
    static uint8_t long_key_record[600] = {FMT_REC_DEL, 0x81, 0x04};
    CN_CHECK(decode_fails(log_record_decode, long_key_record, sizeof long_key_record));
    uint8_t unknown_record[8] = {0x07};
    CN_CHECK(decode_fails(log_record_decode, unknown_record, sizeof unknown_record));
    unknown_record[0] = 0xFF;
    CN_CHECK(decode_fails(log_record_decode, unknown_record, sizeof unknown_record));
    struct fmt_log_record long_put = {.key = {pattern, FMT_KEY_MAX + 1}, .type = FMT_REC_PUT};
    CN_CHECK(!fmt_log_record_encode(&long_put, &out) && out.p == bytes);

    // Value heads: the RDF triple term, tags past the table, vector element types 0 and 5, and a wrong fixed length.
    uint8_t head[16] = {FMT_TAG_RDF_TRIPLE};
    CN_CHECK(decode_fails(value_head_decode, head, sizeof head));
    head[0] = FMT_TAG_OBJECT_PATH + 1;
    CN_CHECK(decode_fails(value_head_decode, head, sizeof head));
    head[0] = FMT_TAG_VECTOR;
    CN_CHECK(decode_fails(value_head_decode, head, sizeof head));
    head[1] = FMT_VEC_I8 + 1;
    CN_CHECK(decode_fails(value_head_decode, head, sizeof head));
    struct fmt_value_head short_fixed = {{pattern, 7}, .tag = FMT_TAG_INTEGER};
    struct fmt_value_head triple = {.tag = FMT_TAG_RDF_TRIPLE};
    CN_CHECK(!fmt_value_head_encode(&short_fixed, &out) && !fmt_value_head_encode(&triple, &out) && out.p == bytes);

    uint8_t freed[40] = {2};
    CN_CHECK(decode_fails(freed_row_decode, freed, sizeof freed));
    struct fmt_freed_row bad_kind = {.kind = 2};
    CN_CHECK(!fmt_freed_row_encode(&bad_kind, &out) && out.p == bytes);

    uint8_t sm_leaf[FMT_SM_LEAF_HDR_BYTES] = {0};
    sm_leaf[31] = 1;
    CN_CHECK(decode_fails(sm_leaf_hdr_decode, sm_leaf, sizeof sm_leaf));
    CN_CHECK(!decode_fails(sm_leaf_hdr_decode, zero, FMT_SM_LEAF_HDR_BYTES));

    // Counts above a leaf's page count, and a free hint without a child.
    static const struct fmt_sm_leaf_hdr bad_leaves[] = {{FMT_SM_LEAF_PAGES + 1, 0}, {0, FMT_SM_LEAF_PAGES + 1}};
    for (uint32_t i = 0; i < 2; i++) {
        uint8_t raw[FMT_SM_LEAF_HDR_BYTES] = {0};
        base_wcursor fields = {raw, raw + sizeof raw};
        CN_CHECK(base_wr_u32le(&fields, bad_leaves[i].free_count) && base_wr_u32le(&fields, bad_leaves[i].first_free));
        CN_CHECK(decode_fails(sm_leaf_hdr_decode, raw, sizeof raw));
        CN_CHECK(!fmt_sm_leaf_hdr_encode(&bad_leaves[i], &out) && out.p == bytes);
    }
    static const struct fmt_sm_index_entry bad_entries[] = {{{7, 1}, FMT_SM_LEAF_PAGES + 1}, {{0, 0}, 1}};
    for (uint32_t i = 0; i < 2; i++) {
        uint8_t raw[FMT_SM_INDEX_ENTRY_BYTES] = {0};
        base_wcursor fields = {raw, raw + sizeof raw};
        CN_CHECK(base_wr_u64le(&fields, bad_entries[i].child.page_id) &&
                 base_wr_u64le(&fields, bad_entries[i].child.write_gen) &&
                 base_wr_u16le(&fields, bad_entries[i].free_hint));
        CN_CHECK(decode_fails(sm_index_entry_decode, raw, sizeof raw));
        CN_CHECK(!fmt_sm_index_entry_encode(&bad_entries[i], &out) && out.p == bytes);
    }
}
