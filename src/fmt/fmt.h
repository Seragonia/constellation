/* Layer 1: every byte on disk, as layouts, constants and pure codecs; nothing allocates. */
#ifndef CN_FMT_H
#define CN_FMT_H

#include "base.h"

enum : uint64_t {
    FMT_SLOT_A_OFFSET = 0,
    FMT_SLOT_B_OFFSET = 262144,
    FMT_SLOT_SPAN = 65536,
    FMT_LOG_RUN_OFFSET = 524288,
    FMT_LOG_BYTES_DEFAULT = 8388608,
    FMT_LOG_BYTES_MIN = 262144,
    FMT_LOG_BYTES_MAX = 1073741824,
    FMT_SM_PAGES_MAX = 367416000000,
    FMT_ID_SPACE_MAX = 1ull << 63,
    FMT_EPOCH_MAX = UINT64_MAX - 2,
    FMT_ROOT_MAGIC = 0x0042444C54534E43, /* "CNSTLDB" and a zero byte, read little-endian */
};

enum : uint32_t {
    FMT_PAGE_SIZE = 4096,
    FMT_ROOT_BYTES = 4096,
    FMT_PROLOGUE_BYTES = 64,
    FMT_ROOT_BODY_CRC_OFFSET = 4092,
    FMT_DURABLE_PINS = 4,
    FMT_PAGE_HDR_BYTES = 32,
    FMT_LOG_HDR_BYTES = 40,
    FMT_LOG_MAGIC = 0x474C4E43, /* "CNLG" read little-endian */
    FMT_KEY_MAX = 512,
    FMT_KEY_CUT_PREFIX = 400,
    FMT_KEY_CUT_MARK = 0xFFFF,
    FMT_KEY_HASH_BYTES = 16,
    FMT_KEY_DISAMB_BYTES = 4,
    FMT_VERSION_SUFFIX_BYTES = 12,
    FMT_INNER_KEY_MAX = 524,
    FMT_LEAF_KEY_MAX = 524,
    FMT_INNER_SUMMARY_MAX = 40,
    FMT_INNER_CELL_MAX = 592,
    FMT_INLINE_VALUE_MAX = 1000,
    FMT_CELL_MAX = 1529,
    FMT_CELL_LOB_FLAG = 0x8000,
    FMT_BLOCK_ROWS_MAX = 128,
    FMT_ARITY_MAX = 6,
    FMT_LOB_DEPTH_MAX = 8,
    FMT_SM_LEAF_BITMAP_OFFSET = 64,
    FMT_SM_LEAF_PAGES = (FMT_PAGE_SIZE - FMT_SM_LEAF_BITMAP_OFFSET) * 8,
    FMT_SM_INDEX_ENTRY_BYTES = 18,
    FMT_SM_INDEX_ENTRIES = 225,
    FMT_SM_HEIGHT_MAX = 4,
    FMT_TREE_HEIGHT_MAX = 35,
    FMT_HIST_BUCKETS_MAX = 1024,
    FMT_TXN_BEGIN_BYTES = 17,
    FMT_SEQ_RECORD_BYTES = 19,
    FMT_TXN_COMMIT_BYTES = 29,
    FMT_BATCH_PAYLOAD_MAX = 1038320,
    FMT_SM_LEAF_HDR_BYTES = 32,
    FMT_SUMMARY_NONE_BYTES = 1,
    FMT_SUMMARY_INT_BYTES = 19,
    FMT_SUMMARY_FLOAT_BYTES = 20,
    FMT_SUMMARY_PREFIX_BYTES = 19,
    FMT_SUMMARY_SIGNATURE_BYTES = 9,
    FMT_NODE_ROW_BYTES = 16,
    FMT_GRAPHS_ROW_BYTES = 17,
    FMT_STATUS_ROW_BYTES = 17,
    FMT_FREED_RUN_ROW_BYTES = 25,
    FMT_FREED_LOB_ROW_BYTES = 41,
    FMT_VEC_OWNER_ROW_BYTES = 16,
    FMT_VEC_CENT_TAIL_BYTES = 9,
};

enum fmt_page_type : uint8_t {
    FMT_PAGE_INNER = 3,
    FMT_PAGE_LEAF_SLOTTED = 4,
    FMT_PAGE_LEAF_PACKED = 5,
    FMT_PAGE_LOB_DATA = 7,
    FMT_PAGE_SM_INDEX = 8,
    FMT_PAGE_SM_LEAF = 9,
    FMT_PAGE_TEMP_DATA = 11,
    FMT_PAGE_LOB_INDEX = 12,
    FMT_PAGE_TEMP_INDEX = 13,
};

