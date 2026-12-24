/* Layer 11: batches, the operator contract, the stage driver, operators, expressions, the function registry and regular
 * expressions. Used by engine workers inside a statement or compile task, one task at a time per statement, operator,
 * spool or batch. No function returns holding a buffer pin or an arena pin. */
#ifndef CN_EXEC_H
#define CN_EXEC_H

#include "base.h"
#include "bt.h"
#include "mem.h"
#include "plan.h"
#include "sch.h"
#include "store.h"
#include "tmp.h"
#include "txn.h"
#include "val.h"

enum : uint32_t {
    EXEC_BATCH_HDR_BYTES = 256,
    EXEC_BATCH_ROWS_MAX = 1024,
    EXEC_BATCH_TEMPS = 64,        /* counts of temp large values a batch takes before it is full: each pins an extent */
    EXEC_COLS_MAX = 512,          /* physical columns; the last is the overflow column of a wider schema */
    EXEC_SCHEMA_COLS_MAX = 65535, /* logical columns of one row */
    EXEC_ROW_BYTES_MAX = 32768,   /* fixed cells, bitmaps and variable bytes of one row */
    EXEC_KEY_WINDOW = 32000,      /* key bytes given to a sorter at once */
    EXEC_CTRL_BYTES = 512,
    EXEC_OP_MIN_MAX = 9,
    EXEC_STAGE_OVERHEAD = 5, /* input batch, spool reader, output batch, spool writer, spill writer */
    EXEC_STAGE_OPS_MAX = 64,
    EXEC_STMT_BYTES = 2048,
    EXEC_SPOOL_BYTES = 768,
    EXEC_FUNC_KEY_BYTES = 48,
    EXEC_SCAN_PROPS_MAX = EXEC_COLS_MAX - 1, /* property columns of a Scan: beside its node, no overflow column */
};

/* Column vectors. */
enum exec_col_kind : uint8_t { EXEC_COL_FIXED8 = 1, EXEC_COL_CELL, EXEC_COL_REL, EXEC_COL_NODE };
/* flags: the bound bitmap of SPARQL columns, and a FIXED8 column's value tag in bits 3-7 (booleans as FMT_TAG_TRUE). */
enum : uint8_t { EXEC_COL_BOUND_BITMAP = 1, EXEC_COL_TAG_SHIFT = 3 };

struct exec_col_def {
    uint8_t kind;
    uint8_t flags;
    uint16_t group;
};

/* A directory entry, 8 bytes per physical column, right after the header. */
struct exec_col {
    uint32_t offset; /* of the vector in the slab; the validity bitmap follows it, then the bound bitmap */
    uint8_t kind;
    uint8_t flags;
    uint16_t group;
};

/* A 48-byte cell: heap_off and u.len for a body in the heap, else the body inline (a LOB_REF holds its lob_loc). */
struct exec_cell {
    uint8_t tag;
    uint8_t pad[3];
    uint32_t heap_off;
    union {
        int64_t i;
        double f;
        uint64_t len;
        uint8_t raw[40];
    } u;
};
static_assert(sizeof(struct exec_cell) == 48);

/* The 40 bytes of val's relationship body, in its order. */
struct exec_rel {
    uint64_t graph, src, type, dst, rel_id;
};
static_assert(sizeof(struct exec_rel) == 40);

/* The 16 bytes of val's node body, in its order. */
struct exec_node {
    uint64_t graph, id;
};
static_assert(sizeof(struct exec_node) == 16);

/* The first bytes of a batch slab. Every offset is relative to the slab, so a batch moves by copying [0, heap_start +
 * heap_used). */
struct exec_batch {
    uint64_t morsel; /* source morsel ordinal: row identity (morsel, batch, row) */
    uint64_t batch;  /* ordinal of this batch in the morsel's output */
    uint32_t heap_start;
    uint32_t heap_used;
    uint32_t sel_off; /* u16 selection vector */
    uint16_t rows;
    uint16_t capacity;
    uint16_t n_cols;
    uint16_t n_sel;
    uint8_t has_sel;
    uint8_t pad;
    uint16_t temps;                      /* counts of temp large values its rows took since it was cleared */
    uint64_t unflat[EXEC_COLS_MAX / 64]; /* one bit per column group; all zero: every group is flat */
    uint8_t reserved[EXEC_BATCH_HDR_BYTES - 104];
};
static_assert(sizeof(struct exec_batch) == EXEC_BATCH_HDR_BYTES);

/* A runtime situation that an operator or function reports in cn_error_detail. Front ends map it to their language.
 * Values are appended and never reused. */
