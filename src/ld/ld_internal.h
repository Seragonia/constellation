/* The private parts of the bulk loader: the job state, the stream and record layouts, and the calls between its
 * files. */
#ifndef CN_LD_INTERNAL_H
#define CN_LD_INTERNAL_H

#include "exec.h"
#include "io.h"
#include "ld.h"
#include "pc.h"
#include "sch.h"
#include "sort.h"
#include "store.h"
#include "tmp.h"
#include "txn.h"

enum : uint32_t {
    /* A key and a payload form a sorter record: key + payload + sequence fit SORT_RECORD_MAX (ld_sort_add). A key or
     * payload buffer of a whole slab can therefore hold any record that the sorter takes. */
    LD_PAYLOAD_MAX = SORT_RECORD_MAX,
    LD_CELL_NAME_MAX = SORT_RECORD_MAX - 28, /* its place and the sequence take the rest of the record */
    LD_SET_CACHE_MAX = 64, /* property sets this long or shorter are cached, longer ones are interned each time */
    LD_KEY_BYTES = 16,     /* (property or label, node) keys of the node sorts */
    /* The sequence, the label set or replacement id, and the side ranges for constant labels, properties and data
     * labels. */
    LD_NODE_LABELS_AT = 16,
    LD_NODE_PROPS_AT = 32,
    LD_NODE_DATA_AT = 48,
    LD_NODE_SIZE = 64,
    LD_KEY_PREFIX = SORT_PREFIX_MAX - 16,
};
/* The label set in the node record of a created candidate (missing 'create'), until the ids pass keeps it. */
static constexpr uint64_t LD_CANDIDATE = UINT64_MAX;

/* Byte offsets. The work and aux slabs each hold a key. The cells slab holds the two cells read from the batch and the
 * head of the stream record. The pay slab holds a payload at 0. */
enum : uint32_t {
    WORK_KEY_AT = 0,
    CELL_AT = 0,     /* a cell read from the batch, 1,000 bytes */
    CELL2_AT = 1500, /* a second cell, for a relationship's target key */
    CELLS_HEAD_AT = 3000,
    CELLS_CHUNK_AT = 4096, /* LD_COLS_CHUNK column records, read in one run */
    LD_COLS_CHUNK = 256,
    WORK_BYTES = MEM_SLAB_BYTES,
};

/* The phases of a load. A phase runs to its end. When a store call waits, it returns CN_WAIT and the same phase runs
 * again from the same place. */
enum ld_phase : uint8_t {
    LD_PH_OPEN,        /* the graph's state, the statement state and the instance */
    LD_PH_PARSE,       /* the node sources, row by row, into NROWS; data label names into the names sorter */
    LD_PH_NAMES_LABEL, /* the label names found in data: interned in one batch, their occurrences joined with their ids
                        */
    LD_PH_NODE_JOIN,   /* NROWS with their data label ids: keyed rows into the node sorter, unkeyed rows into NOKEY */
    LD_PH_NODE_IDS, /* sorted nodes to ids, duplicates resolved by the policy, into NODES and KEYS; unkeyed nodes after
                       them */
    LD_PH_NODE_BUILD,   /* KS_NODE; PROPS and LABELS streams with the counts */
    LD_PH_SORT_PROPS,   /* PROPS sorted by (property, node) */
    LD_PH_BUILD_PROPS,  /* KS_NPROP */
    LD_PH_SORT_LABELS,  /* LABELS sorted by (label, node) */
    LD_PH_BUILD_LABELS, /* KS_LABEL */
    LD_PH_REL_PARSE, /* relationship rows of every relationship source into RROWS; data type names into the names sorter
                      */
    LD_PH_NAMES_TYPE, /* the type names found in data, as the label names */
    LD_PH_KEYMAP,     /* the node keys in a map, when the relationship ends can be resolved in it (ld_keymap.c) */
    LD_PH_REL_JOIN,   /* RROWS with their data type ids, into the source sorter, or into END2 through the key map */
    LD_PH_REL_SORT_SRC,
    LD_PH_REL_MERGE_SRC, /* source keys merged with KEYS: END1 */
    LD_PH_REL_SORT_DST,
    LD_PH_REL_MERGE_DST,  /* target keys merged with KEYS: END2 */
    LD_PH_REL_SORT_ORDER, /* END2 sorted by (source, type, target, sequence) */
    LD_PH_REL_BUILD_OUT,  /* KS_OUT with the relationship ids, the properties, the counts */
    LD_PH_REL_SORT_EPROPS,
    LD_PH_REL_BUILD_EPROPS,
    LD_PH_REL_SORT_IN,
    LD_PH_REL_BUILD_IN,
    LD_PH_REL_SORT_RTYPE,
    LD_PH_REL_BUILD_RTYPE,
    LD_PH_STATS,   /* KS_STATDELTA from the counts */
    LD_PH_QUADS,   /* the quad sources, written through the store (ld_pass_quads.c) */
    LD_PH_REJECTS, /* every rejected row, in input order, to the reject sink; the reject limit is checked here */
    LD_PH_PUBLISH, /* the graph's descriptor, then the tree references for the commit */
    LD_PH_DONE,
};