enum fmt_summary_kind : uint8_t {
    FMT_SUMMARY_NONE = 0,
    FMT_SUMMARY_INT = 1,
    FMT_SUMMARY_FLOAT = 2,
    FMT_SUMMARY_PREFIX = 3,
    FMT_SUMMARY_SIGNATURE = 4,
};

/* Bits of a summary's type_mask, one per value tag class. */
enum : uint16_t {
    FMT_CLASS_BOOLEAN = 1u << 0,
    FMT_CLASS_INTEGER = 1u << 1,
    FMT_CLASS_FLOAT = 1u << 2,
    FMT_CLASS_DECIMAL = 1u << 3,
    FMT_CLASS_STRING = 1u << 4,
    FMT_CLASS_BYTES = 1u << 5,
    FMT_CLASS_LIST = 1u << 6,
    FMT_CLASS_MAP = 1u << 7,
    FMT_CLASS_TEMPORAL = 1u << 8,
    FMT_CLASS_RDF_TERM = 1u << 9,
    FMT_CLASS_VECTOR = 1u << 10,
    FMT_CLASS_OTHER = 1u << 11,
};

enum fmt_column_enc : uint8_t { FMT_ENC_CONST = 0, FMT_ENC_FOR = 1, FMT_ENC_DFOR = 2, FMT_ENC_RLE = 3 };

enum fmt_vector_enc : uint8_t {
    FMT_VENC_INT_FOR = 1,
    FMT_VENC_F64_RAW = 2,
    FMT_VENC_BOOL_BITS = 3,
    FMT_VENC_FIXED = 4,
    FMT_VENC_VAR = 5,
    FMT_VENC_DICT = 6,
};

enum fmt_freed_kind : uint8_t { FMT_FREED_RUN = 0, FMT_FREED_LOB = 1 };

enum fmt_record_type : uint8_t {
    FMT_REC_END = 0x00,
    FMT_REC_TXN_BEGIN = 0x01,
    FMT_REC_PUT = 0x02,
    FMT_REC_DEL = 0x03,
    FMT_REC_SEQ = 0x04,
    FMT_REC_TXN_COMMIT = 0x05,
    FMT_REC_ADD = 0x06,
};

enum fmt_keyspace : uint16_t {
    FMT_KS_NODE = 0x0101,
    FMT_KS_NPROP = 0x0102,
    FMT_KS_OUT = 0x0103,
    FMT_KS_IN = 0x0104,
    FMT_KS_EPROP = 0x0105,
    FMT_KS_KEY = 0x0106,
    FMT_KS_PMETA = 0x0107,
    FMT_KS_USERID = 0x0108,
    FMT_KS_FKEY = 0x0109,
    FMT_KS_LABEL = 0x010A,
    FMT_KS_RTYPE = 0x010B,
    FMT_KS_SPOG = 0x0201,
    FMT_KS_POSG = 0x0202,
    FMT_KS_OSPG = 0x0203,
    FMT_KS_GSPO = 0x0204,
    FMT_KS_GRAPHS = 0x0205,
    FMT_KS_TERM2ID = 0x0206,
    FMT_KS_ID2TERM = 0x0207,
    FMT_KS_CATALOG = 0x0301,
    FMT_KS_NAMES = 0x0302,
    FMT_KS_NAMEID = 0x0303,
    FMT_KS_STATDELTA = 0x0304,
    FMT_KS_HIST = 0x0305,
    FMT_KS_FT_TERM = 0x0401,
    FMT_KS_FT_POST = 0x0402,
    FMT_KS_FT_DOC = 0x0403,
    FMT_KS_FT_OWNER = 0x0404,
    FMT_KS_FT_STAT = 0x0405,
    FMT_KS_VEC_CENT = 0x0411,
    FMT_KS_VEC_LIST = 0x0412,
    FMT_KS_VEC_OWNER = 0x0413,
    FMT_KS_JOB = 0x0501,
    FMT_KS_JOBSTATE = 0x0502,
    FMT_KS_JOBOUT = 0x0503,
    FMT_KS_STATUS = 0x8001,
    FMT_KS_TREEDIR = 0x8002,
    FMT_KS_SEQ = 0x8003,
    FMT_KS_FREED = 0x8004,
    FMT_KS_STAGED = 0x8005,
    FMT_KS_DRAIN = 0x8006,
    FMT_KS_OWNER = 0x8007,
};