enum exec_detail : uint32_t {
    EXEC_DETAIL_NONE = 0,
    EXEC_DETAIL_INT_OVERFLOW,
    EXEC_DETAIL_DIV_ZERO,
    EXEC_DETAIL_ROW_COUNT_NEGATIVE,
    EXEC_DETAIL_ROW_COUNT_NOT_INTEGER,
    EXEC_DETAIL_ARG_TYPE,
    EXEC_DETAIL_ARG_VALUE,
    EXEC_DETAIL_NUMBER_OUT_OF_RANGE,
    EXEC_DETAIL_MAP_KEY_NOT_STRING,
    EXEC_DETAIL_INDEX_NOT_INTEGER,
    EXEC_DETAIL_OPERAND_TYPE,
    EXEC_DETAIL_PROPERTY_TYPE,
    EXEC_DETAIL_DELETED_ENTITY,
    EXEC_DETAIL_MERGE_NULL,
    EXEC_DETAIL_DELETE_CONNECTED,
    EXEC_DETAIL_UNIQUE,
    EXEC_DETAIL_NOT_NULL,
    EXEC_DETAIL_FOREIGN_KEY,
    EXEC_DETAIL_ENDPOINT_LABEL,
    EXEC_DETAIL_PROCEDURE_RESULT,
    EXEC_DETAIL_REGEX_SYNTAX,
    EXEC_DETAIL_NO_VALUE,
    EXEC_DETAIL_BULK_OVERFLOW,
    EXEC_DETAIL_MANDATORY_NO_MATCH,
    EXEC_DETAIL_NON_NULL_FIELD,
    EXEC_DETAIL_FIELD_INT_RANGE,
    EXEC_DETAIL_FIELD_CARDINALITY,
    EXEC_DETAIL_FILE_ACCESS,
    EXEC_DETAIL_FLOAT_OVERFLOW,
    EXEC_DETAIL_TEMPORAL_RANGE,
    EXEC_DETAIL_UNKNOWN_ZONE,
    EXEC_DETAIL_HOST_FUNCTION,
    EXEC_DETAIL_PROCEDURE_FAILED,
    EXEC_DETAIL_PARAMETER_MISSING,
    EXEC_DETAIL_COUNT
};

/* Up to three short strings that a front end's message template names (type name, bad value, range). They are kept in
 * the error's names[1..3] with their lengths in suggestion_len, each cut to 64 bytes on a character boundary. */
enum : uint32_t { EXEC_ERROR_ARGS = 3 };
struct exec_ctx;
/* Sets the statement's error to code and detail with args. Returns code. */
cn_status exec_error(struct exec_ctx *ctx, cn_status code, uint32_t detail, const cn_slice *args, uint32_t n_args);
/* Whether status is an expression's error on its values; it is taken back, for the caller to go on without a value. */
bool exec_error_taken(struct exec_ctx *ctx, cn_status status);
/* A term's id in graph, interned in the statement's transaction when it has none. CN_WAIT resumes as an expression's
 * function does. Needs the statement open (ctx->stmt). */
cn_status exec_eval_term_id(struct exec_ctx *ctx, uint64_t graph, const val_ref *term, uint64_t *id);

struct exec_lobs;   /* the statement's temp large-value table, owned by the api statement object */
struct exec_funcs;  /* the static registry and one database's host table */
struct exec_inline; /* an operator's inline sub-plans (exec_internal.h) */
struct io_source;   /* io.h */
struct io_sink;     /* io.h */
struct exec_stmt {
    alignas(8) uint8_t state[EXEC_STMT_BYTES]; /* in the statement's control slab; zeroed is closed */
};
struct exec_spool {
    alignas(8) uint8_t state[EXEC_SPOOL_BYTES]; /* a pc_queue of sealed segments; zeroed is closed */
};

/* The degree column of one snapshot, borrowed exclusively. It holds no edge or result rows. */
struct exec_degree_key {
    uint64_t snapshot, fold, graph, type, label, property, start_label;
    uint64_t direction, tag, pair;
};
struct exec_adj_cache {
    _Atomic bool busy;
    struct exec_degree_key key;
    struct run_ctx owner;
    struct pc_array *degrees;
    uint64_t base, loops;
};
void exec_adj_cache_close(struct exec_adj_cache *cache);
void exec_adj_evict(struct exec_adj_cache *cache);