/* The streams of a job. Each is written once and read in order. KEYS is read twice, so it is rewindable. */
enum ld_stream_id : uint8_t {
    LD_S_NODES,
    LD_S_KEYS,
    LD_S_NOKEY, /* unkeyed node records in input order */
    LD_S_PROPS,
    LD_S_PROPS_SORTED,
    LD_S_LABELS,
    LD_S_LABELS_SORTED,
    LD_S_RS,   /* relationship rows sorted by source key */
    LD_S_END1, /* after the source merge: sorted by target key next */
    LD_S_END1_SORTED,
    LD_S_END2, /* after the target merge: sorted by (source, type, target, sequence) next */
    LD_S_END2_SORTED,
    /* Relationship property records, keyed by (property, relationship id). In append mode, the payload is the real ids
     * of the source, the type and the target (u64le each), then the value, because the store writes them with the owner
     * of the relationship. */
    LD_S_EPROPS,
    LD_S_EPROPS_SORTED,
    LD_S_IN,
    LD_S_IN_SORTED,
    LD_S_RTYPE,
    LD_S_RTYPE_SORTED,
    LD_S_STATS,
    LD_S_STATS_SORTED,
    LD_S_NROWS,    /* node rows in input order: key, then the payload with its constant labels */
    LD_S_RROWS,    /* relationship rows in input order: source key, then the payload */
    LD_S_REJ_TEXT, /* the text of every rejected row, in the order the rejects were made: the reader's and the missing
                      ends' */
    LD_S_REJ, /* one record per rejected row: its sequence (big-endian), then its place in REJ_TEXT (offset, length) */
    LD_S_NAMES, /* the distinct data names of a kind, in byte order */
    LD_S_OCC,   /* the occurrences of data names, in name order: name, then (sequence, slot) */
    LD_S_IDS,   /* the occurrences with their ids: (sequence, slot) key, then the id */
    LD_S_IDS_SORTED,
    LD_S_TERMV,       /* the value encoding of each distinct RDF term, in NAMES order */
    LD_S_TIDS_SORTED, /* the type names' IDS_SORTED: with missing 'create' the type names are joined before the label
                         ones are read */
    LD_S_ENDS,        /* missing 'create': each relationship end's key, then its key columns' value encodings */
    LD_S_NODE_INDEX,
    LD_S_COUNT,
};

/* A key label of the load. It's name, and the number of columns of the key it has. The list is sorted by the names.
 * The index is the position of the label in the list, and the first part of every key that has that label. Append
 * mode: the stored properties of the key are the ids kprops[props_at .. props_at + props_n) in the order of the
 * key's columns. props_n 0 means there is no node already in the graph that can be matched by this label.
 * node_source: A node source that named this load. This node is its key label. */
struct ld_keylabel {
    cn_slice name;
    uint64_t arity;
    uint64_t props_at, props_n;
    uint64_t tags_at;     /* its key columns' tags in keytags: 0 until a node key is read */
    uint64_t label_index; /* missing 'create': the label's index in labels, which a created node carries */
    bool node_source;
    uint8_t keyed; /* append mode: LD_KEYED_* once a load key of the label was read */
    int64_t first, last;
    uint64_t slot, count, base;
    uint64_t key_index; /* LD_KEYED_PROBE: the KS_KEY index the graph keeps of the key properties */
};
/* How ld_append_existing finds the existing nodes of a key label: none when the load holds none of its keys, through
 * an index the graph keeps of its key properties, or among the values of its first key property. */
enum : uint8_t { LD_KEYED_NONE = 0, LD_KEYED_SCAN = 1, LD_KEYED_PROBE = 2 };

/* One stored column of the current node source. prop is its index in the load's property table. */
struct ld_col {
    uint64_t prop;
    uint32_t column; /* index in the reader's schema */
    uint32_t key;    /* key column index + 1, or zero for an ordinary property */
};
static_assert(sizeof(struct ld_col) == 16);

/* A property of the load: its id, its node count, and the number of the last node source that named it (source index +
 * 1). */
struct ld_prop {
    uint64_t id;
    uint64_t count;
    uint64_t source;
};

/* One relationship column of the current source. prop is its index in the relationship properties. */
struct ld_rcol {
    uint32_t column;
    uint32_t prop;
};
static_assert(sizeof(struct ld_rcol) == 8);

