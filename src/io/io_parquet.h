/* Parquet reading, private to io: the footer's metadata, the pages of a column chunk and their encodings, and the cell
 * records that carry decoded values from a row group's decode to its zip. */
#ifndef CN_IO_PARQUET_H
#define CN_IO_PARQUET_H

#include "io_internal.h"
#include "io_read.h"
#include "io_thrift.h"

/* The window: the work area, used in turn by the decompressor, the decoder and the zip; the sort key being built or
 * expected; the record peeked at; a map's entries while they are sorted; and the batch's column definitions. Per-leaf
 * tables live in the reader's paged table. */
enum : uint32_t {
    PQ_COLS_MAX = EXEC_SCHEMA_COLS_MAX - 1, /* column 0 is the input sequence */
    PQ_NONE = UINT32_MAX,
    PQ_WIN_CODEC = 0,
    PQ_WIN_THRIFT = 1024,
    PQ_THRIFT_BYTES = 2048,
    PQ_WIN_WORK = 3072,
    /* decoder */
    PQ_WORK_LEVELS = 0,
    PQ_LEVELS_BYTES = 1024,
    PQ_WORK_VALUES = 1024,
    PQ_VALUES_BYTES = 8192,
    PQ_WORK_DATA = 9216,
    PQ_DATA_BYTES = 4096,
    PQ_WORK_PREV = 13312,
    PQ_WORK_SMALL = 14336,
    PQ_SMALL_BYTES = 1024,
    PQ_WORK_SPLIT = 15360,
    PQ_SPLIT_BYTES = 4096,
    PQ_WORK_REPS = 19456, /* repetition levels */
    PQ_WORK_BYTES = 20480,
    /* decompressor */
    PQ_WORK_IN = 0,
    PQ_WORK_OUT = 8192,
    PQ_IO_BYTES = 8192,
    /* zip */
    PQ_WORK_SCRATCH = 0,
    PQ_WORK_NAME = 1024,
    PQ_NAME_BYTES = 1024,
    /* a VARIANT or nested cell: output buffer, copy buffer, an inline result */
    PQ_WORK_VARIANT = 2048,
    PQ_VARIANT_OUT = 0,
    PQ_VARIANT_COPY = 512,
    PQ_VARIANT_INLINE = 1024,
    PQ_WORK_NESTED = 4096, /* the same three for a nested cell, which may hold VARIANTs */
    /* a nested record's sort key: built from a leaf's levels, or the one that the assembler expects */
    PQ_WIN_KEY = PQ_WIN_WORK + PQ_WORK_BYTES,
    PQ_KEY_BYTES = 8192,
    PQ_WIN_PEEK = PQ_WIN_KEY + PQ_KEY_BYTES, /* the key of the record the assembler looks at */
    PQ_WIN_MAP = PQ_WIN_PEEK + PQ_KEY_BYTES, /* a map's entries and keys, sorted in place when they fit */
    PQ_WIN_DEFS = MEM_SLAB_BYTES - EXEC_COLS_MAX * sizeof(struct exec_col_def),
    PQ_MAP_BYTES = PQ_WIN_DEFS - PQ_WIN_MAP,
    /* a nested record's body longer than this goes by reference to the cells stream */
    PQ_NEST_INLINE = FMT_INLINE_VALUE_MAX,
};
static_assert(PQ_WORK_SCRATCH + FMT_INLINE_VALUE_MAX <= PQ_WORK_NAME);
static_assert(PQ_WORK_VARIANT + PQ_VARIANT_INLINE + FMT_INLINE_VALUE_MAX <= PQ_WORK_NESTED);
static_assert(PQ_WORK_NESTED + PQ_VARIANT_INLINE + FMT_INLINE_VALUE_MAX <= PQ_WORK_BYTES);
static_assert(PQ_MAP_BYTES >= 16384);

enum pq_physical : uint8_t {
    PQ_BOOLEAN,
    PQ_INT32,
    PQ_INT64,
    PQ_INT96,
    PQ_FLOAT,
    PQ_DOUBLE,
    PQ_BYTE_ARRAY,
    PQ_FIXED,
};

/* What a leaf's values become. */
enum pq_kind : uint8_t {
    PQ_K_PLAIN, /* by the physical type: boolean, integer, float, bytes */
    PQ_K_INT,
    PQ_K_STRING,
    PQ_K_BYTES,
    PQ_K_DECIMAL,
    PQ_K_DATE,
    PQ_K_TIME,
    PQ_K_TIMESTAMP,
    PQ_K_INT96,
    PQ_K_UUID,
    PQ_K_FLOAT16,
    PQ_K_INTERVAL,
    PQ_K_NULL,
};

enum pq_unit : uint8_t { PQ_MILLIS, PQ_MICROS, PQ_NANOS };

/* The base 10^9 limbs, least significant first, of the magnitude in 32-bit words, most significant first, which it
 * consumes; UINT32_MAX when they are more than cap. */