/* Plain data that the caller fills, borrowed for the statement or compile task. */
struct exec_ctx {
    struct run_ctx run;
    _Atomic(uint64_t) *counts; /* BASE_COUNTS of the statement's changes; nullptr: not counted */
    struct exec_adj_cache *adj_cache;
    struct exec_adj_team *adj_team; /* nullptr while one instance runs */
    uint64_t adj_snapshot, adj_fold;
    struct sch *sch;
    struct sch_owner *owner;
    struct sch_wait_desc *wait; /* the running task's descriptor */
    struct txn *txn;            /* nullptr for a compile outside a transaction */
    struct plan_arena *arena;
    struct val_ctx *vals; /* in the control slab */
    struct exec_lobs *lobs;
    struct pc_array *compiled; /* the statement's compile cache by plan ref (exec_stmt_open sets it), or nullptr */
    const struct exec_funcs *funcs;
    cn_status (*param)(void *param_ctx, uint32_t index, val_ref *out); /* large ones as temp large values */
    /* The host source bound to parameter index (cn_bind_source), read on the worker through handoff. CN_ERR_ARGUMENT
     * when the parameter holds none. nullptr when the caller binds no host source. */
    cn_status (*host_source)(void *param_ctx, uint32_t index, struct io_source *out);
    /* The host sink bound to parameter index (cn_bind_sink). CN_ERR_ARGUMENT when the parameter holds none. Its write
     * and finish hand their bytes to the host thread: CN_WAIT with ctx->wait armed, then the same call again gives the
     * host's answer. Every sink given here gets its finish: one that the statement did not finish with commit gets
     * finish(false) from the host thread when the statement ends. nullptr when the caller binds no host sink. */
    cn_status (*host_sink)(void *param_ctx, uint32_t index, struct io_sink *out);
    /* Commits the statement's writes so far and goes on in a new transaction, which ctx->txn then names. CN_WAIT with
     * ctx->wait armed: call again. nullptr when the statement cannot commit as it goes: inside an explicit transaction
     * or under PROFILE. */
    cn_status (*commit_point)(void *param_ctx);
    void *param_ctx;
    struct io_fs *fs;    /* the database's file-access setting and grants; nullptr: statements touch no file */
    void *host;          /* the database's host object, which procedures such as alg's read their environment through */
    uint64_t seed;       /* read once at statement start */
    uint64_t rand_state; /* follows the statement between worker turns */
    uint64_t identity_start; /* first ordinal for a source, batch or Apply chunk */
    uint64_t closed;      /* statements closed on this context, so a worker's per-statement state sees the next one */
    int64_t clock_utc_ns; /* read once at statement start */
    int32_t clock_offset_s;
    uint16_t clock_zone;
    uint8_t autocommit; /* the statement runs in its own transaction: a procedure may refuse otherwise */
    uint8_t profile;    /* PROFILE: each operator call is timed; without it the statement reads no clock for them */
    uint8_t read_only;  /* the plan holds no write: an operator that needs no more input ends it (exec_input_done) */
    uint8_t serial;     /* an expression needs statement-local order or a host callback */
    uint32_t n_workers;
    void *eval;                     /* the running expression evaluation, nullptr outside one */
    uint64_t names_added;           /* names this statement interned: a name an expression missed is looked up again */
    struct exec_inline *subqueries; /* the holder of the inline sub-plans the running evaluation calls, or nullptr */
    struct exec_stmt *stmt;         /* the open statement, which exec_stmt_open sets */
    /* The function or step running, as the error tables key it ("trim", "trim:local"); set around each call. */
    cn_slice func;
    /* The registry entry of the scalar function or table procedure that is running, set around its call. A host adapter
     * that serves several registrations finds its own definition by the exec_func_id of this entry. */
    const struct func_entry *entry;
    /* The key of the last exec_error, NUL-terminated, "" outside a function. It is the func argument of
     * lang_error_find. */
    char error_func[EXEC_FUNC_KEY_BYTES];
    struct exec_effect *effects; /* the open SideEffect collections, which cap() reads (exec_effect.c) */
};

struct run_ctx *exec_ctx_run(struct exec_ctx *ctx);

/* Batches. */
/* Lays out an empty batch in a slab for n_cols columns, with a capacity set by the fixed row width. cols holds n_cols
 * definitions or, for a wide schema (above EXEC_COLS_MAX), those of its first EXEC_COLS_MAX - 1 columns. The rest live
 * in the overflow column, each value with its own tag. */
cn_status exec_batch_init(struct exec_batch *dest, const struct exec_col_def *cols, uint32_t n_cols, uint64_t morsel,
                          uint64_t batch);
void exec_batch_clear(struct exec_batch *batch); /* no rows; same layout */
/* Appends a row. Returns CN_OK, or CN_PENDING when the batch is full (emit, then append again). A row above
 * EXEC_ROW_BYTES_MAX has its variable cells spilled to temp large values first. Counts a reference on each large value
 * it stores. */
cn_status exec_row_append(struct exec_ctx *ctx, struct exec_batch *batch, const val_ref *cells, uint32_t n);
/* Cell by cell, for readers that decode a column at a time (io): begin, set each column once, end. Unset cells are
 * null. cell_set spills like exec_row_append. row_end returns CN_PENDING when the row does not fit (emit, then fill it
 * again). A wide row sets its overflow columns (from EXEC_COLS_MAX - 1) in increasing order. */