/* An id with its count: a label, a relationship type or a relationship property. */
struct ld_count {
    uint64_t id;
    uint64_t count;
    uint64_t source; /* last relationship source that named this property */
};

/* A paged array of fixed-size elements, in a pc_array. It holds any count, and elements are read and written whole. */
struct ld_vec {
    struct pc_array arr;
    uint32_t elem;
    uint32_t pad;
};

/* The last set interned of one kind, up to LD_SET_CACHE_MAX ids; set is also that of a longer one, which is not held.
 */
struct ld_set_cache {
    uint64_t ids[LD_SET_CACHE_MAX];
    uint64_t set;
    uint32_t n;
    bool held;
};

/* A reader of a stream, one of two. */
struct ld_reader {
    struct tmp_reader reader;
    uint8_t stream;
    bool open;
    bool grown; /* the grant grew by TMP_DEPTH for its read-ahead */
};

struct ld_state {
    struct ld_spec spec;
    struct ld_source src; /* the current source */
    uint32_t src_index;   /* its index in the spec: the source part of its rows' sequences */
    uint32_t cur_source;  /* the next source index to look at */
    struct exec_ctx *exec;
    struct ld_result result;
    struct sch_wait_desc wait;
    struct io_file file;     /* a path source's handle */
    struct io_source source; /* the source the reader reads */
    struct io_reader reader;
    struct sorter sorter;
    uint32_t sort_grant;
    uint32_t merge_extra, rank_extra;
    struct tmp_stream streams[LD_S_COUNT];
    struct ld_chunk *staged[9];
    uint8_t packed[LD_S_COUNT], sort_width;
    bool wide[LD_S_COUNT], reuse_edges;
    struct ld_radix *pending[7];
    uint32_t n_pending;
    bool parallel;
    struct ld_radix *radix;
    struct ld_reader readers[2];
    struct store_tree_build build;
    struct store_tree_ref refs[8]; /* KS_NODE, KS_NPROP, KS_LABEL, KS_STATDELTA, KS_OUT, KS_IN, KS_RTYPE, KS_EPROP */
    struct store_wstate wst;
    struct ld_vec positions;
    uint64_t n_positions;
    uint64_t last_row;
    uint32_t last_source;
    struct ld_vec keylabels;  /* the key labels of the load, sorted by name */
    struct ld_vec keytags;    /* the tag of each key column of each key label, as its node sources read it */
    struct ld_vec labels;     /* the labels of the load: id and node count */
    struct ld_vec props;      /* the node properties of the load */
    struct ld_vec cols;       /* the current node source's stored columns */
    struct ld_vec src_labels; /* the current source's labels, as indexes into labels */
    struct ld_vec keycols;    /* the current source's key columns: a node's key, or a relationship's source key */
    struct ld_vec keycols2;   /* a relationship's target key columns */
    struct ld_vec kprops;     /* append mode: the stored properties of the key labels, by ld_keylabel */
    struct ld_vec kpidx;      /* missing 'create': the index in props of each kprops entry */
    struct ld_vec probes;     /* append mode: per load key, its label's rank and its KS_KEY range or marks */
    struct ld_vec found;      /* of one key label: the existing nodes its probes found, or its keys' hashes */
    struct ld_vec labcols;    /* the current node source's label columns: the columns of its data label slots */
    struct ld_vec name_ids;   /* the id of each distinct name of the kind being interned, by its rank */
    struct ld_vec rcols;      /* the current relationship source's property columns */
    struct ld_vec rtypes;     /* the relationship types, with their counts */
    struct ld_vec rprops;     /* the relationship properties, with their counts */
    struct ld_vec set_ids;
    struct ld_vec label_ids;
    struct ld_vec prop_ids;
    struct ld_vec side;
    struct ld_vec tails;
    uint64_t side_len;
    struct ld_vec nmap; /* by node rank: side ranges, or the id the store gave it in append mode */
    struct ld_vec
        keymap; /* the key map's slabs: the table's first (slot i in slab i / KM_SLOTS_PER_SLAB), then the key slabs */
    struct val_ref lob; /* a property's temp large value, held until its row is in the build */
    struct ld_set_cache prop_set, rel_set, node_labels;
    mem_slab work;  /* a key, WORK_BYTES: the sorter's record limit */
    mem_slab cells; /* the cells read from the batch and the stream record head, WORK_BYTES */
    mem_slab aux;   /* the other key, and the property ids of a set */
    mem_slab pay;   /* the payload of a record */
    mem_slab batch; /* the reader's batch; in NODE_JOIN of append mode, the store iterator of the existing nodes */
    mem_slab carry; /* batch_rows: the reader's batch with the rows the next batch takes, kept aside until its pass */
    uint64_t instance;
    uint64_t old_instance; /* the fast path: the empty instance the graph's name held at open, 0 when none */
    uint64_t base_id;      /* the first node id, from the node sequence */
    uint64_t label_set;
    uint64_t n_nodes;
    uint64_t n_keylabels; /* key labels in keylabels */
    uint64_t n_keytags;   /* entries in keytags */
    uint64_t n_glabels;   /* labels in labels */
    uint64_t n_props;     /* properties in props */
    uint64_t key_rank;    /* the rank of the current node source's key label */
    uint64_t src_rank;    /* the rank of the current relationship's source label */
    uint64_t dst_rank;    /* the rank of its target label */
    uint64_t cur_id;
    uint64_t prev_seq;
    uint64_t group_seq;              /* the first load row of the current run of equal keys in NODE_IDS */
    bool group_load, group_existing; /* the run holds a load row, an existing node; the held one is the existing node */
    bool group_created;              /* the held record is a created end (missing 'create') */
    uint64_t group_ex; /* duplicates 'last': the existing node the held load row replaces, bit 63 set; 0 when none */
    uint64_t rep_n, rep_at; /* NODE_BUILD of append mode, a replaced node: the ids in set_ids, and the place in them */
    bool synthetic;         /* ld_test_synthetic gives the relationships (ld_synthetic_begin) */
    uint64_t synth_type;    /* their type id */
    uint64_t synth_read[2]; /* the next generated record of each reader */
    uint64_t synth_put[2];  /* the next record written to IN and to RTYPE, checked against the generated one */
    uint64_t n_cands;       /* created-end candidates so far: their sequences count down from LD_CANDIDATE */
    uint64_t n_kprops;      /* ids in kprops */
    uint64_t n_keys;        /* the records of KEYS */
    uint64_t km_slabs;      /* slabs in keymap */
    uint64_t km_mask;       /* the table's slots - 1 */
    uint64_t km_cur;        /* the list index of the key slab being filled */
    uint32_t km_used;       /* bytes used in that key slab */
    uint64_t ex_rank;       /* append mode: the key label whose existing nodes are being read */
    uint64_t ex_node;       /* the next node id of ex_rank to read */
    uint64_t probes_len;    /* bytes of probes */
    uint64_t ex_probe;      /* the next key label whose probes are read */
    uint64_t n_found;       /* ids in found */
    uint64_t ex_read;       /* existing nodes whose key was read */
    uint64_t ex_rows;       /* rows walked to find them without an index */
    uint64_t rows_read;
    uint64_t reader_rejects; /* rows the readers rejected under on_error skip */
    uint64_t missed;         /* relationships with a missing end, rejected under missing reject */
    struct io_options ropts; /* the current source's reader options: the reject sink and the reject budget left */
    struct io_sink rej_sink; /* the readers' reject sink: each record goes to REJ_TEXT and REJ, see ld_publish.c */
    uint64_t rej_text_len;   /* bytes of REJ_TEXT written */
    uint64_t rej_before;     /* rows the source still open had rejected when the batch began */
    uint64_t rej_start;      /* where the record being parsed starts in REJ_TEXT */
    uint64_t rej_num[2];     /* its source and row */
    uint8_t rej_state;       /* the parser's place in a record, see ld_publish.c */
    uint8_t rej_field;       /* the comma-separated field of the record's head */
    bool rej_open;           /* a record is being parsed */
    uint64_t n_rels;         /* relationships in END2, counted by the relationship ids */
    uint64_t rel_next;       /* the next relationship id */
    uint64_t rel_base;       /* the first relationship id, from the relationship sequence */
    uint64_t at;             /* the place inside a loop of a phase */
    uint32_t n_cols;         /* stored node columns of the current source */
    uint32_t n_labels;       /* labels of the current source */
    uint32_t n_keycols;      /* key columns of the current node source, or the source columns of the relationship */
    uint32_t n_keycols2;     /* target columns of the relationship */
    uint32_t n_rel_sources;
    uint32_t n_quad_sources;
    uint32_t sub; /* the place inside a phase */
    uint32_t batch_row, batch_rows;
    uint32_t rec_len;
    uint32_t cand_len; /* the payload length of the held candidate of NODE_IDS, in pay; rec_len is its key's */
    uint32_t set_len, rel_set_len;
    uint32_t rel_cols, rel_type_index;
    uint32_t rel_types, rel_props;
    uint8_t phase;
    bool source_open, file_open, reader_open, sorter_open, build_open;
    bool stream_open[LD_S_COUNT], wait_armed, rec_loaded, lob_held;
    bool have_k;
    bool keymap_on; /* the key map is built and the relationship ends are looked up in it */
    bool rank_map;
    bool missing_from;
    uint64_t missing_seq, missing_rank;
    int64_t missing_key;
    bool out_ordered;
    uint8_t last_out[24];
    bool keymap_used; /* every relationship end was resolved through the map: the source and target sorts are skipped */
    bool append;      /* the graph holds nodes: the rows are written through the store, with the ids it gives */
    uint32_t kcur_len; /* at the aux slab: the current key of KEYS, or of the missing end kept */
    uint64_t kcur_id;
    uint32_t n_dcols; /* data label columns of the current node source */
    uint64_t
        label_occ; /* label names found in data so far: each its own names sorter sequence, as a row may repeat one */
    uint32_t type_col; /* the data type column of the current relationship source, UINT32_MAX when it has none */
    uint64_t n_names;  /* the distinct names of the kind being interned */
    uint64_t uidx;     /* the distinct names passed in the join */
    uint32_t ulen;     /* the length of the distinct name held at aux */
    bool have_u;       /* a distinct name is held at aux */
    bool have_ids;     /* the next record of IDS_SORTED is held in ids_seq, ids_slot and ids_id */
    uint32_t ids_slot;
    uint64_t ids_seq, ids_id;
    uint64_t blank_next, blank_left; /* blank node ids taken from the term sequence and not given yet */
    uint64_t quad[4];                /* the quad being written: its term ids, s p o g */
    bool quad_held;
    bool open_failed; /* the quad source being opened could not be: its document's failure */
    bool long_terms;  /* TERMV holds large values the loader owns */
    bool cut;         /* batch_rows: this batch stopped at its last row; the source being read stays open */
    bool rels_early;  /* the relationship sources are read before the node ids (ld_bulk_step): under missing 'create',
                       * and on the append path, whose node join reads the existing nodes their ends name */
    bool ends_early;  /* missing 'create': their ends go to ENDS, as created-end candidates */
    bool rels_parsed; /* they were */
    uint8_t resume;   /* the kind of the source the last batch stopped in (LD_NODES or LD_RELS), 0 when none */
    uint32_t nlab;    /* the distinct label ids of the current node, sorted, in cells */
};
static_assert(sizeof(struct ld_state) <= LD_JOB_BYTES);