enum : uint8_t {
    FMT_GRAPHS_EXPLICIT = 1u << 0,
    FMT_GRAPHS_DROPPED = 1u << 1,
    FMT_STATUS_OUTCOME_ONLY = 1u << 0,
    FMT_VEC_CENT_NO_SPLIT = 1u << 0,
    FMT_OWNER_PUBLISHED = 1,
};

enum fmt_sequence : uint16_t {
    FMT_SEQ_TXN = 1,
    FMT_SEQ_CATALOG = 2,
    FMT_SEQ_NODE = 3,
    FMT_SEQ_REL_ID = 4,
    FMT_SEQ_TERM = 5,
    FMT_SEQ_DOCUMENT = 6,
    FMT_SEQ_VECTOR = 7,
    FMT_SEQ_FT_TERM = 8,
    FMT_SEQ_JOB = 9,
    FMT_SEQ_SET = 10,
    FMT_SEQ_STAGING_OWNER = 11,
};

/* Rank byte of a value in a mixed key position. */
enum fmt_key_rank : uint8_t {
    FMT_RANK_MAP = 0x20,
    FMT_RANK_NODE = 0x21,
    FMT_RANK_RELATIONSHIP = 0x22,
    FMT_RANK_LIST = 0x23,
    FMT_RANK_PATH = 0x24,
    FMT_RANK_DATETIME = 0x25,
    FMT_RANK_LOCAL_DATETIME = 0x26,
    FMT_RANK_DATE = 0x27,
    FMT_RANK_TIME = 0x28,
    FMT_RANK_LOCAL_TIME = 0x29,
    FMT_RANK_DURATION = 0x2A,
    FMT_RANK_STRING = 0x2B,
    FMT_RANK_BOOLEAN = 0x2C,
    FMT_RANK_NUMBER = 0x2D,
    FMT_RANK_NULL = 0x2F,
};

/* Class byte of a number key component. */
enum fmt_number_class : uint8_t {
    FMT_NUM_NEG_INFINITY = 0x10,
    FMT_NUM_NEGATIVE = 0x11,
    FMT_NUM_ZERO = 0x12,
    FMT_NUM_POSITIVE = 0x13,
    FMT_NUM_POS_INFINITY = 0x14,
    FMT_NUM_NAN = 0x15,
};

enum fmt_value_tag : uint8_t {
    FMT_TAG_NULL = 0x00,
    FMT_TAG_FALSE = 0x01,
    FMT_TAG_TRUE = 0x02,
    FMT_TAG_INTEGER = 0x03,
    FMT_TAG_FLOAT = 0x04,
    FMT_TAG_STRING = 0x05,
    FMT_TAG_BYTES = 0x06,
    FMT_TAG_LIST = 0x07,
    FMT_TAG_MAP = 0x08,
    FMT_TAG_NODE = 0x09,
    FMT_TAG_RELATIONSHIP = 0x0A,
    FMT_TAG_PATH = 0x0B,
    FMT_TAG_DATE = 0x0C,
    FMT_TAG_LOCAL_TIME = 0x0D,
    FMT_TAG_TIME = 0x0E,
    FMT_TAG_LOCAL_DATETIME = 0x0F,
    FMT_TAG_DATETIME = 0x10,
    FMT_TAG_DURATION = 0x11,
    FMT_TAG_DECIMAL = 0x12,
    FMT_TAG_IRI = 0x13,
    FMT_TAG_BLANK_NODE = 0x14,
    FMT_TAG_RDF_LITERAL = 0x15,
    FMT_TAG_RDF_TRIPLE = 0x16,
    FMT_TAG_UUID = 0x17,
    FMT_TAG_VECTOR = 0x18,
    FMT_TAG_SET = 0x19,
    FMT_TAG_LOB_REF = 0x1A,
    FMT_TAG_PROPERTY = 0x1B,
    FMT_TAG_UNBOUND = 0x1C,
    FMT_TAG_MERGE_SUM = 0x1D,
    FMT_TAG_VALUE_MAP = 0x1E,
    FMT_TAG_OBJECT_PATH = 0x1F,
};

enum fmt_vector_elem : uint8_t { FMT_VEC_F16 = 1, FMT_VEC_F32 = 2, FMT_VEC_F64 = 3, FMT_VEC_I8 = 4 };

/* Base direction of an RDF literal. */
enum fmt_rdf_direction : uint8_t { FMT_DIR_NONE = 0, FMT_DIR_LTR = 1, FMT_DIR_RTL = 2 };

/* First byte of a delta entry's value. */
enum fmt_delta_flag : uint8_t { FMT_DELTA_VALUE = 0x00, FMT_DELTA_TOMBSTONE = 0x01, FMT_DELTA_INCREMENT = 0x02 };