cn_status exec_batch_row_begin(struct exec_batch *batch);
cn_status exec_batch_cell_set(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t col, const val_ref *value);
cn_status exec_batch_row_end(struct exec_ctx *ctx, struct exec_batch *batch);
void exec_batch_row_abort(struct exec_ctx *ctx, struct exec_batch *batch);
/* out borrows the batch until it is cleared or released. get takes a column held as a physical one. read takes any
 * column, with out borrowing buf (FMT_INLINE_VALUE_MAX bytes) for a value read from a large overflow body. */
void exec_cell_get(const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out);
cn_status exec_cell_read(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t col, uint32_t row, uint8_t *buf,
                         val_ref *out);
struct exec_cell *exec_col_cells(struct exec_batch *batch, uint32_t col);
uint64_t *exec_col_fixed(struct exec_batch *batch, uint32_t col);
struct exec_rel *exec_col_rel(struct exec_batch *batch, uint32_t col);
struct exec_node *exec_col_node(struct exec_batch *batch, uint32_t col);
/* The column's exec_col_kind, or 0 for a column the batch keeps in its overflow column. */
uint8_t exec_col_kind_of(const struct exec_batch *batch, uint32_t col);
uint64_t *exec_col_valid(struct exec_batch *batch, uint32_t col);
uint64_t *exec_col_bound(struct exec_batch *batch, uint32_t col);
uint16_t *exec_batch_sel(struct exec_batch *batch);
uint32_t exec_batch_bytes(const struct exec_batch *batch);
/* The bytes of a batch that hold something, piece i of them in slab order: the header, the directory, each column's
 * cells of the rows in use and then its bitmaps, the selection, the heap. False past the last. Every piece is placed by
 * the header and the directory alone, so a reader fills a slab piece by piece. The reader checks each offset and length
 * against the slab, because nothing here does. */
bool exec_batch_span(const struct exec_batch *batch, uint32_t i, uint32_t *off, uint32_t *len);
/* CN_ERR_CORRUPT_TEMP for a header, directory or offsets that the writer would not produce. Used for spooled
 * batches. */
cn_status exec_batch_check(const struct exec_batch *batch, uint32_t len, struct base_error *err);
/* Gives back the references the batch's cells hold; the slab stays the caller's. */
void exec_batch_unref(struct exec_lobs *lobs, struct exec_batch *batch);

/* Temp large values: reference counts per statement, indexed by first temp page. */
cn_status exec_lobs_open(struct exec_lobs **out, struct run_ctx *ctx);
cn_status exec_lob_ref(struct exec_lobs *lobs, const lob_loc *loc);
/* A large value that the statement's owner keeps beyond this execution (a parameter): ref and unref leave it alone, and
 * close does not drop it. */
cn_status exec_lob_foreign(struct exec_lobs *lobs, const lob_loc *loc);
void exec_lob_unref(struct exec_lobs *lobs, const lob_loc *loc); /* drops at zero; a failure keeps it until close */
uint64_t exec_lobs_live(const struct exec_lobs *lobs);           /* the temp large values the table counts */
void exec_lobs_close(struct exec_lobs *lobs);                    /* drops every value still counted */

/* A procedure's output cell built across turns: an inline value is copied into bytes, so no page stays pinned past
 * the turn, and a large one holds a reference in the statement's lobs. */
struct exec_held {
    struct val_builder builder;
    val_ref value;
    bool open;
    uint8_t bytes[FMT_INLINE_VALUE_MAX];
};
cn_status exec_held_begin(struct exec_ctx *ctx, struct exec_held *held, uint8_t tag);
cn_status exec_held_end(struct exec_ctx *ctx, struct exec_held *held);
void exec_held_close(struct exec_ctx *ctx, struct exec_held *held);

/* Spools: queues of sealed temp segments, readable again from the first in TMP_REWINDABLE mode. */
cn_status exec_spool_open(struct exec_spool *spool, struct exec_ctx *ctx, enum tmp_mode mode);
cn_status exec_spool_write(struct exec_spool *spool, const struct exec_batch *batch);
cn_status exec_spool_seal(struct exec_spool *spool);                         /* ends the current segment; idempotent */
cn_status exec_spool_read(struct exec_spool *spool, struct exec_batch *out); /* CN_EOF after the last sealed segment */
cn_status exec_spool_rewind(struct exec_spool *spool);                       /* TMP_REWINDABLE only */
/* The first batch written, read without moving the reader. CN_EOF for a spool with no sealed batch. */
cn_status exec_spool_first(struct exec_spool *spool, struct exec_batch *out);
void exec_spool_park(struct exec_spool *spool); /* closes the reader, keeps segment and offset */
/* Right after open: bytes that fit in one slab stay in it, read in place of a reader's window, until a park. */
void exec_spool_hold(struct exec_spool *spool);
void exec_spool_close(struct exec_spool *spool); /* every segment dropped; safe zeroed */