uint32_t io_decimal_limbs(uint32_t *words, uint32_t n, uint32_t *limbs, uint32_t cap);

/* A leaf's part in a VARIANT column, whose two leaves make one column. */
enum pq_variant_part : uint8_t {
    PQ_V_NONE,
    PQ_V_META_FIRST, /* the pair's first leaf, the metadata */
    PQ_V_VALUE_FIRST,
    PQ_V_SECOND,
};

/* A leaf column. The first leaf of a column also describes the column: its name, its span and, when nested, its top
 * node. */
struct pq_leaf {
    uint64_t name_off; /* in the source: the column's name */
    uint32_t name_len;
    int32_t type_length;
    int32_t scale;
    uint32_t max_def;
    uint32_t max_rep;
    uint32_t node; /* nested: its leaf node */
    uint32_t span; /* the column's leaves */
    uint32_t top;  /* a nested column's top node */
    uint8_t physical;
    uint8_t kind;
    uint8_t unit;
    uint8_t bits; /* integers: 8, 16, 32 or 64 */
    bool is_signed;
    uint8_t tag; /* of the column */
    uint8_t variant;
    bool raw; /* declared as bytes: each VARIANT in the column as the list of its two binaries */
    bool nested;
    bool nullable; /* the column */
    bool vbin;     /* a nested VARIANT's metadata or value */
    uint8_t pad[4];
};
static_assert(sizeof(struct pq_leaf) == 56);

struct pq_chunk {
    uint64_t start; /* first page */
    uint64_t length;
    uint64_t num_values;
    uint8_t codec;
    uint8_t pad[7];
};
static_assert(sizeof(struct pq_chunk) == 32);

/* A leaf's entry: what the footer says, its chunk in the row group being read, and where the zip stands. */
struct pq_slot {
    struct pq_leaf leaf;
    struct pq_chunk chunk;
    uint64_t cursor; /* its next cell in the cells stream */
    uint64_t paged;  /* its pages in the decompressed zstd stream */
    uint64_t undo;   /* cursor before the row being zipped */
};

enum pq_node_kind : uint8_t { PQ_N_LEAF, PQ_N_STRUCT, PQ_N_LIST, PQ_N_PAIR, PQ_N_VARIANT };

/* A VARIANT node's children, in this order: the metadata (only for the outermost VARIANT), the value, the typed_value.
 * A typed_value group of shredded fields is a struct marked PQ_VF_OBJECT. */
enum : uint8_t { PQ_VF_META = 1, PQ_VF_VALUE = 2, PQ_VF_TYPED = 4, PQ_VF_OBJECT = 8 };

/* A node of a nested column. Definition levels: the node's place exists at slot, the node is not null at def, and a
 * list has an item at item. The children of a struct are in name order; ranks number the leaves in that order. */
struct pq_node {
    uint64_t name_off; /* as a struct's field */
    uint64_t name_at;  /* a struct field's name, copied into the table after the nodes */
    uint32_t name_len;
    uint32_t elem; /* schema element, while the tree is built */
    uint32_t parent;
    uint32_t def;
    uint32_t slot;
    uint32_t item;
    uint32_t first_child;
    uint32_t n_children;
    uint32_t first_rank;
    uint32_t n_ranks;
    uint32_t leaf;
    uint8_t kind;
    bool map; /* a list of pairs whose keys are strings: a MAP */
    uint8_t vflags;
    uint8_t pad[5];
};

union pq_entry {
    struct pq_slot slot;
    struct pq_node node;
};

cn_status pq_slot_get(struct io_reader_state *reader, uint32_t leaf, struct pq_slot *out);
cn_status pq_slot_put(struct io_reader_state *reader, uint32_t leaf, const struct pq_slot *slot);
cn_status pq_node_get(struct io_reader_state *reader, uint32_t node, struct pq_node *out);

/* A cell record: tag u8, body length u32 LE, then the body as val_ref holds it (i64 or f64 LE, string or bytes content,
 * decimal body, fixed body). Only strings and bytes may be longer than FMT_INLINE_VALUE_MAX. A nested leaf's record
 * starts with its definition and repetition levels, u32 LE each. */
enum : uint32_t { PQ_RECORD_HEAD = 5, PQ_LEVELS_HEAD = 8 };

static inline uint8_t *pq_win(struct io_reader_state *reader, uint32_t off)
{
    return (uint8_t *)reader->window.ptr + off;
}

static inline struct io_read_parquet *pq_of(struct io_reader_state *reader)
{
    return &reader->u.parquet;
}

/* Reads the footer: the leaves into the window and the metadata into a saved temp stream; unsupported features are
 * refused by name. */
cn_status pq_footer(struct io_reader_state *reader);
/* Writes the rows and chunks of row group group into the leaves' slots. */
cn_status pq_group_load(struct io_reader_state *reader, uint64_t group, uint64_t *rows);
void pq_thrift_open(struct io_reader_state *reader, struct io_thrift_reader *thrift, uint64_t begin, uint64_t end);