/* page_id 0 means none. */
typedef struct fmt_pref {
    uint64_t page_id;
    uint64_t write_gen;
} fmt_pref;

struct fmt_lob {
    fmt_pref root;
    uint64_t len;
    uint8_t depth;
    uint8_t inner_tag;
    uint8_t pad[6];
};

struct fmt_tree_ref {
    fmt_pref root;
    uint8_t height;
    uint8_t leaf_kind;
    uint8_t arity;
    uint8_t flags;
    uint8_t key_cols;
    uint8_t pad[3];
    uint64_t n_pages;
    uint64_t n_entries;
};

struct fmt_durable_pin {
    uint64_t job;
    uint64_t epoch;
    uint64_t csn;
    struct fmt_tree_ref meta;
    struct fmt_tree_ref delta;
};

/* Root record bytes 0-63; this layout never changes. */
struct fmt_prologue {
    uint64_t magic;
    uint32_t format_major;
    uint32_t format_minor;
    uint8_t db_id[16];
    uint32_t page_size;
    uint32_t feature_incompat;
    uint32_t feature_ro_compat;
    uint32_t feature_compat;
    uint8_t reserved_48[12];
    uint32_t prologue_crc;
};

/* Root record bytes 0-1,055 decoded; the rest up to body_crc is reserved zero. */
struct fmt_root {
    struct fmt_prologue prologue;
    uint64_t generation;
    uint64_t epoch;
    uint64_t ckpt_csn;
    uint64_t file_pages;
    uint64_t catalog_version;
    uint64_t log_epoch;
    uint64_t log_start_page;
    uint32_t log_blocks;
    uint32_t flags;
    struct fmt_tree_ref meta;
    struct fmt_tree_ref delta;
    fmt_pref sm_root;
    uint8_t sm_height;
    uint8_t sm_height_pad[7];
    uint64_t sm_free_pages;
    uint8_t reserved_240[32];
    uint64_t freed_runs;
    uint64_t txn_id_bound;
    uint64_t outcome_floor_txn;
    uint8_t reserved_296[2];
    uint16_t n_pins;
    uint8_t n_pins_pad[4];
    uint8_t reserved_304[8];
    uint64_t maint_reserve_pages;
    uint64_t created_wall_ns;
    uint64_t written_wall_ns;
    char writer_version[32];
    uint8_t reserved_368[256];
    struct fmt_durable_pin pins[FMT_DURABLE_PINS];
    uint64_t floor_hold_csn;
    uint64_t corruption_page;
};

struct fmt_page_hdr {
    uint32_t crc;
    uint8_t page_type;
    uint8_t flags;
    uint16_t level;
    uint64_t page_id;
    uint64_t write_gen;
    uint32_t tree_id;
    uint16_t n_entries;
    uint16_t free_off;
};

struct fmt_log_hdr {
    uint32_t crc;
    uint32_t magic;
    uint64_t epoch;
    uint32_t block_seq;
    uint32_t batch_seq;
    uint16_t block_in_batch;
    uint16_t blocks_in_batch;
    uint16_t flags;
    uint16_t payload_len;
    uint32_t prev_crc;
    uint32_t reserved;
};

/* One row's value in a packed block: the value-encoding body borrowed from the page (VAR, DICT, FIXED), or scalar
 * when body is empty (INT_FOR integer, F64_RAW bits; BOOL_BITS is the tag alone). A decoded dictionary string
 * carries its one-based block-local code in scalar. */
struct fmt_value_ref {
    cn_slice body;
    uint64_t scalar;
    uint8_t tag;
};

/* A value vector borrowed in its packed form from an already validated block; tag 0 means ordinary value refs.
 * INTEGER and FLOAT: the number. TRUE: a boolean, 0 or 1. DATE: its 8 bytes. STRING: the one-based code of an entry of
 * the block's dictionary, which holds only strings. */
