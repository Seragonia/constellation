/* fmt.h: decoded layouts keep the sizes and offsets of their on-disk tables, and the in-memory sizes stated for them.
 */
#include "cn_test.h"
#include "fmt.h"

static_assert(sizeof(fmt_pref) == 16);
static_assert(offsetof(fmt_pref, write_gen) == 8);

static_assert(sizeof(struct fmt_lob) == 32);
static_assert(offsetof(struct fmt_lob, len) == 16);
static_assert(offsetof(struct fmt_lob, depth) == 24);
static_assert(offsetof(struct fmt_lob, inner_tag) == 25);

static_assert(sizeof(struct fmt_tree_ref) == 40);
static_assert(offsetof(struct fmt_tree_ref, height) == 16);
static_assert(offsetof(struct fmt_tree_ref, key_cols) == 20);
static_assert(offsetof(struct fmt_tree_ref, n_pages) == 24);
static_assert(offsetof(struct fmt_tree_ref, n_entries) == 32);

static_assert(sizeof(struct fmt_durable_pin) == 104);
static_assert(offsetof(struct fmt_durable_pin, meta) == 24);
static_assert(offsetof(struct fmt_durable_pin, delta) == 64);

static_assert(sizeof(struct fmt_prologue) == FMT_PROLOGUE_BYTES);
static_assert(offsetof(struct fmt_prologue, format_major) == 8);
static_assert(offsetof(struct fmt_prologue, format_minor) == 12);
static_assert(offsetof(struct fmt_prologue, db_id) == 16);
static_assert(offsetof(struct fmt_prologue, page_size) == 32);
static_assert(offsetof(struct fmt_prologue, feature_incompat) == 36);
static_assert(offsetof(struct fmt_prologue, feature_ro_compat) == 40);
static_assert(offsetof(struct fmt_prologue, feature_compat) == 44);
static_assert(offsetof(struct fmt_prologue, reserved_48) == 48);
static_assert(offsetof(struct fmt_prologue, prologue_crc) == 60);

static_assert(sizeof(struct fmt_root) == 1056);
static_assert(offsetof(struct fmt_root, generation) == 64);
static_assert(offsetof(struct fmt_root, epoch) == 72);
static_assert(offsetof(struct fmt_root, ckpt_csn) == 80);
static_assert(offsetof(struct fmt_root, file_pages) == 88);
static_assert(offsetof(struct fmt_root, catalog_version) == 96);
static_assert(offsetof(struct fmt_root, log_epoch) == 104);
static_assert(offsetof(struct fmt_root, log_start_page) == 112);
static_assert(offsetof(struct fmt_root, log_blocks) == 120);
static_assert(offsetof(struct fmt_root, flags) == 124);
static_assert(offsetof(struct fmt_root, meta) == 128);
static_assert(offsetof(struct fmt_root, delta) == 168);
static_assert(offsetof(struct fmt_root, sm_root) == 208);
static_assert(offsetof(struct fmt_root, sm_height) == 224);
static_assert(offsetof(struct fmt_root, sm_free_pages) == 232);
static_assert(offsetof(struct fmt_root, reserved_240) == 240);
static_assert(offsetof(struct fmt_root, freed_runs) == 272);
static_assert(offsetof(struct fmt_root, txn_id_bound) == 280);
static_assert(offsetof(struct fmt_root, outcome_floor_txn) == 288);
static_assert(offsetof(struct fmt_root, n_pins) == 298);
static_assert(offsetof(struct fmt_root, maint_reserve_pages) == 312);
static_assert(offsetof(struct fmt_root, created_wall_ns) == 320);
static_assert(offsetof(struct fmt_root, written_wall_ns) == 328);
static_assert(offsetof(struct fmt_root, writer_version) == 336);
static_assert(offsetof(struct fmt_root, reserved_368) == 368);
static_assert(offsetof(struct fmt_root, pins) == 624);
static_assert(offsetof(struct fmt_root, floor_hold_csn) == 1040);
static_assert(offsetof(struct fmt_root, corruption_page) == 1048);

static_assert(sizeof(struct fmt_page_hdr) == FMT_PAGE_HDR_BYTES);
static_assert(offsetof(struct fmt_page_hdr, page_type) == 4);
static_assert(offsetof(struct fmt_page_hdr, flags) == 5);
static_assert(offsetof(struct fmt_page_hdr, level) == 6);
static_assert(offsetof(struct fmt_page_hdr, page_id) == 8);
static_assert(offsetof(struct fmt_page_hdr, write_gen) == 16);
static_assert(offsetof(struct fmt_page_hdr, tree_id) == 24);
static_assert(offsetof(struct fmt_page_hdr, n_entries) == 28);
static_assert(offsetof(struct fmt_page_hdr, free_off) == 30);