/* Operators. */
typedef struct exec_op exec_op;
/* push: CN_OK consumed, CN_PENDING call again with the same input, CN_WAIT, CN_CALL, error. finish: CN_OK call again,
 * CN_EOF done, CN_PENDING, CN_WAIT, CN_CALL, error. CN_ERR_NO_FRAME: nothing changed, and it is called again. */
typedef struct exec_vtab {
    cn_status (*open)(exec_op *, struct exec_ctx *);
    cn_status (*push)(exec_op *, struct exec_batch *input);
    cn_status (*finish)(exec_op *);
    cn_status (*park)(exec_op *);   /* all state above the control block to temp; idempotent */
    cn_status (*unpark)(exec_op *); /* what the next call needs */
    void (*close)(exec_op *);       /* safe on a half-opened or parked operator; never writes the error */
} exec_vtab;

enum : uint32_t {
    EXEC_OP_BLOCKING = 1u << 0,    /* reads its whole input before its first output */
    EXEC_OP_KEEPS_ORDER = 1u << 1, /* output in input order (Apply's whole-chunk rule) */
    EXEC_OP_WRITES = 1u << 2,      /* one instance */
    EXEC_OP_SEQUENCE = 1u << 3,    /* row_order SEQUENCE: one instance */
    EXEC_OP_PARK_INPUT = 1u << 4,  /* can park during its input */
    EXEC_OP_SUBPLANS = 1u << 5,    /* drives sub-plans with exec_subplan_call */
    EXEC_OP_PARALLEL = 1u << 6,    /* may run as several instances */
    EXEC_OP_GROWS = 1u << 7,       /* takes a share of the grant above its stage's minimums: slabs_extra */
    EXEC_OP_HOLDS = 1u << 8,       /* keeps its state while it gives output: the cut after its stage is whole */
};

struct exec_op_decl {
    uint16_t min_slabs; /* at most EXEC_OP_MIN_MAX */
    uint16_t want_slabs;
    uint32_t flags;
    struct plan_effects effects; /* the kind's default; plan nodes add their own */
};

/* The control block: 512 bytes, in the control slab while its stage runs. */
struct exec_op {
    const exec_vtab *vt;
    struct exec_stmt *stmt;
    plan_ref node;
    uint32_t id;
    uint16_t kind;
    uint16_t slabs_held;
    uint16_t slabs_budget;
    uint8_t phase;
    uint8_t flags;
    uint16_t slabs_extra; /* an allowance: slabs of the admitted grant the operator may take beyond its minimum */
    uint8_t pad[2];
    alignas(8) uint8_t priv[EXEC_CTRL_BYTES - 40];
};
static_assert(sizeof(struct exec_op) == EXEC_CTRL_BYTES);

struct exec_ctx *exec_op_ctx(exec_op *oper);
/* Slabs within the operator's budget. CN_ERR_INTERNAL past its declared minimum unless grown. */
cn_status exec_op_slab(exec_op *oper, mem_slab *out);
void exec_op_slab_put(exec_op *oper, mem_slab slab);
bool exec_op_grow(exec_op *oper, uint32_t extra_slabs); /* false: use the disk path */
/* The current output batch at the operator's boundary, laid out for its output schema. */
struct exec_batch *exec_out(exec_op *oper);
/* Hands the output batch on: CN_OK with a fresh one ready, CN_PENDING when no free slot is left (return it). */
cn_status exec_emit(exec_op *oper);
/* Asks the driver to run child sub-plan `child` with arg as its Argument source, writing rows tagged with outer-row ids
 * to out. Returns CN_CALL, which the operator returns unchanged. */
cn_status exec_subplan_call(exec_op *oper, uint32_t child, struct exec_spool *arg, struct exec_spool *out);

/* Registers the operators of layer 14, io and opt before the workers start. Kinds are plan.h's PLAN_OP_* values. io
 * registers nothing. ld registers PLAN_OP_COPY_FROM and PLAN_OP_FILE_WRITE, which writes every export format through
 * io_writer. */
cn_status exec_op_register(uint16_t op_kind, const exec_vtab *vtab, const struct exec_op_decl *decl);
/* Never nullptr for a kind that runs. */
const struct exec_op_decl *exec_op_decl_get(uint16_t op_kind);

/* Statements. The stage list never changes the rows: the same plan gives the same result at every grant and N. */
cn_status exec_stage_plan(struct plan_arena *arena, const struct exec_funcs *funcs, plan_ref physical_root,
                          uint32_t grant_slabs, plan_ref *stage_list); /* also the EXPLAIN dry run */
cn_status exec_stmt_open(struct exec_stmt *stmt, struct exec_ctx *ctx, plan_ref physical_root, uint32_t grant_slabs);
/* One turn. CN_OK means more work, CN_WAIT that the descriptor is armed (SCH_WAIT), CN_PENDING that a result batch is
 * ready, and CN_EOF that all rows were given and every write and end-of-statement check is done. Otherwise returns the
 * statement's error. Never CN_CALL. */