struct fmt_numbers {
    const uint8_t *data;
    const uint8_t *offsets, *entries; /* STRING: the dictionary */
    uint64_t base;
    uint32_t first, count;
    uint16_t n_dict;
    uint8_t width, tag;
};
uint64_t fmt_number_at(const struct fmt_numbers *v, uint32_t row);
/* Row's value as the decoded block would hold it; the entry of a one-based code. */
struct fmt_value_ref fmt_value_at(const struct fmt_numbers *v, uint32_t row);
struct fmt_value_ref fmt_entry_at(const struct fmt_numbers *v, uint32_t code);
/* STRING: the one-based code of text in the dictionary, or zero when absent. */
uint32_t fmt_string_code(const struct fmt_numbers *v, cn_slice text);
void fmt_numbers_read(const struct fmt_numbers *v, uint32_t at, uint32_t n, uint64_t *out);
/* The numbers of the rows at + sel[i]. */
void fmt_numbers_pick(const struct fmt_numbers *v, uint32_t at, const uint16_t *sel, uint32_t n, uint64_t *out);
/* Bit i of mask is set when the number of row at + i, i < n, is within [lo, hi]; the other bits are clear. */
enum : uint32_t { FMT_MASK_WORDS = FMT_BLOCK_ROWS_MAX / 64 };
void fmt_numbers_mask(const struct fmt_numbers *v, uint32_t at, uint32_t n, int64_t lo, int64_t hi,
                      uint64_t mask[FMT_MASK_WORDS]);

/* One decoded packed block, in caller memory (too large for a stack frame). */
struct fmt_block {
    uint32_t n_rows;
    uint16_t keyspace;
    uint8_t arity;
    uint8_t key_cols;
    bool has_value;
    uint64_t columns[FMT_ARITY_MAX][FMT_BLOCK_ROWS_MAX];
    struct fmt_value_ref values[FMT_BLOCK_ROWS_MAX];
};

/* SM_LEAF bytes 32-63; bytes 40-63 are reserved zero. */
struct fmt_sm_leaf_hdr {
    uint32_t free_count;
    uint32_t first_free;
};

/* The KS_CATALOG kind after store's CAT_SETTING; its descriptor is the SDL as a bytes value, a large value over inline.
 */
enum : uint8_t { CAT_GRAPHQL_SCHEMA = 8 };

/* The kind byte of KS_NAMES and KS_NAMEID keys; SCHEMA names constraints and indexes. */
enum fmt_name_kind : uint8_t {
    FMT_NAME_LABEL = 1,
    FMT_NAME_RTYPE,
    FMT_NAME_PROPERTY,
    FMT_NAME_GRAPH,
    FMT_NAME_LABEL_SET,
    FMT_NAME_PROP_SET,
    FMT_NAME_SCHEMA,
};

/* The property key "@id" of user-supplied element ids (06-model.md): interned with this id when a database is created,
 * above every id the catalog sequence hands out. */
enum : uint64_t { FMT_PROP_USERID = (1ull << 63) - 1 };

/* A decoded KS_NAMES key: kind and its value component, borrowed; n_ids counts a set's ids. */
struct fmt_names_key {
    cn_slice component;
    uint32_t n_ids;
    uint8_t kind;
};

enum fmt_ks_class : uint8_t { FMT_KS_CLASS_D = 1, FMT_KS_CLASS_DICT, FMT_KS_CLASS_M };
enum fmt_ks_summary : uint8_t { FMT_KS_SUMMARY_NONE, FMT_KS_SUMMARY_VALUE, FMT_KS_SUMMARY_SIGNATURE };

/* A keyspace registry row. leaf_kind is the base tree's leaf page type (meta is slotted); arity, key_cols and
 * has_value describe packed blocks and are 0 for slotted leaves. summary: VALUE gives kinds 1-3 by the values,
 * SIGNATURE kind 4 on packed column summary_col. guard_col 0: the key guard hashes the whole logical key; else the
 * guard key is graph and the key column guard_col (1-based after graph), the node a write touches. */
struct fmt_keyspace_info {
    uint16_t tag;
    uint8_t ks_class;
    bool merge_sum;
    bool per_index;
    uint8_t leaf_kind;
    uint8_t arity;
    uint8_t key_cols;
    bool has_value;
    uint8_t summary;
    uint8_t summary_col;
    uint8_t guard_col;
};

/* One SM_INDEX entry: the child page and the free hint, never below the free pages of any leaf under it. */
struct fmt_sm_index_entry {
    fmt_pref child;
    uint16_t free_hint;
};

/* min and max: kind 1 the i64, kind 2 the f64 bits, kind 3 the 8 key bytes read BE; sig only for kind 4. */
struct fmt_summary {
    uint64_t min;
    uint64_t max;
    uint64_t sig;
    uint16_t type_mask;
    uint8_t kind;
    bool has_nan;
};

/* Row values of the keyspace registry with a layout of their own; single-u64 values use base_rd_u64le. */
struct fmt_node_row {
    uint64_t label_set;
    uint64_t prop_set;
};

/* catalog_id: the graph's KS_CATALOG descriptor. */
struct fmt_graphs_row {
    uint64_t generation;
    uint8_t flags;
    uint64_t catalog_id;
};