/* Where a page's bytes are: the source, or a temp stream of decompressed pages. */
struct pq_bytes {
    struct io_source *src;
    struct tmp_stream *stream;
};
cn_status pq_read_at(const struct pq_bytes *bytes, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n);

/* One page as the decoder sees it, with its levels and values located. */
struct pq_page {
    struct pq_bytes levels; /* v2: the source; v1: with the values */
    struct pq_bytes values;
    uint64_t rep_off; /* v2 only */
    uint64_t rep_len;
    uint64_t levels_off;
    uint64_t def_len; /* v2 only */
    uint64_t values_off;
    uint64_t values_end;
    uint64_t offset; /* of the page header, for errors */
    uint32_t num_values;
    uint32_t encoding;
    uint32_t def_encoding;
    uint32_t rep_encoding;
    bool v2;
    bool dictionary;
};

/* Where decoded records go: the cells of a row group or a chunk's dictionary. count_only is the first pass of a
 * dictionary: it measures the records and writes each one's offset instead. */
struct pq_sink {
    struct tmp_stream *stream;
    uint64_t length;
    uint64_t stride;
    bool count_only;
};

/* A dictionary: n record offsets (u64 LE) from 0, then the records. */
struct pq_dict {
    struct tmp_stream *stream;
    struct io_hist_cache *cache; /* the stream's slabs: records are looked up in the order of the indexes */
    uint64_t n;
    uint64_t stride; /* zero for variable-sized records */
};

/* Writes the page's values as records into sink; dict serves the dictionary-encoded ones. A nested leaf's records carry
 * their levels. */
cn_status pq_decode_page(struct io_reader_state *reader, const struct pq_leaf *leaf, const struct pq_page *page,
                         const struct pq_dict *dict, struct pq_sink *sink);

/* One VARIANT cell: the places of its binaries in the cells stream. */
struct pq_variant {
    uint64_t meta;
    uint64_t meta_len;
    uint64_t value;
    uint64_t value_len;
    uint64_t row; /* from 1, for errors */
    uint32_t col;
    bool raw;
};
/* Puts the cell's value into column col: maps, lists and scalars or, with raw, the list [metadata, value]. */
cn_status pq_variant_set(struct io_reader_state *reader, struct exec_batch *out, const struct pq_variant *cell);

/* A VARIANT inside a nested column, with its binaries in the cells stream: the size of its encoded value, tag first, or
 * its bytes given to piece. */
cn_status pq_variant_size(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t *size);
cn_status pq_variant_write(struct io_reader_state *reader, const struct pq_variant *cell, io_piece_fn *piece,
                           void *piece_ctx);
/* A piece sink gathering an inline value's body into buf, of at most FMT_INLINE_VALUE_MAX bytes. */
struct pq_inline_out {
    uint8_t *buf;
    uint32_t len;
};
cn_status pq_inline_piece(void *ctx, cn_slice piece);
/* A field of the object a partially shredded VARIANT keeps in its value: its key in the cells stream, its value. */
struct pq_vfield {
    uint64_t n; /* the object's fields */
    uint64_t key_off;
    uint64_t key_len;
    uint64_t id;
    struct pq_variant cell;
};
cn_status pq_variant_field(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t idx,
                           struct pq_vfield *field);

/* String id of the cell's metadata dictionary: its place in the cells stream; with an id past the dictionary, only the
 * dictionary's size and whether it is sorted. */
struct pq_vkey {
    uint64_t off;
    uint64_t len;
    uint64_t dict_size;
    bool sorted;
};
cn_status pq_variant_key(struct io_reader_state *reader, const struct pq_variant *cell, uint64_t id,
                         struct pq_vkey *key);
/* Encodes a cell of tag as a Variant primitive into enc: whole or, for a string or bytes, only its head, with the
 * content to follow. False when the Variant encoding has no such value. */
enum : uint32_t { PQ_VENC_MAX = 18, PQ_VBODY_MAX = 32 };
bool pq_variant_encode(uint8_t tag, const uint8_t *body, uint32_t len, uint8_t enc[PQ_VENC_MAX], uint32_t *enc_len);

/* The body of an inline cell record of tag, as the value that exec takes. */
cn_status pq_cell_ref(uint8_t tag, const uint8_t *body, uint32_t len, val_ref *value);

/* Sorts the row group's nested leaves, decoded in the cells stream, into document order in the nested stream. */
cn_status pq_nested_sort(struct io_reader_state *reader);
/* Puts the nested column whose top node is top, for the row being zipped, into column col; with raw, each VARIANT is
 * given as its two binaries. */
cn_status pq_nested_set(struct io_reader_state *reader, struct exec_batch *out, uint32_t top, uint32_t col, bool raw);

#endif