cn_status exec_stmt_turn(struct exec_stmt *stmt);
/* Takes the ready result batch. Its slab and large-value references become the caller's. */
cn_status exec_result_take(struct exec_stmt *stmt, mem_slab *out);
/* Brings an idle statement to its parked floor, in turns. done is set when only control and result slabs remain. */
cn_status exec_stmt_park_step(struct exec_stmt *stmt, bool *done);
void exec_stmt_close(struct exec_stmt *stmt); /* cancels and waits for instances; frees all; safe zeroed */
/* A commit point inside a statement (COPY batch_rows), in two halves around the commit the caller makes. prepare
 * flushes every registered index and runs the end-of-statement checks in ctx->txn (CN_WAIT: call again). resume is
 * called once ctx->txn is the new transaction with its statement begun. It opens the store's statement state and
 * registers the indexes again. */
cn_status exec_stmt_commit_prepare(struct exec_stmt *stmt);
cn_status exec_stmt_commit_resume(struct exec_stmt *stmt);

/* node is the plan node of the operator. The counts of an operator of the sub-plan frame are added up over its runs. */
struct exec_op_stats {
    uint32_t stage;
    plan_ref node;
    uint64_t rows_in, rows_out, turns, cpu_ns, io_wait_ns;
    uint64_t temp_written, temp_read;
};
/* The root frame's operators, then those of the sub-plan frames that ended. */
cn_status exec_stmt_profile(struct exec_stmt *stmt, cn_status (*emit)(void *ctx, const struct exec_op_stats *),
                            void *emit_ctx);

/* Expressions: postfix programs in arena pages, run row by row. */
struct exec_expr {
    alignas(8) uint8_t state[64];
};
cn_status exec_expr_open(struct exec_expr *compiled, struct exec_ctx *ctx, plan_ref expr);
/* out borrows the worker's scratch until the next call; a result above 1,000 bytes is a counted temp large value. */
cn_status exec_expr_eval(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, val_ref *out);
cn_status exec_expr_test(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, int8_t *tri);
/* The first gives the function of an expression that is a call, else nullptr. The second gives that call's arguments
 * without running it. */
cn_status exec_expr_root_call(struct exec_expr *expr, const struct func_entry **entry, uint32_t *argc);
cn_status exec_expr_args(struct exec_expr *expr, const struct exec_batch *input, uint32_t row, val_ref *args,
                         uint32_t argc);
void exec_expr_close(struct exec_expr *expr);
/* An element value of its n ids: graph and id of a node; graph, src, type, dst and rel_id of a relationship. */
static inline val_ref exec_element(uint8_t tag, const uint64_t *ids, uint32_t n)
{
    val_ref value = {.tag = tag};
    for (uint32_t i = 0; i < n; i++) base_put_le64(value.u.raw + 8 * (size_t)i, ids[i]);
    return value;
}
/* n bytes for a function's result, live until the running expression evaluation ends. CN_ERR_UNSUPPORTED when the
 * evaluation's byte area is full, CN_ERR_INTERNAL outside an evaluation. */
cn_status exec_func_bytes(struct exec_ctx *ctx, uint32_t n, uint8_t **out);
/* The RDF term of a parsed literal, as a SPARQL constant of it is: STRLANG's for a language tag (lang is a string),
 * else STRDT's (datatype is an IRI, and a null datatype is a plain string), whose error keeps the exact literal. Runs
 * outside an expression. out borrows the worker's scratch until the next evaluation. CN_WAIT while the datatype is
 * interned, armed on ctx->wait: call again with the same arguments. Needs the statement (ctx->stmt). */
cn_status exec_literal_term(struct exec_ctx *ctx, const val_ref *lexical, const val_ref *datatype, const val_ref *lang,
                            val_ref *out);