struct fmt_status_row {
    uint64_t csn;
    uint64_t nonce;
    uint8_t flags;
};

/* kind FMT_FREED_RUN uses start_page and n_pages, FMT_FREED_LOB uses lob; write_gen is the oldest page's. */
struct fmt_freed_row {
    struct fmt_lob lob;
    uint64_t write_gen;
    uint64_t start_page;
    uint64_t n_pages;
    uint8_t kind;
};

/* range_end is every byte before the trailing horizon, borrowed. */
struct fmt_drain_row {
    cn_slice range_end;
    uint64_t horizon;
};

struct fmt_vec_owner_row {
    uint64_t cluster;
    uint64_t vec;
};

/* KS_FT_POST value up to its delta-coded positions, which the caller reads with base_rd_leb128. */
struct fmt_posting_head {
    uint64_t tf;
    uint64_t position_count;
};

/* KS_FT_DOC value after its leading owner value. */
struct fmt_ft_doc_tail {
    uint64_t prop;
    uint64_t token_count;
};

/* KS_VEC_CENT value after its leading vector value. */
struct fmt_vec_cent_tail {
    uint64_t member_count;
    uint8_t flags;
};

/* Streaming number-key encoder state. */
struct fmt_numkey {
    uint8_t complement_mask;
    bool finished;
    bool has_digits;
};

/* Fields a record type does not carry stay zero. key is borrowed; a PUT's value_len value bytes follow the head. */
struct fmt_log_record {
    cn_slice key;
    uint64_t value_len;
    uint64_t txn_id;
    uint64_t nonce;
    uint64_t csn;
    uint64_t n_changes;
    uint64_t graph;
    uint64_t next;
    int64_t delta;
    uint32_t txn_crc;
    uint16_t seq;
    uint8_t type;
};

/* What precedes a value's variable body: fixed is a fixed-size body (borrowed), count a LEB128 length or item count,
 * byte_len the LEB128 byte length of a list, set or map. */
struct fmt_value_head {
    cn_slice fixed;
    uint64_t count;
    uint64_t byte_len;
    uint8_t tag;
};

/* key and summary are borrowed from the page. */
struct fmt_inner_cell {
    fmt_pref child;
    uint64_t rows;
    cn_slice key;
    cn_slice summary;
};

/* key is the suffix after the page's shared prefix; key and value are borrowed from the page. */
struct fmt_leaf_cell {
    cn_slice key;
    cn_slice value;
    bool value_is_lob;
};

/* Streaming SipHash-2-4-128 of one long key component. */
struct fmt_hash_state {
    base_siphash sip;
    bool started;
};

/* Pure functions. Any thread. Every pointer is borrowed for the call. */
[[nodiscard]] cn_status fmt_prologue_check(base_cursor input, struct fmt_prologue *out);
/* Two valid prologues of one file must agree on db_id, page_size and format_major. */
bool fmt_prologues_agree(const struct fmt_prologue *slot_a, const struct fmt_prologue *slot_b);
/* input holds one slot; checks both CRCs, version, features and that references lie inside file_size. */
[[nodiscard]] cn_status fmt_root_decode(base_cursor input, uint64_t file_size, struct fmt_root *out,
                                        struct base_error *err);
/* false, rec then undefined, for a root its decoder would refuse whatever the file size. */
[[nodiscard]] bool fmt_root_encode(const struct fmt_root *root, uint8_t rec[FMT_ROOT_BYTES]);
/* Decode errors name the failed rule in err (may be nullptr); the caller sets its position to the page id or block. */
[[nodiscard]] cn_status fmt_page_check(const uint8_t *page, uint32_t page_size, uint32_t db_seed,
                                       struct fmt_page_hdr *out, struct base_error *err);
/* Writes the crc last. */
void fmt_page_seal(uint8_t *page, uint32_t page_size, uint32_t db_seed);
[[nodiscard]] cn_status fmt_log_block_check(const uint8_t *block, uint32_t page_size, uint32_t seed,
                                            struct fmt_log_hdr *out, struct base_error *err);
void fmt_log_block_seal(uint8_t *block, uint32_t page_size, uint32_t seed);
/* 0 for a record no batch can hold: an unknown type, a key outside 2 to 512 bytes, a PUT value of 0 bytes, or a
 * record above FMT_BATCH_PAYLOAD_MAX bytes. val_len counts only for PUT. */