/* Paged vectors (ld_job.c). */
cn_status ld_vec_open(struct ld_state *st, struct ld_vec *v, uint32_t elem);
/* The keytags entry for key column k of the key label at rank. */
cn_status ld_key_tag_at(struct ld_state *st, uint64_t rank, uint32_t k, uint64_t *at);
cn_status ld_key_cast(struct ld_state *st, uint64_t rank, uint32_t k, uint64_t ordinal, val_ref *value, char *buf);
cn_status ld_vec_get(struct ld_vec *v, uint64_t i, void *out);
cn_status ld_vec_put(struct ld_vec *v, uint64_t i, const void *in);
cn_status ld_vec_read(struct ld_vec *v, uint64_t first, uint64_t n, void *dst);
void ld_vec_close(struct ld_vec *v);

/* The real id for an id from KEYS (append mode). The id of an existing node has bit 63 set and is its real id without
 * that bit. The id of a node of the load is its rank, which nmap maps to the id that the store gave it. */
static inline cn_status ld_append_node(struct ld_state *st, uint64_t id, uint64_t *real)
{
    if (id >> 63) {
        *real = id & ~(1ull << 63);
        return CN_OK;
    }
    return ld_vec_get(&st->nmap, id, real);
}

cn_status ld_fail(struct ld_state *st, cn_status code, const char *message);
/* batch_rows was reached in a parse pass: the reader's batch is kept aside for the next batch, and stream is sealed. */
cn_status ld_batch_cut(struct ld_state *st, uint8_t stream);
/* The parse pass of kind takes back the source in which the last batch stopped, with the reader's batch that was kept
 * aside. */