static_assert(sizeof(struct fmt_log_hdr) == FMT_LOG_HDR_BYTES);
static_assert(offsetof(struct fmt_log_hdr, magic) == 4);
static_assert(offsetof(struct fmt_log_hdr, epoch) == 8);
static_assert(offsetof(struct fmt_log_hdr, block_seq) == 16);
static_assert(offsetof(struct fmt_log_hdr, batch_seq) == 20);
static_assert(offsetof(struct fmt_log_hdr, block_in_batch) == 24);
static_assert(offsetof(struct fmt_log_hdr, blocks_in_batch) == 26);
static_assert(offsetof(struct fmt_log_hdr, flags) == 28);
static_assert(offsetof(struct fmt_log_hdr, payload_len) == 30);
static_assert(offsetof(struct fmt_log_hdr, prev_crc) == 32);
static_assert(offsetof(struct fmt_log_hdr, reserved) == 36);

static_assert(sizeof(struct fmt_value_ref) == 32);
static_assert(sizeof(struct fmt_block) == 10256);
static_assert(sizeof(struct fmt_log_record) == 88);
static_assert(sizeof(struct fmt_value_head) == 40);
static_assert(sizeof(struct fmt_inner_cell) == 56);
static_assert(sizeof(struct fmt_leaf_cell) == 40);

static_assert(FMT_PAGE_HDR_BYTES + FMT_SM_LEAF_HDR_BYTES == FMT_SM_LEAF_BITMAP_OFFSET);
static_assert(FMT_SUMMARY_INT_BYTES == 1 + 2 + 8 + 8 && FMT_SUMMARY_FLOAT_BYTES == FMT_SUMMARY_INT_BYTES + 1);
static_assert(FMT_SUMMARY_PREFIX_BYTES == 1 + 2 + 8 + 8 && FMT_SUMMARY_SIGNATURE_BYTES == 1 + 8);
static_assert(FMT_SUMMARY_FLOAT_BYTES <= FMT_INNER_SUMMARY_MAX);
static_assert(FMT_NODE_ROW_BYTES == 2 * 8 && FMT_VEC_OWNER_ROW_BYTES == 2 * 8);
static_assert(FMT_GRAPHS_ROW_BYTES == 1 + 8 + 8 && FMT_VEC_CENT_TAIL_BYTES == 8 + 1);
static_assert(FMT_STATUS_ROW_BYTES == 8 + 8 + 1 && 2 + 8 + FMT_STATUS_ROW_BYTES == 27);
static_assert(FMT_FREED_RUN_ROW_BYTES == 1 + 8 + 8 + 8 && FMT_FREED_LOB_ROW_BYTES == 1 + 8 + sizeof(struct fmt_lob));
static_assert(FMT_SM_INDEX_ENTRY_BYTES == sizeof(fmt_pref) + 2 &&
              FMT_SM_INDEX_ENTRIES == (FMT_PAGE_SIZE - FMT_PAGE_HDR_BYTES) / FMT_SM_INDEX_ENTRY_BYTES);
static_assert(FMT_SM_PAGES_MAX ==
              (uint64_t)FMT_SM_INDEX_ENTRIES * FMT_SM_INDEX_ENTRIES * FMT_SM_INDEX_ENTRIES * FMT_SM_LEAF_PAGES);

CN_TEST(u_fmt_header)
{
    // The wire constants agree with one another: CELL_MAX is the flag byte + lengths + longest key + inline value.
    CN_CHECK(FMT_CELL_MAX == 4 + FMT_INNER_KEY_MAX + FMT_INLINE_VALUE_MAX + 1);
    CN_CHECK(FMT_INNER_CELL_MAX == 4 + sizeof(fmt_pref) + 8 + FMT_INNER_KEY_MAX + FMT_INNER_SUMMARY_MAX);
    CN_CHECK(FMT_NUM_NEG_INFINITY < FMT_NUM_NEGATIVE && FMT_NUM_NEGATIVE < FMT_NUM_ZERO);
    CN_CHECK(FMT_NUM_ZERO < FMT_NUM_POSITIVE && FMT_NUM_POSITIVE < FMT_NUM_POS_INFINITY);
    CN_CHECK(FMT_NUM_POS_INFINITY < FMT_NUM_NAN);
    CN_CHECK(FMT_KEY_CUT_PREFIX + 2 + FMT_KEY_HASH_BYTES + FMT_KEY_DISAMB_BYTES <= FMT_KEY_MAX);
}