uint64_t fmt_log_record_size(uint8_t type, uint64_t key_len, uint64_t val_len);
uint32_t fmt_batch_blocks_max(uint32_t log_blocks);
uint64_t fmt_batch_payload_max(uint32_t page_size, uint32_t log_blocks);
/* input spans exactly the block and n_rows is its n, both from the page directory. out borrows value bytes from the
 * page under input; only its first n_rows rows are set. CN_ERR_CORRUPT_PAGE on any broken rule, including a keyspace
 * without packed leaves, arity, key_cols or has_value other than its payload row's, a byte after the block's last part
 * and bytes the encoder would not write. */
[[nodiscard]] cn_status fmt_packed_block_decode(base_cursor input, uint16_t keyspace, uint32_t n_rows, uint8_t arity,
                                                uint8_t key_cols, bool has_value, struct fmt_block *out,
                                                struct base_error *err);
/* The same for the very bytes a fmt_packed_block_decode already accepted, unchanged since: it reads them without the
 * checks that re-encode (canonical columns and vector, key order, value forms), which those bytes passed. */
[[nodiscard]] cn_status fmt_packed_block_decode_again(base_cursor input, uint16_t keyspace, uint32_t n_rows,
                                                      uint8_t arity, uint8_t key_cols, bool has_value,
                                                      struct fmt_block *out, struct fmt_numbers *numbers);
/* Writes each column and the value vector in its smallest encoding, the lower number on a tie; the vector only in the
 * encodings and with the tags that the keyspace's payload row names, a large-value reference by its content's tag.
 * CN_ERR_INTERNAL on an invalid block or value, a keyspace, arity, key_cols or has_value its row does not allow, a
 * value no allowed encoding holds, two rows naming one large value, or a short dst. */
[[nodiscard]] cn_status fmt_packed_block_encode(const struct fmt_block *block, uint8_t *dst, uint32_t cap,
                                                uint32_t *len);
/* Writes the class byte, then for NEGATIVE and POSITIVE the base-100 exponent; the other classes take no digits. */
[[nodiscard]] cn_status fmt_key_number_begin(struct fmt_numkey *state, enum fmt_number_class number_class,
                                             bool exp_negative, uint64_t exp_abs, uint8_t *dst, uint32_t cap,
                                             uint32_t *len);
[[nodiscard]] cn_status fmt_key_number_digits(struct fmt_numkey *state, const uint8_t *base100, uint32_t n, bool last,
                                              uint8_t *dst, uint32_t cap, uint32_t *len);
[[nodiscard]] cn_status fmt_key_cut(cn_slice head400, const uint8_t hash[FMT_KEY_HASH_BYTES], bool with_disamb,
                                    uint32_t disamb, uint8_t *dst, uint32_t cap, uint32_t *len);
/* Sub-structure codecs: false on a short buffer or a broken rule, cursor then unchanged; the caller reports the
 * CN_ERR_CORRUPT_* of its context. Decoders borrow from input. */
[[nodiscard]] bool fmt_pref_encode(const fmt_pref *pref, base_wcursor *out);
[[nodiscard]] bool fmt_pref_decode(base_cursor *input, fmt_pref *out);
[[nodiscard]] bool fmt_lob_encode(const struct fmt_lob *lob, base_wcursor *out);
[[nodiscard]] bool fmt_lob_decode(base_cursor *input, struct fmt_lob *out);
[[nodiscard]] bool fmt_tree_ref_encode(const struct fmt_tree_ref *ref, base_wcursor *out);
[[nodiscard]] bool fmt_tree_ref_decode(base_cursor *input, struct fmt_tree_ref *out);
/* crc is written as given; fmt_page_seal and fmt_log_block_seal stamp it. */
[[nodiscard]] bool fmt_page_hdr_encode(const struct fmt_page_hdr *hdr, base_wcursor *out);
[[nodiscard]] bool fmt_log_hdr_encode(const struct fmt_log_hdr *hdr, base_wcursor *out);
/* A PUT's encoding stops after value_len; the caller writes or reads the value bytes. */
[[nodiscard]] bool fmt_log_record_encode(const struct fmt_log_record *record, base_wcursor *out);
[[nodiscard]] bool fmt_log_record_decode(base_cursor *input, struct fmt_log_record *out);
/* Value head layout per tag: the fixed body length in the low byte, then flags for what follows it. */
enum : uint16_t {
    FMT_HEAD_FIXED_MASK = 0xFF,
    FMT_HEAD_KNOWN = 0x100,
    FMT_HEAD_COUNT = 0x200,
    FMT_HEAD_BYTE_LEN = 0x400
};
uint16_t fmt_value_head_layout(uint8_t tag);
/* Leaves the cursor at the first byte of the variable body. */
[[nodiscard]] bool fmt_value_head_encode(const struct fmt_value_head *head, base_wcursor *out);
[[nodiscard]] bool fmt_value_head_decode(base_cursor *input, struct fmt_value_head *out);
[[nodiscard]] bool fmt_inner_cell_encode(const struct fmt_inner_cell *cell, base_wcursor *out);
[[nodiscard]] bool fmt_inner_cell_decode(base_cursor *input, struct fmt_inner_cell *out);
[[nodiscard]] bool fmt_leaf_cell_encode(const struct fmt_leaf_cell *cell, base_wcursor *out);
[[nodiscard]] bool fmt_leaf_cell_decode(base_cursor *input, struct fmt_leaf_cell *out);
[[nodiscard]] bool fmt_sm_leaf_hdr_encode(const struct fmt_sm_leaf_hdr *hdr, base_wcursor *out);
[[nodiscard]] bool fmt_sm_leaf_hdr_decode(base_cursor *input, struct fmt_sm_leaf_hdr *out);
/* The registry row of a keyspace tag, nullptr for a tag the registry lacks. */
const struct fmt_keyspace_info *fmt_keyspace(uint16_t tag);
/* A whole KS_NAMES key. A name (label, type, property, graph): the string key component, UTF-8 with 0x00 as 0x00 0xFF,
 * then 0x00 0x00. A label or property set: 0x01 and the id as u64 BE per id, strictly ascending, then 0x00. false on
 * a kind of the other form, ill-formed UTF-8, unsorted ids or a short buffer. A component above 400 bytes is cut by
 * the caller (fmt_key_cut); the decoder reads uncut keys and stops after the component. */