cn_status ld_batch_resume(struct ld_state *st, uint8_t kind);
cn_status ld_cell(struct ld_state *st, const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out);
cn_status ld_cell2(struct ld_state *st, const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out);
void ld_position(uint8_t key[12], uint32_t source, uint64_t row);
cn_status ld_seq(struct ld_state *st, uint64_t row, uint64_t *seq);
cn_status ld_position_at(struct ld_state *st, uint64_t seq, uint8_t key[12]);
cn_status ld_encode_value(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len);
/* A temp copy, owned by the loader, of a large value of any type. The loader drops it once the value is stored. */
cn_status ld_lob_copy(struct ld_state *st, const val_ref *value, lob_loc *out);
cn_status ld_encode_key(struct ld_state *st, const val_ref *value, uint8_t *dst, uint32_t *len);
cn_status ld_key_order(void *ctx, cn_slice a, cn_slice b, int *order);
cn_status ld_key_sort_open(struct ld_state *st);
cn_status ld_ids_sort(struct ld_vec *ids, uint64_t n);
struct ld_field {
    uint64_t index;
    uint32_t len;
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
};
cn_status ld_append_bytes(struct ld_state *st, const void *bytes, uint32_t n);
cn_status ld_stage_field(struct ld_state *st, uint64_t index, const val_ref *value);
cn_status ld_next_field(struct ld_state *st, uint64_t *at, uint64_t end, struct ld_field *field);
cn_status ld_node_set(struct ld_state *st);
/* Increments the count at index of the vector of counts. */
cn_status ld_count_at(struct ld_vec *v, uint64_t index);