/* Function registry. */
typedef cn_status exec_func_fn(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out);
/* Every call is made with ctx->entry set to the aggregate's registry entry, as around a scalar call. */
struct exec_agg_vtab {
    uint32_t state_bytes; /* at most SORT_COMBINE_MAX */
    void (*init)(struct exec_ctx *, uint8_t *state);
    cn_status (*step)(struct exec_ctx *, uint8_t *state, const val_ref *args, uint32_t n);
    cn_status (*merge)(struct exec_ctx *, uint8_t *state, const uint8_t *other);
    /* A temp large value in out comes with one count for the caller, apart from any the state keeps. */
    cn_status (*finalize)(struct exec_ctx *, const uint8_t *state, val_ref *out);
    cn_status (*empty)(struct exec_ctx *, val_ref *out); /* the plan's empty_agg value */
    /* Optional, for a state that owns memory, temp streams or pointers. close releases it after finalize and on
     * failure. park writes the state to image and releases it, and unpark reads it back. Without park and unpark the
     * state's bytes are copied as they are. */
    void (*close)(struct exec_ctx *, uint8_t *state);
    cn_status (*park)(struct exec_ctx *, uint8_t *state, struct tmp_stream *image);
    cn_status (*unpark)(struct exec_ctx *, uint8_t *state, struct tmp_reader *image);
    /* Optional: step for n rows at once when the one argument is a fixed-width vector. values[r] is the argument of
     * row r, valid's bit r is 0 where it is null; rows lists the n rows to take in order (nullptr: rows 0 to n - 1);
     * tag is FMT_TAG_INTEGER (int64 bits) or FMT_TAG_FLOAT (double bits). For a function called without an argument
     * (count(*)), values and valid are nullptr. The state afterwards is exactly the state n calls of step in that
     * order leave. false, with the state unchanged, when it cannot say that for these rows. */
    bool (*step_fixed)(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows, uint32_t n,
                       uint8_t tag);
};
/* Procedures (FUNC_PROCEDURE_TABLE): impl is an exec_proc_fn, called once per input row with its argument values, and
 * again with the same values while it returns CN_PENDING or CN_WAIT. CN_OK ends the row. Each output row goes through
 * sink->row as the procedure's outputs in declared order, which the operator maps to its YIELD columns. CN_PENDING from
 * row means the row was not taken: the procedure keeps its place in sink->state (zeroed before each input row) and
 * returns CN_PENDING. A procedure holding resources between calls sets sink->cleanup, which runs when the operator
 * closes before the row's CN_OK. A FUNC_EXPLAINS procedure called with detail set yields no row. It writes how it would
 * run into detail (at most detail_cap bytes, the length in detail_len), and an argument that is not known before the
 * run comes as FMT_TAG_UNBOUND. */
enum : uint32_t { EXEC_PROC_STATE_BYTES = 4096 };
struct exec_proc_sink {
    cn_status (*row)(struct exec_proc_sink *sink, const val_ref *values, uint32_t n);
    void (*cleanup)(struct exec_ctx *ctx, uint8_t *state);
    uint8_t *state;
    uint64_t graph; /* the statement's bound graph, plan_procedure_call.graph */
    char *detail;
    uint32_t detail_cap, detail_len;
    uint32_t extra; /* FUNC_GROWS: the slabs of the grant the call may take beyond its min_slabs */
};
/* The EXPLAIN detail of a ProcedureCall node whose procedure is FUNC_EXPLAINS. *len is 0 for none. */
cn_status exec_proc_explain(struct exec_ctx *ctx, plan_ref node, char *out, uint32_t cap, uint32_t *len);
typedef cn_status exec_proc_fn(struct exec_ctx *ctx, const val_ref *args, uint32_t n, struct exec_proc_sink *sink);
struct func_column {
    const char *name;
    uint32_t name_len;
    uint32_t types; /* plan_type tag mask */
};
enum func_kind : uint8_t {
    FUNC_SCALAR = 1,
    FUNC_AGGREGATE,
    FUNC_AGGREGATE_COLLECTING,
    FUNC_PROCEDURE_TABLE,
    FUNC_PROCEDURE_OPERATOR, /* runs as op_kind: Algorithm, Analyze */
};
enum func_error_rule : uint8_t {
    FUNC_ERR_NEVER = 0,   /* raises no runtime error */
    FUNC_ERR_ON_ARGUMENT, /* only for argument values: no move past a filter */
    FUNC_ERR_ANY,         /* may fail on any call */
};
enum func_side_effect : uint8_t { FUNC_FX_NONE = 0, FUNC_FX_READS, FUNC_FX_WRITES };
enum : uint8_t {
    FUNC_DETERMINISTIC = 1u << 0, /* the same value for the same arguments in one statement, its clock included */
    FUNC_NULL_IN_NULL_OUT = 1u << 1,
    FUNC_READS_CLOCK = 1u << 3,
    FUNC_READS_RANDOM = 1u << 4,
    FUNC_EXPLAINS = 1u << 5, /* a procedure that tells EXPLAIN how it will run (exec_proc_sink.detail) */
    FUNC_HOSTED = 1u << 6,   /* a procedure the host registered (cn_register_table_procedure); CALL --list names it */
    FUNC_GROWS = 1u << 7,    /* a procedure that takes a share of the grant above its stage's minimums */
};
/* 96 bytes. Static and read-only for built-ins, in one database's table for host registrations. */
struct func_entry {
    const char *name;
    const void *impl; /* exec_func_fn, struct exec_agg_vtab, a host definition, or nullptr for an operator */
    uint32_t name_len;
    uint32_t langs;        /* one bit per cn_lang */
    uint32_t arg_types[8]; /* plan_type tag masks; arguments past 8 use the last */
    uint32_t result_types;
    uint16_t argc_min;
    uint16_t argc_max; /* UINT16_MAX: variadic */
    uint16_t op_kind;  /* FUNC_PROCEDURE_OPERATOR: the PLAN_OP_* it binds to; else 0 */
    uint8_t kind;
    uint8_t error_rule;
    uint8_t side_effect;
    uint8_t flags;
    uint8_t min_slabs; /* a table procedure's, its call's own slab included; 0: ProcedureCall's exec_op_decl */
    uint8_t pad;
    const struct func_column *outputs; /* procedures */
    uint16_t n_outputs;
    uint8_t reserved[6];
    const struct func_column *args; /* argc_max names and types, or nullptr: a call may name its arguments */
};
static_assert(sizeof(struct func_entry) == 96);

