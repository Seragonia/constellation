/* A store in memory for the write operators, standing in for the store functions that exec calls. With wait set, each
 * change first returns CN_WAIT once and does its work on the call that resumes it. */
#ifndef CN_EXEC_STORE_DOUBLE_H
#define CN_EXEC_STORE_DOUBLE_H

#include "exec.h"

enum : uint32_t {
    SD_NODES = 8192,
    SD_RELS = 8192,
    SD_PROPS = 8192,
    SD_SETS = 4096,
    SD_SET_IDS = 8,
    SD_KEYS = 16,
    SD_TERMS = 128,
    SD_QUADS = 128,
    SD_NAMES = 64
};
/* The one index: KS_KEY component id + SD_KEY_INDEX_BASE, over the node property SD_INDEX_PROP. */
enum : uint64_t { SD_KEY_INDEX_BASE = 1000, SD_INDEX_PROP = 77 };

struct sd_node {
    uint64_t graph, id, set;
    bool live;
};
struct sd_rel {
    uint64_t graph, src, type, dst, id;
    bool live;
};
struct sd_prop {
    struct store_owner owner;
    uint64_t key;
    val_ref v;
    char text[400]; /* up to a body longer than one key, for the copy out of a block */
    bool live;
};
/* A name interned at run time: its id is SD_NAME_BASE + its index. */
enum : uint64_t { SD_NAME_BASE = 500 };
struct sd_name {
    uint8_t kind;
    uint32_t len;
    char text[2048]; /* a large name's string read back from its LOB_REF */
};
struct sd_set {
    uint64_t ids[SD_SET_IDS];
    uint32_t n;
};

struct sd_key_entry {
    uint64_t graph, index;
    int64_t value;
    uint64_t node;
};

/* A term: an IRI or a string of at most 127 bytes. Its id is its index + 1. */
struct sd_term {
    uint8_t tag;
    uint32_t len; /* the bytes of text: a blank node's are its raw id */
    char text[128];
};

/* A KS_GRAPHS row: the named graph g (0 is the default) of graph. Then the catalog descriptors by kind and id, as
 * store_put wrote them (the value encoding). */
enum : uint32_t { SD_GRAPH_ROWS = 16, SD_CATALOGS = 4 };
enum : uint64_t { SD_DEFAULT_GRAPH = 1, SD_DEFAULT_CATALOG = 1 };
struct sd_graph {
    uint64_t graph, named;
    struct fmt_graphs_row row;
    bool live;
};
struct sd_catalog {
    uint8_t kind;
    uint64_t id;
    uint32_t len;
    uint8_t val[FMT_INLINE_VALUE_MAX + 16];
};

enum : uint32_t { SD_LPG_NAMES = 8 };
struct store_double {
    struct sd_node node[SD_NODES];
    struct sd_rel rel[SD_RELS];
    struct sd_prop prop[SD_PROPS];
    struct sd_set set[SD_SETS]; /* set id i + 1 */
    struct sd_name name[SD_NAMES];
    uint32_t n_names;
    struct sd_key_entry key[SD_KEYS];
    uint32_t n_keys;
    struct sd_term term[SD_TERMS];
    uint64_t quad[SD_QUADS][5]; /* graph, s, p, o, g */
    uint32_t n_terms, n_quads;
    uint32_t n_nodes, n_rels, n_props, n_sets;
    uint64_t missing_in;
    bool wait;
    cn_status (*before_create)(struct sch_wait_desc *);
    uint32_t waits;
    uint32_t update_batches;
    uint64_t index_id;      /* the one CAT_INDEX the catalog holds */
    uint64_t constraint_id; /* the one CAT_CONSTRAINT, unique, over the same property */
    uint64_t fts_id, second_fts_id;
    uint64_t held_id[4];
    const struct cat_index *held[4]; /* what store_index_register keeps, read again at each flush */
    uint32_t registered, flushed;
    uint32_t name_finds, prop_reads; /* store_name_find and store_element_props calls */
    uint32_t open_iters, iter_calls, stmt_opens;
    uint32_t nprop_opens; /* store_iter_open calls on KS_NPROP: a property cursor's descents */
    uint32_t side_scans;  /* store_iter_open calls on all of a graph's KS_OUT or KS_IN */
    uint32_t iter_ranges; /* store_iter_range calls: ranges read from an open iterator's place */
    uint32_t nprop_preds; /* those with a zone-map predicate, the last one's bounds below */
    uint8_t pred_low[8], pred_high[8];
    uint32_t pred_low_len, pred_high_len;
    uint32_t stmt_checks;
    uint32_t refuse_at; /* the read of this number answers CN_ERR_NO_FRAME, having done nothing; 0 for none */
    bool orphan;        /* store_stmt_check finds a child without its parent */
    bool read_only;     /* txn_can_write answers false */
    struct sch *sch; /* exec_test_open's: every call store makes in the decode scratch overwrites it, as store does */
    uint64_t seq_next, seq_graph; /* txn_seq_take: the last id taken, and the graph and sequence of the last call */
    uint16_t seq_last;
    uint32_t seq_calls;
    bool seq_waiting;
    const struct run_ctx *stmt_ctx;
    struct sd_graph graph[SD_GRAPH_ROWS];
    uint32_t n_graphs;
    struct sd_catalog catalog[SD_CATALOGS];
    uint32_t n_catalogs;
    struct {
        char name[32];
        uint32_t len;
        uint64_t instance;
    } lpg[SD_LPG_NAMES]; /* store_graph_replace's names; "default" is SD_DEFAULT_GRAPH without a row */
    uint32_t n_lpg;
};
extern struct store_double store_dbl;

void sd_reset(void);
/* The live property of an element, or nullptr. */
const struct sd_prop *sd_prop_get(uint8_t kind, uint64_t id, uint64_t key);
/* The id that store_intern_n gave to name of kind, or 0. */
uint64_t sd_name_id(uint8_t kind, const char *name);
uint32_t sd_live_nodes(void);
uint32_t sd_live_rels(void);
/* Test graph building without transaction; relationship's id. */
void sd_node_add(uint64_t graph, uint64_t id);
uint64_t sd_rel_add(uint64_t graph, uint64_t src, uint64_t type, uint64_t dst);
void sd_node_labels(uint64_t graph, uint64_t id, const uint64_t *labels, uint32_t n);
uint64_t sd_term_add(uint8_t tag, const char *text);
void sd_quad_add(uint64_t graph, uint64_t subject, uint64_t predicate, uint64_t object, uint64_t name);
/* The index of the quad (spog, in graph), or UINT32_MAX. */
uint32_t sd_quad_find(uint64_t graph, const uint64_t spog[4]);
void sd_key_add(uint64_t graph, uint64_t index, int64_t value, uint64_t node);

#endif