/* ld_spec.c: the shape of the load, checked before any input is read; the inputs of the sources; and the key labels. */
cn_status ld_spec_check(struct ld_state *st);
cn_status ld_open_input(struct ld_state *st, const struct ld_source *src);
/* The source's next batch; CN_EOF leaves it with no rows. */
cn_status ld_source_next(struct ld_state *st);
/* Its first batch, after which the header is known: mismatch is the error of a source that declares other columns. */
cn_status ld_source_first(struct ld_state *st, const char *mismatch);
/* The property a column of the source stores: the name its descriptor gives, or its header's. */
cn_status ld_column_property(struct ld_state *st, uint64_t column, cn_slice *name);
cn_status ld_node_source_begin(struct ld_state *st, uint32_t index);
cn_status ld_rel_source_begin(struct ld_state *st, uint32_t index);
/* The index of the next source of kind at or after cur_source, or the source count when there is none. */
cn_status ld_next_source(struct ld_state *st, uint8_t kind, uint32_t *index);
/* The rank of the key label named name, or the place where it would go; found says which. */
cn_status ld_keylabel_find(struct ld_state *st, cn_slice name, uint64_t *index, bool *found);
void ld_source_close(struct ld_state *st);

/* ld_names.c: names and sets, each interned once. A call that waits returns CN_WAIT, and calling it again with the same
 * arguments continues it. */
cn_status ld_intern_name(struct ld_state *st, uint8_t kind, cn_slice name, uint64_t *id);
/* The set of the first n ids of label_ids or prop_ids, by kind, into cache->set; not interned again when it is the set
 * the cache holds. */
cn_status ld_intern_set(struct ld_state *st, uint8_t kind, uint32_t n, struct ld_set_cache *cache);
/* The index of a label id among the labels of the load. The label is added when it is not there yet. */
cn_status ld_label_index(struct ld_state *st, uint64_t id, uint64_t *index);
/* A temp string above the inline size, made from bytes or from the current item. */
cn_status ld_text_build(struct run_ctx *run, const uint8_t *bytes, struct val_items *items, bool key, uint64_t len,
                        val_ref *value);
/* Short or long texts (ld.h). This gives a text as a value whose tag is string or IRI; the value borrows the text. */
void ld_text_value(cn_slice text, uint8_t tag, val_ref *out);
/* The tag of a value or, when the value is large, the tag of what it holds. */
uint8_t ld_value_tag(const val_ref *value);
/* The order of memcmp and then length, which is how the key labels are sorted. */
cn_status ld_text_order(struct run_ctx *run, cn_slice a, cn_slice b, int *order);
/* A text as a source read by position. reader holds the read of a long text and must outlive out. */
cn_status ld_text_src(struct run_ctx *run, const cn_slice *text, struct val_reader *reader, struct base_src *out);
/* The first bytes of a text, at most cap of them, for a message. */
cn_status ld_text_head(struct run_ctx *run, cn_slice text, uint8_t *out, uint32_t cap, uint32_t *n);
/* The index of a node property id among the properties of the load. source is the index of the source plus one; a
 * source that names the property twice is refused. */
cn_status ld_prop_claim(struct ld_state *st, uint64_t id, uint64_t source, uint64_t *index);
/* The index of property id in props; it is added when the load has none. Used for a property that a created node
 * carries. */
cn_status ld_prop_index(struct ld_state *st, uint64_t id, uint64_t *index);