[[nodiscard]] bool fmt_names_key_encode_name(uint8_t kind, cn_slice name, base_wcursor *out);
[[nodiscard]] bool fmt_names_key_encode_set(uint8_t kind, const uint64_t *ids, uint32_t n, base_wcursor *out);
[[nodiscard]] bool fmt_names_key_decode(base_cursor *input, struct fmt_names_key *out);
[[nodiscard]] bool fmt_sm_index_entry_encode(const struct fmt_sm_index_entry *entry, base_wcursor *out);
[[nodiscard]] bool fmt_sm_index_entry_decode(base_cursor *input, struct fmt_sm_index_entry *out);
[[nodiscard]] bool fmt_summary_encode(const struct fmt_summary *summary, base_wcursor *out);
[[nodiscard]] bool fmt_summary_decode(base_cursor *input, struct fmt_summary *out);
[[nodiscard]] bool fmt_node_row_encode(const struct fmt_node_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_node_row_decode(base_cursor *input, struct fmt_node_row *out);
[[nodiscard]] bool fmt_graphs_row_encode(const struct fmt_graphs_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_graphs_row_decode(base_cursor *input, struct fmt_graphs_row *out);
[[nodiscard]] bool fmt_status_row_encode(const struct fmt_status_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_status_row_decode(base_cursor *input, struct fmt_status_row *out);
[[nodiscard]] bool fmt_freed_row_encode(const struct fmt_freed_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_freed_row_decode(base_cursor *input, struct fmt_freed_row *out);
/* Decoding takes the whole value as input. */
[[nodiscard]] bool fmt_drain_row_encode(const struct fmt_drain_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_drain_row_decode(base_cursor *input, struct fmt_drain_row *out);
[[nodiscard]] bool fmt_vec_owner_row_encode(const struct fmt_vec_owner_row *row, base_wcursor *out);
[[nodiscard]] bool fmt_vec_owner_row_decode(base_cursor *input, struct fmt_vec_owner_row *out);
[[nodiscard]] bool fmt_posting_head_encode(const struct fmt_posting_head *head, base_wcursor *out);
[[nodiscard]] bool fmt_posting_head_decode(base_cursor *input, struct fmt_posting_head *out);
[[nodiscard]] bool fmt_ft_doc_tail_encode(const struct fmt_ft_doc_tail *tail, base_wcursor *out);
[[nodiscard]] bool fmt_ft_doc_tail_decode(base_cursor *input, struct fmt_ft_doc_tail *out);
[[nodiscard]] bool fmt_vec_cent_tail_encode(const struct fmt_vec_cent_tail *tail, base_wcursor *out);
[[nodiscard]] bool fmt_vec_cent_tail_decode(base_cursor *input, struct fmt_vec_cent_tail *out);
/* Replaced in unit tests to force collisions; out is written when last is true. */
extern void (*fmt_key_hash)(const uint8_t key16[16], struct fmt_hash_state *state, cn_slice bytes, bool last,
                            uint8_t out[16]);

#endif