/* CN_ERR_NOT_FOUND when no entry has the name for lang and argc. */
cn_status exec_func_find(const struct exec_funcs *funcs, uint32_t lang, cn_slice name, uint32_t argc,
                         const struct func_entry **out);
/* The built-ins and one database's host table, in one slab of account and one more per MEM_SLAB_BYTES / 96 host
 * entries. Host entries are appended, never removed, so an id stays valid for every statement prepared before a later
 * registration. */
cn_status exec_funcs_open(struct exec_funcs **out, mem_runtime *runtime, mem_account account);
void exec_funcs_close(struct exec_funcs *funcs);
/* The registry id that the binder stores (plan_expr CALL arg, plan_agg_item func), and back. nullptr past the last. */
uint32_t exec_func_id(const struct exec_funcs *funcs, const struct func_entry *entry);
const struct func_entry *exec_func_get(const struct exec_funcs *funcs, uint32_t id);
/* Whether every row of a statement gets the same value from the call: a deterministic function (the statement's clock
 * included) of constants, parameters, and lists and maps of them. The executor evaluates such a call once, at the first
 * row that needs it. */
cn_status exec_call_fixed(struct plan_arena *arena, const struct exec_funcs *funcs, const struct plan_expr *call,
                          bool *fixed);
/* Whether an aggregate item without DISTINCT and ORDER BY keeps a fixed state in a fanout row that already holds
 * *fixed_len bytes of states: it merges and still fits. Adds its state to *fixed_len when it does. */
bool exec_agg_fixed(const struct exec_agg_vtab *vtab, uint32_t *fixed_len);
/* Whether the aggregate is a count: of its rows whatever its argument, or of the rows whose one argument is not null
 * (every row when it has no argument). 0 for any other function. */
enum : uint8_t { EXEC_COUNTS_ROWS = 1, EXEC_COUNTS_VALUES };
uint8_t exec_agg_counts(const struct func_entry *entry);
bool exec_agg_integer_sum(const struct func_entry *entry);
/* Whether the aggregate's result is one of the values it was stepped with, the same at every split of its input: min
 * and max. A state then folds into another as one step with the value its finalize gives, and a hash group hands it on
 * as that value. Such a state owns its value's temp large value. A hash group holds at most EXEC_AGG_CHOSEN_MAX of them
 * beside its fixed states. */
bool exec_agg_chooses(const struct exec_agg_vtab *vtab);
enum : uint32_t { EXEC_AGG_CHOSEN_MAX = 8 };
/* The aggregate that stands for such a count over an operator that gives row counts in place of rows
 * (PLAN_PARAM_COUNT): the sum of its one integer argument, 0 over no row. */
const struct func_entry *exec_agg_row_sum(void);
/* api, for cn_register_*: CN_ERR_ARGUMENT if the name is already registered or min_slabs is above EXEC_OP_MIN_MAX;
 * mem_slab_get's status if the entry requires one more slab and that the account's grant doesn't cover it. */
cn_status exec_func_register(struct exec_funcs *funcs, const struct func_entry *entry);

/* CREATE of a full-text or vector index (fts, vec), set once per process for CAT_INDEX_FTS and CAT_INDEX_VEC before the
 * workers start. spec turns the OPTIONS value (null when absent) into the descriptor's spec bytes, at most cap, and
 * refuses a bad option with CN_ERR_ARGUMENT in ctx's error. The build runs in a state of EXEC_INDEX_BUILD_BYTES. */
enum : uint32_t { EXEC_INDEX_BUILD_BYTES = 4096 };
struct exec_index_kind {
    cn_status (*spec)(struct exec_ctx *ctx, const val_ref *options, uint8_t *out, uint32_t cap, uint32_t *len);
    cn_status (*build_open)(void *build, struct exec_ctx *ctx, const struct cat_index *index);
    cn_status (*build_step)(void *build, struct sch_wait_desc *wait, bool *done);
    void (*build_close)(void *build);
};
void exec_index_kind_set(uint8_t index_kind, const struct exec_index_kind *kind);

#endif