/* Fixed keys omit the length and keep the low four bytes of each id. */
void ld_expand_key(uint8_t *dst, const uint8_t *src, uint32_t width);
void ld_queue_build(struct ld_state *st, uint16_t tag, uint32_t ref);
void ld_radix_out(struct ld_state *st, uint64_t id, uint64_t props);
void ld_runs_close(struct ld_state *st);
cn_status ld_runs_build(struct ld_state *st);
cn_status ld_radix_sort(struct ld_state *st, uint32_t which, uint32_t width);
cn_status ld_radix_next(struct ld_state *st, uint32_t len);
void ld_radix_close(struct ld_state *st);
cn_status ld_stream_open(struct ld_state *st, uint32_t which);
cn_status ld_stream_put(struct ld_state *st, uint32_t which, const uint8_t *bytes, uint32_t n);
cn_status ld_stream_seal(struct ld_state *st, uint32_t which);
/* Moves the staged prefix of every stream being written to temp, ahead of its bytes already there, and frees its
 * slabs; their grant, *freed slabs, stays with the caller, also when a later stream fails and keeps its prefix. */
[[nodiscard]] cn_status ld_stream_unstage(struct ld_state *st, uint32_t *freed);
cn_status ld_reader_open(struct ld_state *st, uint32_t reader, uint32_t which);
void ld_reader_close(struct ld_state *st, uint32_t reader);
cn_status ld_reader_rewind(struct ld_state *st, uint32_t reader);
/* Reads n bytes, or returns CN_EOF with nothing read when the stream ended first. */
cn_status ld_read(struct ld_state *st, uint32_t reader, uint8_t *dst, uint32_t n);
/* Reads one variable record into key (at most key_cap bytes) and payload (at most payload_cap bytes); CN_EOF at the
 * end. */
cn_status ld_read_var(struct ld_state *st, uint32_t reader, uint8_t *key, uint32_t *key_len, uint8_t *payload,
                      uint32_t *payload_len, uint32_t key_cap, uint32_t payload_cap);
cn_status ld_put_var(struct ld_state *st, uint32_t which, const uint8_t *key, uint32_t key_len, const uint8_t *payload,
                     uint32_t payload_len);
void ld_stream_drop(struct ld_state *st, uint32_t which);

/* ld_sort.c: one sorter at a time. */
cn_status ld_sort_open(struct ld_state *st, uint32_t prefix_len);
cn_status ld_sort_add(struct ld_state *st, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                      uint32_t payload_len);
cn_status ld_sort_finish(struct ld_state *st);
/* CN_OK with eof false, or with eof true at the end. */
cn_status ld_sort_next(struct ld_state *st, cn_slice *key, cn_slice *payload, bool *eof);
void ld_sort_close(struct ld_state *st);

/* The node passes (ld_pass_parse.c, ld_pass_nodes.c) and the publish passes for nodes and relationships (ld_publish.c,
 * ld_pass_rels.c). Each returns CN_OK when done, CN_WAIT when it waits, or an error. */
cn_status ld_pass_parse(struct ld_state *st);
/* The names of a label cell (joined by ';') or of a type cell to the names sorter, each with its place: seq, and its
 * rank in the row from *slot. A large cell is read through aux. */
cn_status ld_names_cell(struct ld_state *st, const val_ref *value, bool labels, uint64_t seq, uint32_t *slot);
/* The names of a kind found in the data (labels or types): the distinct names are interned in one batch, and the
 * occurrences are joined with their ids into IDS_SORTED, by (sequence, slot). Waits as ld_intern_name does. */
cn_status ld_pass_names(struct ld_state *st, uint8_t kind);
/* Its steps: the sorted names into NAMES (distinct, reader 1 open on it) and OCC; once name_ids holds the id of each
 * distinct name, OCC joined with them into IDS. */
cn_status ld_names_split(struct ld_state *st);
cn_status ld_names_join(struct ld_state *st);
/* Reads the next record of IDS_SORTED into ids_seq, ids_slot and ids_id; have_ids is false at its end. */
cn_status ld_ids_advance(struct ld_state *st);
cn_status ld_pass_node_join(struct ld_state *st);
cn_status ld_pass_rel_join(struct ld_state *st);
cn_status ld_sort_stream(struct ld_state *st, uint32_t from, uint32_t to, uint32_t key_len, bool seq_first);
cn_status ld_build_tree(struct ld_state *st, uint32_t from, uint16_t keyspace, uint32_t key_len, bool props,
                        uint32_t ref);
cn_status ld_pass_node_ids(struct ld_state *st);
cn_status ld_pass_node_build(struct ld_state *st);
cn_status ld_pass_sort_props(struct ld_state *st);
cn_status ld_pass_build_props(struct ld_state *st);
cn_status ld_pass_sort_labels(struct ld_state *st);
cn_status ld_pass_build_labels(struct ld_state *st);
cn_status ld_pass_rel_parse(struct ld_state *st);
cn_status ld_pass_rel_sort_src(struct ld_state *st);
cn_status ld_pass_rel_merge_src(struct ld_state *st);
cn_status ld_pass_rel_sort_dst(struct ld_state *st);
cn_status ld_pass_rel_merge_dst(struct ld_state *st);
cn_status ld_pass_rel_sort_order(struct ld_state *st);
cn_status ld_pass_rel_build_out(struct ld_state *st);
cn_status ld_pass_rel_sort_eprops(struct ld_state *st);
cn_status ld_pass_rel_build_eprops(struct ld_state *st);
cn_status ld_build_next(struct ld_state *st, uint32_t key_len);
cn_status ld_pass_rel_sort_in(struct ld_state *st);
cn_status ld_pass_rel_build_in(struct ld_state *st);
cn_status ld_pass_rel_sort_rtype(struct ld_state *st);
cn_status ld_pass_rel_build_rtype(struct ld_state *st);
/* For tests, in place of the relationship parse: the type, count and rows of the synthetic relationships (ld.h). */
cn_status ld_synthetic_begin(struct ld_state *st);
/* ld_synthetic_stream: whether stream which is generated for the synthetic relationships. ld_synthetic_record: its
 * record i, with the key written into key; returns the key's length. */
bool ld_synthetic_stream(const struct ld_state *st, uint32_t which);
uint32_t ld_synthetic_record(const struct ld_state *st, uint32_t which, uint64_t i, uint8_t *key);
cn_status ld_pass_stats(struct ld_state *st);
cn_status ld_pass_quads(struct ld_state *st);
cn_status ld_pass_publish(struct ld_state *st);

/* The steps of the node record, shared with the append mode (ld_pass_nodes.c). */
cn_status ld_node_labels(struct ld_state *st);
/* The next record of NODES into pay, cur_id and rec_len. */
cn_status ld_node_next(struct ld_state *st);
cn_status ld_node_props(struct ld_state *st);

/* Append mode (ld_append.c): the key properties of a node source's key label, at parse; each load key, at parse,
 * with what finds its existing nodes: an index range or the key's marks; the existing nodes of the key labels into the
 * node sorter, at NODE_JOIN; the missing end of a relationship row (source or target). */
cn_status ld_key_declare(struct ld_state *st);
cn_status ld_key_probe(struct ld_state *st, uint64_t rank, const val_ref *values, uint32_t n);
cn_status ld_append_existing(struct ld_state *st);
cn_status ld_end_missing(struct ld_state *st, uint64_t rank, uint64_t seq, const char *end);

/* Append mode (ld_append.c): the passes that write through the store. Each returns CN_OK when done, CN_WAIT when it
 * waits (the same call then runs again), or an error. */
cn_status ld_append_nodes(struct ld_state *st);
cn_status ld_append_props(struct ld_state *st);
cn_status ld_append_rels(struct ld_state *st);
cn_status ld_append_eprops(struct ld_state *st);

/* A relationship with a missing end under LD_MISSING_REJECT: its record goes to the reject stream (ld_pass_rels.c). */
enum ld_end : uint8_t { LD_END_SOURCE = 1, LD_END_TARGET = 2 };
cn_status ld_miss(struct ld_state *st, uint64_t seq, uint8_t end);

/* The reject records (ld_publish.c). The bytes of a record as a reader writes it (source, row, offset, reason and raw
 * bytes) are kept with their sequence, and ld_pass_rejects writes them all to the reject sink in input order. */
cn_status ld_reject_text(struct ld_state *st, const uint8_t *bytes, uint32_t n);
struct io_sink ld_reject_sink(struct ld_state *st);
cn_status ld_pass_rejects(struct ld_state *st);

/* The key map (ld_keymap.c), built from KEYS; keymap_on stays false when a grant is refused. */
cn_status ld_pass_keymap(struct ld_state *st);
cn_status ld_rank_add(struct ld_state *st, const val_ref *key);
cn_status ld_rank_start(struct ld_state *st);
cn_status ld_rank_lookup(struct ld_state *st, uint64_t rank, int64_t key, uint64_t *id);
cn_status ld_keymap_find(struct ld_state *st, const uint8_t *key, uint32_t len, bool *found, uint64_t *id);
void ld_keymap_release(struct ld_state *st);

/* A spool to its host, a slab at a time (ld_export.c). Each write waits for the host thread and the call is then made
 * again with the same piece. */
cn_status ld_spool_send(struct tmp_stream *spool, const struct io_sink *host, struct tmp_reader *reader, bool *open,
                        const mem_slab *piece, uint32_t *piece_len);
/* The COPY (query) TO operator (ld_export.c), registered by ld_register. */
cn_status ld_export_register(void);
/* A sink that appends to spool, a TMP_FORWARD stream, and seals it on finish(true). It holds the bytes for a host sink,
 * which takes them one slab per write once nothing more can fail halfway. */
struct io_sink ld_spool_sink(struct tmp_stream *spool);

#endif
