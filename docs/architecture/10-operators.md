# Operators and spilling

## Responsibilities

- Define the batch format, the operator contract, and how a plan of any shape and nesting runs inside a statement's grant.
- Provide the three shared spill mechanisms that every operator uses: temp streams (`tmp`), the external sorter (`sort`) and paged containers (`pc`).
- List every physical operator with its minimum grant and its disk path.
- Keep results identical for every RAM limit and thread count.

## Batch and row format

- A batch is one slab: a 256-byte header, a column directory, column vectors with their bitmaps, a selection vector and a heap. The header holds the row count, the capacity, the column count, the selection count, the heap start and use, the row identity, and one bit per column group (the columns one operator added together, such as the neighbour and relationship columns of one `Expand`): flat (0) or unflat (1). Every operator produces and accepts flat groups only (D-FLATBATCH), and `exec_batch_check` refuses an unflat one. A batch may have no column: it then holds only its rows, up to 1,024, which is the row an `Argument` without a caller gives.
- The directory holds 8 bytes per physical column: the vector's offset in the slab, its kind, its flags and its group. A column vector is one of four kinds: fixed 8-byte cells (integers, floats, node ids, booleans, temporal heads); 48-byte cells (`struct exec_cell`: tag, heap offset, and the inline body or the 40-byte `lob_loc` of a large value); relationship cells of 40 bytes (`graph`, `src`, `type`, `dst`, `rel_id`); or node cells of 16 bytes (`graph`, `id`) for a column whose type is a node alone. A row that has only fixed columns is appended by column (`exec_rows_repeat`): the cells of an input row stored n times, then the cells of the new columns, with no value in between. Each column has a validity bitmap, and SPARQL columns have a second "bound" bitmap. Every offset is relative to the slab, so a batch is spooled and read back by copying its used bytes, `[0, heap_start + heap_used)`.
- A temp large value takes at least one 64 KiB extent of temp, so a batch is full once its rows have taken 64 counts of temp large values, whatever room it has left. A stream of computed large values therefore holds a few MiB of temp per batch, not one extent per row of a full batch.
- A batch has at most 512 physical columns, and a row at most 65,535 logical ones. A wider schema keeps its first 511 columns as physical columns and carries the rest in the last one, the overflow column: its body lists the non-null columns in increasing order, each as its index (u16) and its value (tag and body as in a sorter record, so it holds unbound and large values), and is a temp large value when it exceeds 1,000 bytes or would push the row past 32,768 bytes. A row sets its overflow columns in increasing order; while it is open the body grows in the heap and, past 1,000 bytes, streams into a temp large value whose writer sits at the top of the slab (a wide batch's capacity leaves room for it). Readers find a column by walking the body (`exec_cell_read`); copies walk it once, and so does an operator that reads a row's columns in increasing order (`Result`, `Union`, an inline sub-plan's argument row), through `exec_row_read`. A large body that names temp large values holds their references itself and gives them back when it is dropped. Code that moves whole rows (spools, sorter records) carries the body as one cell.
- A row is at most 32,768 bytes, fixed cells, bitmaps and variable bytes together. Capacity is `rows = clamp(usable / fixed_row_width, 1, 1,024)`, and the heap is packed by actual bytes: a row enters the batch only if it fits what is left. Values up to 1,000 bytes live in the heap; a larger value is a `LOB_REF` into the temp file or the database, never bytes in the batch. When a row passes 32,768 bytes, its variable cells are written, largest first, to temp large values until it fits; a batch that already holds rows is closed first. So every row, with a sort key of at most 32,000 bytes, fits one sorter record. Result spools and stage spools use the same rule, since they hold batches.
- A selection vector (`u16` indexes) marks live rows. `Filter` and `UniqueRels` write the rows they keep as their input batch's selection and hand that batch on as their output (`exec_pass_ok`, `exec_pass`: the driver swaps the two slabs), when they are not the last operator of their stage, their output batch is empty and both batches have one layout; else they copy the rows. Every operator reads its input through `exec_live_count` and `exec_live_row`. The last operator of a stage never passes a batch on, so a spooled batch, a sub-plan's rows and a result batch have no selection.
- A spool record is a `u32` length and then the batch's pieces in slab order: the header, the directory, each column's cells for the rows in use and its bitmaps, the selection indexes, the heap bytes in use (`exec_batch_span`). For a single consecutive vector of nodes in one graph, an eager spool can set bit 31 of the length and store just the first node in the vector span. The low bits give the expanded length. The reader reconstructs the ids in order and leaves the other spans intact. A batch of 23 rows in a slab laid out for 112 takes the bytes of 23 rows, so a stage that hands on batches that are not full, as `AggFanout` does after each input batch, fills temp space by its rows and not by its batch count. The reader puts each piece at its offset in its own slab, checking every offset and length against the slab, then runs `exec_batch_check`.
- A row's identity is `(morsel, batch, row)`: `morsel` is the ordinal of the source morsel the row came from, assigned by the pipeline's source in a deterministic order (key ranges split at inner-page boundaries in key order; one morsel per input chunk of a pipeline that starts at a spool); `batch` is the ordinal of the batch among those the pipeline produced from that morsel; `row` its index in the batch. A batch holds rows of one morsel only. One instance processes a whole morsel, so the identity depends on the data and the plan, never on `N` or the grant. A blocking operator's output starts a new source: its morsel is 0 and its batches are numbered in output order. Where an operator must order by identity (a sorter's tie order, `collect` without an order key), it appends `morsel` and `batch` as 8-byte big-endian and `row` as 2 bytes to the key, and passes the sorter its own add counter as `seq`.

## Temp large values

Every temp large value made during a statement (a spilled cell, a computed value above 1,000 bytes, a parameter, a `collect` result) has a reference count in the statement's large-value table: a sparse `pc_array` of 48-byte entries `{count u32, flags u32, lob_loc}` indexed by the value's first temp page. A batch, a spool segment, a sorter or a result batch that holds a reference to it counts one; copying a cell into another row adds one; dropping the holder subtracts one; the value is dropped at zero. The table belongs to the statement object of the API and closes when the statement is closed and its last result batch is released, dropping every value still counted. A value the statement's owner keeps beyond one execution (a parameter above 1,000 bytes) is entered as foreign (`exec_lob_foreign`) when the execution starts: counting and uncounting leave it alone and the table's close does not drop it. A failed count update keeps the value until the table closes. The count of a value an expression evaluation makes is the evaluation's, and the entry is marked made (`flags` bit 1; bit 0 marks an overflow body): the evaluation gives the count back at its end for every value it made but its results, a loop (`reduce`, a comprehension, a quantifier) at each item for every value it made but the accumulator, and `Project` for the results once the output row holds its own counts, so computed large values that stream through hold temp only while a batch names them. A value any count of which was given back by its holder is no longer marked, and a value built for a state that outlives the evaluation (`fn_out_keep`) never is.

## Expressions

A guard jumps past the remaining operands of `AND` at false, of `OR` at true and of `coalesce` at the first non-null value. A null boolean operand leaves the result undecided. The vector evaluator takes a guarded expression only when evaluating the other lanes cannot raise an error.

A statement indexes the constant and parameter lists of `IN` in a paged hash table. The table keeps normalized keys, checks the full bytes on collisions and records whether the list contains null. Modes and values whose equality needs an element comparison use the list iterator. An indexed seek over a list uses the same table to skip duplicate probes.

A `REDUCE` that starts with a list literal and reads its accumulator only as the left operand of an append to another list literal builds one list in input order.

An expression is compiled at operator open into a postfix program in compile-arena pages (at most 2 pinned while one row is evaluated, none between calls), in blocks of up to 126 steps of 32 bytes, the last one the size of its steps. Evaluation is row by row; the value stack lives in the worker's expression scratch slab (`SCH_SCRATCH_EXPRESSION`) as a window of 1,638 values whose lower half moves to a `pc_stack` when it fills and comes back when the window runs empty, and the compile walk's frames continue in a `pc_stack` the same way, so a 100,000-term expression has no depth limit. The second half of the slab holds the bytes of inline values: each stack slot records where the bytes of its evaluation began, and a step that pops values gives back every byte since the first one's mark except its result's, so the area holds only the values still on the stack. A `LIST` of more than 8 items adds each item to a builder as soon as it is evaluated; a `LIST` whose one item is a `LIST` of at most 8 items is a level of that list's step, which works out every level's size first and writes the heads outward in, so a list nested 10,000 deep is written once instead of copied at each level; and a `MAP` of more than 64 entries is built 64 entries at a time and joined (a later entry of a key wins), so neither has a size limit. One step's arguments are contiguous on the stack: a call with more arguments than the window holds, or live inline values above 32 KiB together (each is at most 1,000 bytes), is refused with `CN_ERR_UNSUPPORTED`. An operator may keep bytes in a worker scratch slab only until its next store call (decode scratch) or its next expression evaluation or compile (expression scratch), and never past the end of its turn; anything it needs longer goes into a slab of its own or its output cells. A result above 1,000 bytes is written to a temp large value. Cancellation is checked every 4,096 program steps and every 1 MiB inside one value operation.

The builtin functions and aggregates live in `exec_fn_*.c` and `exec_agg_*.c`, one row table per file after the operator rows of `exec_func.c`; 15-opencypher.md lists the openCypher ones. A result is built through `fn_out` and read through `fn_iter`, `fn_text` and `fn_cps`, which move to a temp large value past an inline one, so no function has a size cap. A collecting aggregate keeps its list in an `fn_out` in its state; the percentiles select their ranks by streaming passes over that list instead of sorting it.

Runtime errors carry one engine detail code of `enum exec_detail` (exec.h; values are appended and never reused); operators and functions never name a language. Each front end maps details to its language (13-parser-binder.md).

- A predicate in Cypher's mode that is one comparison, or one `AND` of up to four, between integer columns, `id()` of node columns and integer constants is also kept as vector tests (`exec_expr_vec`). `Filter` and `HashJoin` test a row from the column vectors when the batch holds those columns as fixed integer and node vectors without a bound bitmap (`exec_vec_fits`), and run the program otherwise. A row passes exactly when the program gives true, and such a program raises no error.
- A column's kind belongs to the batch, not to the plan. A plan column laid out as a cell column may arrive, for one batch, as a `FIXED8` vector of integers, floats or booleans with its null bits. A node `Scan` gives its property columns that way. Every reader takes the kind from the batch's directory. An operator that reads vectors directly checks the kind and flags per batch and keeps the row path for every other batch. An operator that builds rows of its own lays them out as the plan says. `exec_pass_ok` lets such a batch stand in for the planned one (`exec_batch_same_layout`).
- Batch evaluation (`exec_vec.c`). `exec_vprog_open` turns a compiled expression into at most 16 postfix steps when it holds only columns, `id()` of a column, integer, float, boolean and null constants, the six comparisons, `+ - * / %` and unary minus, `AND`, `OR`, `NOT`, `IS NULL` and `IS NOT NULL`, in Cypher's mode, with a value stack of at most 5. `exec_vprog_select` and `exec_vprog_values` run it over the rows asked for in chunks of 64: a register is 64 values and a 64-bit null mask, a boolean two masks (true, known), so three-valued logic is bit operations and the selected rows are the set bits. They resolve the types against the batch first (`FIXED8` integer, float or boolean columns and node columns without a bound bitmap). The row interpreter stays the reference: a call returns false, and the caller runs the batch through `exec_expr_test` or `exec_expr_eval`, whenever a column has another kind, an operand pair has no direct rule (a number against a boolean, an integer above 2^53 in magnitude against a float), or a selected row would overflow or divide by zero; so the error, the promotion or SPARQL's unbound comes from the interpreter, at the row it belongs to. `Filter` selects a batch that goes on as it is in one call; a node `Scan` applies its predicate to each finished batch the same way. `Project` writes a batch by columns when every output column is a fixed-width, node, relationship or inline string vector of the batch or an item `exec_vprog_values` gives: a cell column of the plan takes the vector in its place (the batch owns a column's kind), the output takes as many rows as it holds per call, and any other batch goes through the row path into the planned layout. A limited sort whose keys are all plain columns keeps each heap entry's integer key values beside its key bytes; while every entry has them, a row whose integer key vectors are not smaller than the heap's largest entry, compared by value with each descending key reversed, is dropped before its key is built. `HashAggregate` reads keys that are plain columns from the batch, writes a key's values only for a new group, and steps an item without filter, `DISTINCT` or order from its fixed-width argument column with `step_fixed`.
- A keyless `Aggregate` steps an item over a whole batch (`step_fixed` of `exec_agg_vtab`) when the item has no `DISTINCT`, filter or order, takes no argument or one column that this batch holds as a `FIXED8` integer or float vector, and its function has the batch step: `count`, `sum`, `avg`, `min`, `max`. When all items accept the batch, the operator adds the number of live rows once and skips the row loop. The state afterwards is the one the row steps leave, in order: `min` and `max` keep the value `best_step` keeps (0.0 before -0.0 on a tie) and decline a batch with a NaN or a state of another type; a declined item, and every other item, steps row by row.

## Interface

The public interfaces of this file are four headers, each shown as a code block in its own section: `exec.h` under "Operator contract" (batches, the operator contract, the stage driver, expressions, the function registry and regular expressions), `tmp.h` under "Temp streams", `sort.h` under "External sorter", `pc.h` under "Paged containers". `tmp`, `sort` and `pc` take a `struct run_ctx` (declared in `base.h`: memory runtime and account, temp space, buffer pool, cancel flag, error object, all as opaque pointers), so they sit below `val`, `store` and `exec` and know none of their types. Errors common to all: `CN_ERR_TEMP_FULL`, `CN_ERR_CORRUPT_TEMP`, `CN_ERR_NO_GRANT` (internal, answered by spilling), `CN_ERR_CANCELLED`, `CN_PENDING`, `CN_WAIT`. Thread rule for all: engine workers, one task at a time per object.

## Operator contract

```c
/* Layer 11: batches, the operator contract, the stage driver, operators, expressions, the function registry and
 * regular expressions. Engine workers inside a statement or compile task; one task at a time per statement, operator,
 * spool or batch. No function returns holding a buffer pin or an arena pin. */

enum : uint32_t {
    EXEC_BATCH_HDR_BYTES = 256,
    EXEC_BATCH_ROWS_MAX = 1024,
    EXEC_BATCH_TEMPS = 64, /* counts of temp large values a batch takes before it is full: each pins an extent */
    EXEC_COLS_MAX = 512,        /* physical columns; the last is the overflow column of a wider schema */
    EXEC_SCHEMA_COLS_MAX = 65535, /* logical columns of one row */
    EXEC_ROW_BYTES_MAX = 32768, /* fixed cells, bitmaps and variable bytes of one row */
    EXEC_KEY_WINDOW = 32000,    /* key bytes given to a sorter at once */
    EXEC_CTRL_BYTES = 512,
    EXEC_OP_MIN_MAX = 9,
    EXEC_STAGE_OVERHEAD = 5,    /* input batch, spool reader, output batch, spool writer, spill writer */
    EXEC_STAGE_OPS_MAX = 64,
    EXEC_STMT_BYTES = 2048,
    EXEC_SPOOL_BYTES = 768,
};

/* Column vectors. */
enum exec_col_kind : uint8_t { EXEC_COL_FIXED8 = 1, EXEC_COL_CELL, EXEC_COL_REL, EXEC_COL_NODE };
/* flags: the bound bitmap of SPARQL columns; a FIXED8 column's value tag in bits 3-7 (booleans as FMT_TAG_TRUE). */
enum : uint8_t { EXEC_COL_BOUND_BITMAP = 1, EXEC_COL_TAG_SHIFT = 3 };

struct exec_col_def {
    uint8_t kind;
    uint8_t flags;
    uint16_t group;
};

/* Directory entry, 8 bytes per physical column, right after the header. */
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

/* The first bytes of a batch slab. Every offset is relative to the slab, so a batch moves by copying
 * [0, heap_start + heap_used). */
struct exec_batch {
    uint64_t morsel;   /* source morsel ordinal: row identity (morsel, batch, row) */
    uint64_t batch;    /* ordinal of this batch in the morsel's output */
    uint32_t heap_start;
    uint32_t heap_used;
    uint32_t sel_off;  /* u16 selection vector */
    uint16_t rows;
    uint16_t capacity;
    uint16_t n_cols;
    uint16_t n_sel;
    uint8_t has_sel;
    uint8_t pad;
    uint16_t temps; /* counts of temp large values its rows took since it was cleared */
    uint64_t unflat[EXEC_COLS_MAX / 64]; /* one bit per column group; all zero */
    uint8_t reserved[EXEC_BATCH_HDR_BYTES - 104];
};
static_assert(sizeof(struct exec_batch) == EXEC_BATCH_HDR_BYTES);

/* A runtime situation an operator or function reports in cn_error_detail; front ends map it to their language. Values
 * are appended and never reused. */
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

/* Up to three short strings a front end's message template names (type name, bad value, range), kept in the error's
 * names[1..3] with their lengths in suggestion_len, each cut to 64 bytes on a character boundary. */
enum : uint32_t { EXEC_ERROR_ARGS = 3 };
struct exec_ctx;
/* Sets the statement's error to code and detail with args; returns code. */
cn_status exec_error(struct exec_ctx *ctx, cn_status code, uint32_t detail, const cn_slice *args, uint32_t n_args);

struct exec_lobs;   /* the statement's temp large-value table, owned by the api statement object */
struct exec_funcs;  /* the static registry and one database's host table */
struct exec_stmt {
    alignas(8) uint8_t state[EXEC_STMT_BYTES]; /* in the statement's control slab; zeroed is closed */
};
struct exec_spool {
    alignas(8) uint8_t state[EXEC_SPOOL_BYTES]; /* a pc_queue of sealed segments; zeroed is closed */
};

/* Plain data the caller fills; borrowed for the statement or compile task. The main fields. */
struct exec_ctx {
    struct run_ctx run;
    struct sch *sch;
    struct sch_owner *owner;
    struct sch_wait_desc *wait; /* the running task's descriptor */
    struct txn *txn;            /* nullptr for a compile outside a transaction */
    struct plan_arena *arena;
    struct val_ctx *vals;       /* in the control slab */
    struct exec_lobs *lobs;
    const struct exec_funcs *funcs;
    cn_status (*param)(void *param_ctx, uint32_t index, val_ref *out); /* large ones as temp large values */
    cn_status (*host_source)(void *param_ctx, uint32_t index, struct io_source *out); /* cn_bind_source, through the handoff slot */
    cn_status (*host_sink)(void *param_ctx, uint32_t index, struct io_sink *out);     /* cn_bind_sink, the same way */
    void *param_ctx;
    void *host; /* the database's host object, which procedures such as alg's read their environment through */
    uint64_t seed;              /* read once at statement start */
    uint64_t rand_state;        /* follows the statement across turns */
    uint64_t identity_start;    /* initial ordinal for source, batch and Apply chunk */
    int64_t clock_utc_ns;       /* read once at statement start */
    int32_t clock_offset_s;
    uint16_t clock_zone;
    uint8_t autocommit; /* the statement runs in its own transaction: a procedure may refuse otherwise */
    uint8_t profile;    /* PROFILE: each operator call is timed */
    uint8_t read_only;  /* the plan holds no write */
    uint8_t serial;     /* an expression needs statement-local order or a host callback */
    uint32_t n_workers;
};

struct run_ctx *exec_ctx_run(struct exec_ctx *ctx);

/* Batches. */
/* Lays out an empty batch in a slab for n_cols columns; capacity from the fixed row width. cols holds n_cols
 * definitions, or for a wide schema (above EXEC_COLS_MAX) those of its first EXEC_COLS_MAX - 1 columns: the rest live
 * in the overflow column, each value with its own tag. */
cn_status exec_batch_init(struct exec_batch *b, const struct exec_col_def *cols, uint32_t n_cols, uint64_t morsel,
                          uint64_t batch);
void exec_batch_clear(struct exec_batch *b); /* no rows; same layout */
/* Appends a row: CN_PENDING when the batch is full (emit, then append again), CN_OK; a row above
 * EXEC_ROW_BYTES_MAX has its variable cells spilled to temp large values first. Counts a reference on each large
 * value it stores. */
cn_status exec_row_append(struct exec_ctx *ctx, struct exec_batch *b, const val_ref *cells, uint32_t n);
/* Cell by cell, for readers that decode a column at a time (io): begin, set each column once, end. Unset cells are
 * null. cell_set spills like exec_row_append; row_end returns CN_PENDING when the row does not fit (emit, then fill it
 * again). A wide row sets its overflow columns (from EXEC_COLS_MAX - 1) in increasing order. */
cn_status exec_batch_row_begin(struct exec_batch *b);
cn_status exec_batch_cell_set(struct exec_ctx *ctx, struct exec_batch *b, uint32_t col, const val_ref *v);
cn_status exec_batch_row_end(struct exec_ctx *ctx, struct exec_batch *b);
/* out borrows the batch until it is cleared or released. get: a column held as a physical one; read: any column,
 * out borrowing buf (FMT_INLINE_VALUE_MAX bytes) for a value read from a large overflow body. */
void exec_cell_get(const struct exec_batch *b, uint32_t col, uint32_t row, val_ref *out);
cn_status exec_cell_read(struct exec_ctx *ctx, const struct exec_batch *b, uint32_t col, uint32_t row, uint8_t *buf,
                         val_ref *out);
uint64_t *exec_col_fixed(struct exec_batch *b, uint32_t col);
struct exec_rel *exec_col_rel(struct exec_batch *b, uint32_t col);
/* The column's exec_col_kind; 0 for a column the batch keeps in its overflow column. */
uint8_t exec_col_kind_of(const struct exec_batch *b, uint32_t col);
uint64_t *exec_col_valid(struct exec_batch *b, uint32_t col);
uint64_t *exec_col_bound(struct exec_batch *b, uint32_t col);
uint16_t *exec_batch_sel(struct exec_batch *b);
uint32_t exec_batch_bytes(const struct exec_batch *b);
/* Piece i of the bytes that hold something, in slab order; false past the last. Offsets are the reader's to check. */
bool exec_batch_span(const struct exec_batch *b, uint32_t i, uint32_t *off, uint32_t *len);
/* CN_ERR_CORRUPT_TEMP for header, directory or offsets the writer would not produce; for spooled batches. */
cn_status exec_batch_check(const struct exec_batch *b, uint32_t len, struct base_error *err);
/* Gives back the references the batch's cells hold; the slab stays the caller's. */
void exec_batch_unref(struct exec_lobs *lobs, struct exec_batch *b);

/* Temp large values: counts per statement, indexed by first temp page. */
cn_status exec_lobs_open(struct exec_lobs **out, struct run_ctx *ctx);
cn_status exec_lob_ref(struct exec_lobs *lobs, const lob_loc *loc);
void exec_lob_unref(struct exec_lobs *lobs, const lob_loc *loc); /* drops at zero; a failure keeps it until close */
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
cn_status exec_spool_open(struct exec_spool *s, struct exec_ctx *ctx, enum tmp_mode mode);
cn_status exec_spool_write(struct exec_spool *s, const struct exec_batch *b);
cn_status exec_spool_seal(struct exec_spool *s);           /* ends the current segment; idempotent */
cn_status exec_spool_read(struct exec_spool *s, struct exec_batch *out); /* CN_EOF after the last sealed segment */
cn_status exec_spool_rewind(struct exec_spool *s);         /* TMP_REWINDABLE only */
cn_status exec_spool_first(struct exec_spool *s, struct exec_batch *out); /* the first batch; the reader stays */
void exec_spool_park(struct exec_spool *s);                /* closes the reader, keeps segment and offset */
void exec_spool_close(struct exec_spool *s);               /* every segment dropped; safe zeroed */

/* Operators. */
typedef struct exec_op exec_op;
/* push: CN_OK consumed, CN_PENDING call again with the same input, CN_WAIT, CN_CALL, error. finish: CN_OK call again,
 * CN_EOF done, CN_PENDING, CN_WAIT, CN_CALL, error. CN_ERR_NO_FRAME: nothing changed, called again. */
typedef struct exec_vtab {
    cn_status (*open)(exec_op *, struct exec_ctx *);
    cn_status (*push)(exec_op *, struct exec_batch *in);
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

struct exec_ctx *exec_op_ctx(exec_op *op);
/* Slabs within the operator's budget; CN_ERR_INTERNAL past its declared minimum unless grown. */
cn_status exec_op_slab(exec_op *op, mem_slab *out);
void exec_op_slab_put(exec_op *op, mem_slab slab);
bool exec_op_grow(exec_op *op, uint32_t extra_slabs); /* false: use the disk path */
/* The current output batch at the operator's boundary, laid out for its output schema. */
struct exec_batch *exec_out(exec_op *op);
/* Hands the output batch on: CN_OK with a fresh one ready, CN_PENDING when no free slot is left (return it). */
cn_status exec_emit(exec_op *op);
/* Asks the driver to run child sub-plan `child` with arg as its Argument source, writing rows tagged with outer-row
 * ids to out; returns CN_CALL, which the operator returns unchanged. */
cn_status exec_subplan_call(exec_op *op, uint32_t child, struct exec_spool *arg, struct exec_spool *out);

/* Layer 14, io and opt operators, before the workers start; kinds are plan.h's PLAN_OP_* values. io registers
 * nothing; ld registers PLAN_OP_COPY_FROM and PLAN_OP_FILE_WRITE, which writes every export format through
 * io_writer. */
cn_status exec_op_register(uint16_t op_kind, const exec_vtab *vt, const struct exec_op_decl *decl);
/* Never nullptr for a kind that runs. */
const struct exec_op_decl *exec_op_decl_get(uint16_t op_kind);

/* Statements. The stage list never changes the rows: the same plan gives the same result at every grant and N. */
cn_status exec_stage_plan(struct plan_arena *arena, const struct exec_funcs *funcs, plan_ref physical_root,
                          uint32_t grant_slabs, plan_ref *stage_list); /* also the EXPLAIN dry run */
cn_status exec_stmt_open(struct exec_stmt *st, struct exec_ctx *ctx, plan_ref physical_root, uint32_t grant_slabs);
/* One turn: CN_OK more work, CN_WAIT descriptor armed (SCH_WAIT), CN_PENDING a result batch is ready, CN_EOF all
 * rows given and every write and end-of-statement check done, or the statement's error. Never CN_CALL. */
cn_status exec_stmt_turn(struct exec_stmt *st);
/* Takes the ready result batch; its slab and large-value references become the caller's. */
cn_status exec_result_take(struct exec_stmt *st, mem_slab *out);
/* Brings an idle statement to its parked floor, in turns; done when only control and result slabs remain. */
cn_status exec_stmt_park_step(struct exec_stmt *st, bool *done);
void exec_stmt_close(struct exec_stmt *st); /* cancels and waits for instances; frees all; safe zeroed */

struct exec_op_stats {
    uint32_t stage;
    plan_ref node;
    uint64_t rows_in, rows_out, turns, cpu_ns, io_wait_ns;
    uint64_t temp_written, temp_read;
};
cn_status exec_stmt_profile(struct exec_stmt *st, cn_status (*emit)(void *ctx, const struct exec_op_stats *),
                            void *emit_ctx);

/* Expressions: postfix programs in arena pages, row by row. */
struct exec_expr {
    alignas(8) uint8_t state[64];
};
cn_status exec_expr_open(struct exec_expr *e, struct exec_ctx *ctx, plan_ref expr);
/* out borrows the worker's scratch until the next call; a result above 1,000 bytes is a counted temp large value. */
cn_status exec_expr_eval(struct exec_expr *e, const struct exec_batch *in, uint32_t row, val_ref *out);
cn_status exec_expr_test(struct exec_expr *e, const struct exec_batch *in, uint32_t row, int8_t *tri);
void exec_expr_close(struct exec_expr *e);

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
    cn_status (*empty)(struct exec_ctx *, val_ref *out); /* the value over no row */
    /* Optional, for a state that owns memory, temp streams or pointers: close releases it after finalize and on
     * failure; park writes the state to image and releases it, unpark reads it back. Without park and unpark the
     * state's bytes are copied as they are. */
    void (*close)(struct exec_ctx *, uint8_t *state);
    cn_status (*park)(struct exec_ctx *, uint8_t *state, struct tmp_stream *image);
    cn_status (*unpark)(struct exec_ctx *, uint8_t *state, struct tmp_reader *image);
    /* Optional: step for n rows at once, the one argument a fixed-width vector; false, with the state unchanged, when it
     * cannot give what n calls of step in that order give. */
    bool (*step_fixed)(uint8_t *state, const uint64_t *values, const uint64_t *valid, const uint16_t *rows, uint32_t n,
                       uint8_t tag);
};
/* Procedures (FUNC_PROCEDURE_TABLE): impl is an exec_proc_fn, called once per input row with its argument values and
 * again with the same values while it returns CN_PENDING or CN_WAIT; CN_OK ends the row. Each output row goes through
 * sink->row as the procedure's outputs in declared order, which the operator maps to its YIELD columns. CN_PENDING
 * from row means the row was not taken: the procedure keeps its place in sink->state (zeroed before each input row)
 * and returns CN_PENDING. A procedure holding resources between calls sets sink->cleanup, which runs when the
 * operator closes before the row's CN_OK. */
enum : uint32_t { EXEC_PROC_STATE_BYTES = 4096 };
struct exec_proc_sink {
    cn_status (*row)(struct exec_proc_sink *sink, const val_ref *values, uint32_t n);
    void (*cleanup)(struct exec_ctx *ctx, uint8_t *state);
    uint8_t *state;
    uint64_t graph; /* the statement's bound graph */
    char *detail;   /* FUNC_EXPLAINS: how the call would run, at most detail_cap bytes, instead of rows */
    uint32_t detail_cap, detail_len;
    uint32_t extra; /* FUNC_GROWS: the slabs of the grant the call may take beyond its min_slabs */
};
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
    FUNC_ERR_NEVER = 0,       /* raises no runtime error */
    FUNC_ERR_ON_ARGUMENT,     /* only for argument values: no move past a filter */
    FUNC_ERR_ANY,             /* may fail on any call */
};
enum func_side_effect : uint8_t { FUNC_FX_NONE = 0, FUNC_FX_READS, FUNC_FX_WRITES };
enum : uint8_t {
    FUNC_DETERMINISTIC = 1u << 0,
    FUNC_NULL_IN_NULL_OUT = 1u << 1,
    FUNC_READS_CLOCK = 1u << 3,
    FUNC_READS_RANDOM = 1u << 4,
    FUNC_EXPLAINS = 1u << 5, /* a procedure that tells EXPLAIN how it will run */
    FUNC_HOSTED = 1u << 6,   /* a procedure the host registered */
    FUNC_GROWS = 1u << 7,    /* a procedure that takes a share of the grant above its stage's minimums */
};
/* 96 bytes; static read-only for built-ins, one database's table for host registrations. */
struct func_entry {
    const char *name;
    const void *impl; /* exec_func_fn, struct exec_agg_vtab, a host definition, or nullptr for an operator */
    uint32_t name_len;
    uint32_t langs;          /* one bit per cn_lang */
    uint32_t arg_types[8];   /* plan_type tag masks; arguments past 8 use the last */
    uint32_t result_types;
    uint16_t argc_min;
    uint16_t argc_max;       /* UINT16_MAX: variadic */
    uint16_t op_kind;        /* FUNC_PROCEDURE_OPERATOR: the PLAN_OP_* it binds to; else 0 */
    uint8_t kind;
    uint8_t error_rule;
    uint8_t side_effect;
    uint8_t flags;
    uint8_t min_slabs;       /* a table procedure's, its call's own slab included; 0: ProcedureCall's */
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
/* api, for cn_register_*: CN_ERR_ARGUMENT for a name already registered or min_slabs above EXEC_OP_MIN_MAX; mem_slab_get's status when the entry needs
 * one more slab that the account's grant does not cover. Host entries fill one slab, then one more per
 * MEM_SLAB_BYTES / 96 entries, linked and never moved, so their number has no bound but the grant. A scalar or table procedure call
 * runs with exec_ctx.entry set to its registry entry, so one host adapter serves every registration and finds its
 * definition by exec_func_id. */
cn_status exec_func_register(struct exec_funcs *funcs, const struct func_entry *entry);
```

`struct exec_batch` is 104 bytes of fields plus 152 reserved bytes, which are zero. `exec_spool` and `exec_stmt` handles are plain data in memory the caller owns.

1. It declares `min_slabs` and `want_slabs`. With `min_slabs` it can process an input of any size, and any single row, key or value of any size. `min_slabs` is at most `EXEC_OP_MIN_MAX` (9). A `ProcedureCall` needs 4: its own slab, the procedure's work, an iterator and the writer of a large value. A procedure that needs more registers its own `min_slabs`, which takes the place of the 4 in the stage plan, and `exec_func_register` refuses one above `EXEC_OP_MIN_MAX`. The search procedures register 9 (18-search.md).
2. It asks for memory beyond its minimum with `mem_grant_grow`. A `false` answer means: use the disk path now. It never waits for memory.
3. `push` consumes one input batch and `finish` produces output after the input ended; each does bounded work and returns: `CN_OK` (`push`: the batch is consumed; `finish`: call again), `CN_EOF` (`finish` only: all output given), `CN_PENDING` (an output batch is full; the driver moves it downstream and calls the same function again, with the same input for `push`, and the operator continues from its kept position), `CN_WAIT` (an engine resource another task produces is missing, such as the end of older writers, a system transaction's acknowledgement or memory admission; the callee that found it armed the statement task's wait descriptor in `exec_ctx`; the operator keeps its position, the turn ends with `SCH_WAIT` from that descriptor, and the next turn calls the same function again), `CN_CALL` (the operator asked the driver to run one of its sub-plans with `exec_subplan_call`; the driver calls the same function again when the sub-plan has ended), or an error. `exec_emit` never calls another operator: it hands the output batch to the boundary slot and returns `CN_PENDING` when no free slot is left. The stage driver is a loop that runs the most downstream operator with input, so the C stack depth does not depend on the number of operators. `CN_PENDING` never parks the task and `CN_WAIT` never means backpressure; `CN_CALL` never leaves `exec`.
4. `park` and `unpark` are implemented by every operator that holds more than its control block. After `park` the operator holds nothing but its control block, and `unpark` followed by the next turn gives the same output as if it had never parked. An operator that has finished is closed when its stage parks.
5. All state that grows with the input is in a temp stream, a sorter or a paged container. No operator has a structure in RAM that is sized by row count, group count, distinct count, frontier size or path count.
6. It checks cancellation at every turn and inside any loop over an adjacency range. A function that builds a list, map or string checks it at every append past the inline size, and `val_builder_finish` checks it at every window of the copy that puts a large value behind its head, so one call of any size ends when the statement is cancelled (`range(1, 10^12)`, a string doubled 30 times).
7. It keeps bag semantics, the null and unbound rules, and order exactly as its plan node states them (12-plan.md), at every grant.
8. Floating-point aggregation uses a fixed order: by row identity. Sums of floats are computed by an exact accumulator and rounded once at the end, so the result is independent of grouping into runs or threads. The accumulator is a fixed-size integer superaccumulator: 36 signed 64-bit limbs (288 bytes) holding every binary64 value from 2^-1074 to 2^1024 with 2^64 additions of carry room, plus counts of `+inf`, `−inf` and NaN inputs. Every finite input adds exactly, so `DBL_MAX + DBL_MAX − DBL_MAX` gives `DBL_MAX`; the final rounding is to nearest, ties to even, and an exact total beyond the binary64 range rounds to an infinity. Any NaN input, or both infinities, gives NaN.
9. A runtime error is reported for the row with the smallest identity `(morsel, batch, row)` among the failing rows, so the reported error does not depend on timing or `N`.
10. An operator holds no buffer pin and no arena pin when any of its functions returns. A read-only node column scan may retain its unpinned iterators and their private block copies across a full batch. Other cursors keep their position as a key: a resumed `Scan` or `Expand` opens its `store_iter` again from the last key it emitted followed by the byte `0x00` (normalized keys are prefix-free, so that is the next key). A block borrowed from a page is consumed or abandoned before returning, and values borrowed from it are not kept.
11. When a call below it returns `CN_ERR_NO_FRAME`, the operator returns that error and keeps the state its next call depends on; the driver drops the arena pins and calls the same function again in the next turn. A scan or an expand keeps the key of its last row, and `PathSearch` begins the row's search again. The same holds for `park` and `unpark`. A step that is refused a page when a part of it is done and cannot be done again returns `CN_ERR_MEMORY_LIMIT` (`exec_no_retry`), which ends the statement:
    - `ConstructTree`, while it takes a row or builds the final text;
    - `Aggregate`, once a state that owns something has given its result, between two states that park by themselves, and when a paged state is stored in part;
    - a hash group, while it moves records between partitions;
    - a spool, while it writes its held batches out, and when a `TMP_FORWARD` reader has already given back the start of the record it reads. Any other refused read of a record starts at that record again.
    - A value built by an operator over several calls (`fn_out`, `val_builder`) returns the refusal once and `CN_ERR_MEMORY_LIMIT` from then on. Only a value begun anew can be tried again.

## Stages and sub-plans

`exec_chain_plan` cuts the operator chain of a frame into stages when the frame opens, from the plan and the grant. The frame's control slab holds the list, the control blocks of the chain's operators, the stage spools and the counts. `exec_stage_plan` gives the root frame's list at a grant, for `EXPLAIN`. The stage list never changes the rows.

1. A stage is a maximal run of operators of one pipeline whose cost fits the execution part of the grant (the grant less control, compile window and result credit: 14 slabs at `G_MIN`). The cost is the sum of the `min_slabs`, 1 slab for the batch at each operator boundary inside the stage, and `EXEC_STAGE_OVERHEAD` = 5 slabs: the input batch and its spool reader's window, the output batch and its spool writer's tail, and the writer slab of a temp large value for a row that must spill a cell. The output batch of the last stage is the result credit. A frame runs a chain of at most 64 operators (`EXEC_STAGE_OPS_MAX`) in at most 32 stages. A longer chain keeps its top part, and a feed at its source runs the rest as a sub-plan into a spool and gives its rows; the rest is cut again in the same way. So a plan can have any number of operators and stages.
2. Where a run must be cut, a spool is inserted, and the two stages alternate in chunks, as the outer side of `Apply` does below: the upstream stage writes batches to the spool until its inputs are used up or it has written one chunk of 16 batches, whose unfinished input and output batches go to a temp image, then parks; a batch with large values is used up first; the downstream stage consumes the chunk, frees its extents and parks or ends; then the upstream stage unparks and continues. A cut therefore never holds more than one chunk, and a pipeline whose output exceeds the temp limit still runs through any number of cuts. Only `Eager` and blocking operators keep a whole input, because their semantics need it. A spool is a queue of segments: each chunk is one temp stream, sealed when the chunk ends and kept as its saved form (`TMP_SAVED_BYTES`) in a `pc_queue`; the reader loads one segment at a time. A stage spool whose chunk fits in one slab keeps it in that slab and reads it in place, so a small hand-off writes no temp; a park writes the slab to a segment first. No spool, list or replay stream stays unsealed across a stage switch or a park, since an unsealed stream holds its tail slab. The same holds for `Eager`, `Join`, `UpdateQuads`, the result spool of a writing statement, the statement's deleted-node list and its token stream: each is a list of sealed segments, and a reader that rewinds starts again at the first segment.
3. A single operator of at most 9 slabs always fits: `9 + 5 ≤ 14`.
4. Operators with a sub-plan (`Apply`, `Repeat`, set operations, `Join` inputs) are driven as sub-plans, never as nested calls that hold both sides' memory. The driver is a loop over a stack of sub-plan frames, each in a control slab of its own. When the grant cannot hold the parent's live operators and the child's stage at once, the parent's operators are parked before the child runs and unparked when it returns. Parking is the continuation: nothing of the parent stays in RAM but control blocks. A parked frame keeps its control slab and its operators' state, so when a sub-plan frame opens, the grant grows until its control slab, its stage input and its costliest stage fit beside the account's slabs in use; when the grant cannot grow, the caller's batches that hold rows and no large value go to a temp image, which the caller reads back when it resumes. A parked `Argument` gives back its reader of the caller's spool, so each nested `CALL` level keeps 3 slabs. So nesting has no depth limit while memory is free; once the grant cannot grow and a slab is refused, the statement fails with `CN_ERR_MEMORY_LIMIT`.
5. With a larger grant, stages merge, parents stay unparked, and the grant above a stage's minimums goes to its operators that declare `EXEC_OP_GROWS` (`HashAggregate`, `HashDistinct`, `HashJoin`, and `Sort`, `TopK`, `Distinct`, whose sorter takes the share as its run area's `share`): when the stage starts, the grant less the fixed part, one control slab per sub-plan frame, the stage's minimums and boundaries and the shares already out is divided equally among the stage's growing operators not yet open, the first in plan order taking the remainder. A share is `slabs_extra` in the control block and stays counted until the operator's frame closes. It is an allowance, not a reservation: another holder or a shrink request may have taken the slabs, so an operator takes each slab of its share with `mem_slab_get` and treats a refusal as a refused `mem_grant_grow`. Only after its share does an operator ask `mem_grant_grow`. Parallel instances of a pipeline are added one at a time, up to `N`, while `mem_grant_grow` gives each one its slabs, so there is one instance at the minimum grant. A pipeline holding an operator with `row_order = SEQUENCE` or any write operator runs as one instance (a transaction's redo stream has one writer at a time, 07-mvcc.md). Parallel instances take whole morsels from a shared counter and never split one morsel, so row identity and every result are the same at every `N` and grant. When an instance fails, the statement runs again serially, so the error reported is the one with the smallest failing identity.
6. An operator that holds state when it produces output declares `EXEC_OP_HOLDS` (`HashJoin` holds the table while producing pairs, `HashAggregate` and `HashDistinct` while giving their groups): the cut after the operator's stage spools the whole output of the stage before the next stage begins, so the operator is never parked between two output batches. An operator that can park during its input declares `EXEC_OP_PARK_INPUT`. A `Sort` cannot: its sorter parks only once `sort_finish_step` has begun. When such an operator is not in the first stage, the cut below its stage spools the whole input before the stage begins, so no stage switch interrupts its input.
7. The end-of-statement checks (07-mvcc.md) run as the statement's last stage, before `txn_stmt_end`. They read the deleted-node list one segment at a time and probe each node's `KS_OUT` and `KS_IN` ranges, then call `store_stmt_check`.

A read-only, single-stage node or label scan can run through Filter, Project and Expand (including optional matches) to a mergeable Aggregate, HashAggregate, HashDistinct or TopK. The driver uses the snapshot node count to choose a power of two of at least 16,000 rows per range, bounded by the cut array in one slab. Below 32,000 rows it stays serial. The first visible id and the last physical id under the prefix bound the span. Cuts divide that span evenly. The outer ranges stay open, so a deleted endpoint can affect balance without excluding rows. Each instance claims consecutive ranges together and keeps private batches, pins, expression state and one partial result. A resident adjacency table is built once and read by all instances. The driver merges in source order for equal keys and ties. Only the driver runs the operators above the reduction. Sequence-sensitive expressions and ordered collections stay serial. If an instance fails, a partial spills beyond what can be merged, or a value needs serial evaluation, the driver discards the partials before any output and replays the statement on the same snapshot to report the first error. Cancellation ends the whole team without replay.

`Apply` in particular runs in outer chunks: (a) the outer side produces rows into an outer spool until the spool holds one chunk (one batch at the minimum grant; more with a larger one), each row with an outer-row id: its ordinal in the current chunk, from 0; (b) the outer pipeline is parked if needed; (c) the inner sub-plan runs with the outer spool as its argument source and writes rows tagged with outer-row ids to an inner spool, which is a stage cut of one chunk (rule 2): an inner sub-plan runs over the whole chunk only when each of its operators either keeps input order or is a `Sort`, `Aggregate` or `Distinct` whose leading key is outer-row id (12-plan.md), so inner rows arrive in outer-row id order and never need a sort of the whole inner result; an inner sub-plan holding any other operator (`Limit`, `Skip`, `TopK`, `Join`, an algorithm call, a nested `Apply`) runs once per outer row, with the chunk cut to one row, so a `LIMIT` or `TopK` inside it counts per parent; (d) each inner chunk is merged with the outer spool by outer-row id into the `Apply`'s output according to its kind (inner, left with matched flag, semi, anti, mark, count), and the inner stage resumes for the next chunk. When the inner sub-plan ends in an `Aggregate` grouped only by outer-row id, the merge emits that aggregate's `empty_agg` row (12-plan.md) for every outer-row id of the chunk with no inner row, so `count` gives 0 and `collect` gives `[]` for an outer row without matches; that row takes its values from the inner `Aggregate`'s `empty_agg` per function, in its output column order. The current outer row's matched flag and count live in the `Apply`'s control block; the count is a checked 64-bit integer that follows the plan's `int_overflow` rule. So one outer row whose inner result is `apsp` over 5 billion nodes streams with one chunk of temp; (e) the outer pipeline is unparked and continues with the next chunk. A `Limit` downstream stops the loop after the chunk that satisfies it. Nested `Apply` operators repeat this through the frame stack; the C stack depth does not depend on nesting.

So neither the sum of a plan's operator minimums, nor the number of its stages, nor its nesting depth decides whether a statement runs. They decide how many temp-file handoffs it pays for.

## Temp streams

```c
/* tmp.h — layer 5. Engine workers holding no latch and at most 8 pins; one task at a time per stream or reader. */
enum tmp_mode : uint8_t { TMP_REWINDABLE, TMP_FORWARD };
struct tmp_window { mem_slab slab; uint32_t ordinal; uint32_t next; };        /* one extent of a stream */
struct tmp_stream { struct run_ctx ctx; struct tmp_batch *writer; mem_slab tail; struct tmp_window cache; uint64_t id, length, released, completed,
                    tail_extent; uint64_t root[TMP_ROOT_ENTRIES]; cn_status status; uint8_t mode, height; bool sealed, grows; };
struct tmp_reader { struct tmp_stream *stream; struct tmp_batch *ahead; struct tmp_window window; uint64_t pos; };
struct tmp_stats  { uint64_t extents_used, extents_peak, extents_free, file_extents, database_bytes, max_bytes; };
cn_status tmp_space_open(mem_runtime *, mem_account, struct sch *, buf_pool *, os_file *, uint64_t temp_max_bytes,
                         struct tmp_space **);                                 /* one slab; attaches the file to the pool */
void      tmp_space_close(struct tmp_space *);                                 /* after every stream and page was freed */
uint8_t   tmp_space_slot(const struct tmp_space *);                            /* pool slot of temp pages */
uint64_t  tmp_space_new_id(struct tmp_space *);                                /* from the stream id counter; tree ids of temp pages */
void      tmp_space_stats(struct tmp_space *, struct tmp_stats *);
cn_status tmp_stream_create(struct run_ctx *, enum tmp_mode, struct tmp_stream *);
cn_status tmp_stream_append(struct tmp_stream *, cn_slice bytes);        /* buffered in one caller slab */
cn_status tmp_stream_seal(struct tmp_stream *);
cn_status tmp_reader_open(struct tmp_stream *, struct tmp_reader *);     /* one slab until tmp_reader_close */
void      tmp_reader_close(struct tmp_reader *);                         /* before the drop; after it traps */
cn_status tmp_stream_read(struct tmp_reader *, uint8_t *dst, uint32_t cap, uint32_t *n);
cn_status tmp_stream_read_at(struct tmp_stream *, uint64_t offset, uint8_t *dst, uint32_t cap, uint32_t *n); /* offset in [retained, appended length] */
cn_status tmp_stream_read_exact(struct tmp_stream *, uint64_t offset, uint8_t *dst, uint32_t n); /* CN_ERR_CORRUPT_TEMP when short */
void      tmp_stream_release_below(struct tmp_stream *, uint64_t offset);  /* TMP_FORWARD only: frees whole extents below offset */
cn_status tmp_stream_rewind(struct tmp_reader *);
void      tmp_stream_drop(struct tmp_stream *);                           /* frees every extent it still owns */
enum { TMP_SAVED_BYTES = 104, TMP_DEPTH = 16 };
void      tmp_stream_buffer(struct tmp_stream *);                         /* batched writes, TMP_DEPTH slabs of the caller's share */
void      tmp_stream_grow(struct tmp_stream *);                           /* the writer asks the grant for them once it spills */
void      tmp_reader_buffer(struct tmp_reader *, uint32_t slabs);         /* read ahead: 2, 4, 8 or TMP_DEPTH slabs */
void      tmp_stream_save(struct tmp_stream *, uint8_t out[TMP_SAVED_BYTES]);      /* sealed, no error, no reader open; gives back its slabs and zeroes the stream */
cn_status tmp_stream_load(struct run_ctx *, const uint8_t saved[TMP_SAVED_BYTES], struct tmp_stream *); /* same space; CN_ERR_CORRUPT_TEMP for bytes the saver would not write */
cn_status tmp_pages_alloc(struct run_ctx *, uint32_t n, uint64_t *first); /* takes a whole extent; n ≤ 16 is the pages used; for paged containers and the compile arena */
void      tmp_pages_free(struct run_ctx *, uint64_t first, uint32_t n);  /* none of them fixed, holding no latch */
```

- There is one temp file per open database, in the private temp directory, with direct I/O and never synced. Its logical sectors are at most 4 KiB (`CN_ERR_SECTOR_SIZE` otherwise), since trunks and temp pages move 4 KiB at a time. The space takes one slab of the database's account and one pool slot.
- Space is handed out in 64 KiB extents, at the end of the file when no extent is free. The free extents are a stack, as SQLite's freelist trunks: RAM holds the newest 510, and when RAM is full a freed extent becomes a trunk whose first 4 KiB hold the next trunk, its sequence and 509 more free extents; a trunk is read back when RAM is empty. Returning the last live extent waits for trunk I/O, resets the free list and high-water mark, and truncates the file to zero. One trunk transfer runs at a time, and no lock is held across it. Trunk transfers reuse one request. Before reusing it or freeing the space, tmp waits for that request's own `done`, because the collector stores it after the handler has signalled DONE. A trunk's CRC32C is seeded with its sequence, unique per spill, so a stale or misplaced trunk is refused. A trunk that fails to write, or reads back with a bad CRC or past the end of the file, loses its extents until the space closes: they stay counted as used, and none is handed out twice. A trunk read that fails keeps the list: that take returns the error, and the next take reads the trunk again.
- A stream is a chain of extents; the first 16 bytes of each extent hold a CRC32C of the rest, 4 zero bytes and the next extent. The CRC is seeded with the stream's id and the extent's ordinal, each written once, so a lost, misdirected or stale write fails the check with `CN_ERR_CORRUPT_TEMP`. Every stream has an index of its extents, to which an extent is added when it is complete, so `tmp_stream_read_at` costs a bounded number of reads: 8 entries in the stream, then `TEMP_INDEX` pages of 507 entries, each page alone in its own extent, at most 3 levels. An index page's tree id is the low 32 bits of the stream's id, and its last 8 bytes hold the whole id, which tmp checks: buf checks only the CRC and page id of temp pages, and the low 32 bits repeat once ids pass 2^32. The readable range is `[retained, appended length)`, sealed or not; `retained` is 0 for the stream's life in `TMP_REWINDABLE` mode: completed extents are read through the index, and the tail that is still in the writer's slab is copied from that slab. So a rewindable reader and a codec's history window (19-import-export.md) read earlier bytes while the same stream keeps growing. A reader takes one window slab when the stream has completed extents or the reader first needs a disk window. A resident tail can be read directly. `tmp_stream_read_at` takes one for the stream at its first read from disk, until the drop.
- A stream batches its transfers only when its owner asks: `tmp_stream_buffer` and `tmp_reader_buffer` take the slabs from the owner's reserved share (sort runs and merges, hash partitions, the loader's readers), and `tmp_stream_grow` lets the writer ask the grant for them once the stream spills (the loader's streams). A writer's batch is `TMP_DEPTH` slabs; a reader's is 2, 4, 8 or `TMP_DEPTH` slabs, as its owner asks, and needs a sealed stream with at least half that many complete extents. A batched stream fills half a window while transferring the other half. Its account pays for every data slab and one slab of request state. Adjacent file extents and arena slabs form one transfer. Without a user quota the allocator may reserve neighbours and returns unused extents at seal or drop. A failed transfer drains its batch before returning the error. Seal, drop and reader close wait for outstanding requests before returning buffers.
- The mode is fixed at creation. In `TMP_FORWARD` mode each read first frees the extents the reads before it finished, and the read that returns `CN_EOF` frees the rest; and `tmp_stream_release_below` frees whole extents for writers that keep a window (the codec history of 19-import-export.md); either way the releaser first removes the extent's index entry, then raises `retained` to the extent's end, then returns the extent to the free list. A `tmp_stream_release_below` that fails changes nothing and reports nothing, neither in the stream's status nor in the statement's error; the next read or the drop meets the fault. An index page goes back with the last entry it holds. The index pages that change are pinned before any entry is cleared, so a failed read of one changes nothing and the next read tries again. A `tmp_stream_read_at` or `tmp_stream_rewind` below `retained` returns `CN_ASSERT`, so a freed extent is never read after another stream reuses it. A `TMP_REWINDABLE` stream frees only at `tmp_stream_drop`.
- A sealed stream with no error and no reader open can be kept as `TMP_SAVED_BYTES` bytes, for a sort run list or a parked operator. `tmp_stream_save` gives back the stream's slabs and zeroes it, so only the bytes own its extents. `tmp_stream_load` makes the stream again in the same space, for reads from `retained` and a drop. It refuses with `CN_ERR_CORRUPT_TEMP` any bytes the saver would not write, each with its own message:
  - an unsealed stream;
  - a non-zero pad;
  - an id of 0 or one that is not yet issued;
  - a mode above `TMP_FORWARD`;
  - a count of extents other than the length divided by 65,520, rounded up;
  - `released` above the extent count, or non-zero in `TMP_REWINDABLE` mode;
  - a height that is not the smallest one that holds the extents;
  - a root entry that is empty while its subtree holds extents not yet released, that names an extent past the file, or that is not empty when its subtree holds none.
- The temp limit (`cn_open_options.temp_max_bytes`) is checked for each extent, index extents included. Exceeding it fails the statement with `CN_ERR_TEMP_FULL`, and the statement's extents return to the free list.
- A stream's first write error of an extent, or a full temp space, is returned by every later call on the stream; the drop still frees its extents. Any other error of an append or seal, such as a failed read of an index page, leaves the stream as it was before that call, so the call can be made again, unless the append had already completed an extent, which makes that error stay too. A failed read or write of the temp file leaves "temp read failed" or "temp write failed" in `ctx->error`; a drop never writes it, so the statement's first error stays. A read error fails only that read, which then returns nothing and leaves the reader where it was; a forward read's release is part of that read. A failed write of a temp page (03-buffer.md) fails the reads through that page and the file's new pages; the drop of its stream reads the index page from its frame, and the drop or `tmp_pages_free` drops the page, which lets the file make pages again. The drop tries a failed index read once more. It gives back every extent the stream owns, except what an index page names when that page still cannot be read, or was refused as another stream's or tree's, or was a lost page the pool evicted; those stay counted as used, while the page itself goes back.
- Freed pages leave the pool before their extent is reused, so no stale frame is written over a stream's extent.
- Extents are never the only copy of committed data.

## External sorter

The sorter follows the design of SQLite's `vdbesort.c`: sorted runs on disk and merges of bounded fan-in, repeated until one merge remains.

```c
/* sort.h — layer 6. Engine workers holding no latch and at most 8 pins; one task at a time per sorter.
 * Order is (user key, seq). A key of more than prefix_len bytes is kept whole, in the sorter's record or in its key
 * stream (below). */
enum : uint32_t {
    SORT_SLABS_MIN = 4,        /* a sorter whose keys fit the inline width; SORT_SLABS_LONG_MIN when long_keys is set */
    SORT_SLABS_LONG_MIN = 6,
    SORT_PREFIX_MAX = 480,     /* also the default prefix length */
    SORT_REF_BYTES = 12,       /* a key-stream reference: offset u64, length u32 */
    SORT_RECORD_MAX = 65536,   /* header, key and payload of one record */
    SORT_COMBINE_MAX = 4096,   /* payload of a record of a combining sorter */
    SORT_RUN_SLABS_MAX = 65536,  /* the record offset has 16 slab bits */
};
typedef cn_status (*sort_combine_fn)(void *combine_ctx, uint8_t *acc, uint32_t *acc_len, const uint8_t *next,
                                     uint32_t next_len);
struct sort_spec {
    uint32_t slabs;          /* g, at least SORT_SLABS_MIN (SORT_SLABS_LONG_MIN with long_keys) */
    uint32_t prefix_len;     /* 1 to SORT_PREFIX_MAX */
    uint32_t share;          /* slabs of the grant beyond g the run area may take without asking for growth */
    bool long_keys;          /* keys may exceed prefix_len: the sorter owns a key stream for their tails */
    uint64_t limit;          /* records kept after collapse; UINT64_MAX keeps all */
    bool unique;             /* never with combine */
    bool one_run;            /* merge down to one sealed run */
    sort_combine_fn combine; /* nullptr for none */
    void *combine_ctx;
    cn_status (*compare)(void *ctx, cn_slice a, cn_slice b, int *order); /* referenced keys, plain sorts only; nullptr for none */
    void *compare_ctx;
};
struct sorter { alignas(8) uint8_t state[320]; }; /* zeroed is closed; a closed or failed sorter holds no slab */
uint32_t sort_share(const struct run_ctx *, uint32_t slabs, uint32_t keep); /* spec.share for a sorter of slabs: the grant's unused slabs past them, less keep */
cn_status sort_open(struct sorter *, struct run_ctx *, const struct sort_spec *);   /* takes the workspace slab */
/* stored false: the run area is full; call sort_spill_step until done, then add the same record again. */
cn_status sort_add(struct sorter *, const uint8_t *key, uint32_t key_len, uint64_t seq, const uint8_t *payload,
                   uint32_t payload_len, bool *stored);
cn_status sort_spill_step(struct sorter *, bool *done);    /* one turn: sorts or writes part of the full run area */
cn_status sort_finish_step(struct sorter *, bool *ready);  /* input ended: one turn of a group merge, or the final setup */
cn_status sort_next(struct sorter *, cn_slice *key, cn_slice *payload);  /* CN_EOF; slices valid until the next call */
cn_status sort_park(struct sorter *);                      /* writes the state to a park image; holds no slab; idempotent */
cn_status sort_unpark(struct sorter *, uint32_t slabs);    /* reads the image back at g slabs */
uint32_t  sort_growth(const struct sorter *);              /* extra grant taken for run formation */
void      sort_close(struct sorter *);                     /* frees every run, key stream and slab; safe zeroed, failed or parked */
```

- Order is `(user key, seq)`. User keys compare by `memcmp` over their common length, at most `prefix_len` bytes; then the shorter key first; then the bytes after `prefix_len` of two keys with equal prefixes; then `seq`. Equal user keys are equal for `unique` and `combine`. `seq` is distinct within a sorter: equal key and equal `seq` is `CN_ASSERT`, found by the comparison that meets them. The order is total, so the output does not depend on the grant. Callers pass normalized keys (04-format.md) in their comparison mode. A plain sort of references can supply a comparison for the full keys. The first 16 bytes must preserve their order, and the caller keeps the referenced data live until close.
- Keys of a sorter whose `long_keys` is false are at most `prefix_len` bytes; a longer key is `CN_ASSERT` at add. A sorter whose `long_keys` is true takes keys of any length up to `SORT_RECORD_MAX` minus the header. Its keys of up to `prefix_len` bytes are inline; a longer key is stored in the sorter's key stream and the record keeps its `prefix_len` bytes followed by the 12-byte reference (offset in the stream, length). The key stream is one `TMP_REWINDABLE` stream of the sorter; no key is a temp large value of its own, so a record of a 600-byte key costs 600 bytes of key stream, not an extent. The key stream is freed at `sort_close`, and it lives as long as any run that names one of its keys.
- Memory of a sorter of `g` slabs, all counted, including the slabs tmp takes for its streams: 1 workspace slab (sorter state, two 4 KiB tail buffers, combine accumulator and record, two run-list buffers, the run-area slab tables, the merge inputs' states); 1 output slab, taken only by the final merge for its record buffer; and the input slabs, one tmp reader window per merge input. Formation uses the slabs that merging later uses for its inputs, with the workspace and the run's tmp tail slab making `g`.
  - A plain sorter needs at least four slabs. Each input needs a reader slab. The workspace holds 32 input states. Two additional slabs can raise fan-in to 128 when the released run area allows. The merge budgets read-ahead and write-behind after the inputs: the output gets a batch of `TMP_DEPTH` slabs and each input reads ahead in 16, 8, 4 or 2 slabs, the most the remaining slabs give every input, or none when they give fewer than 2.
  - A pass that is not the last merges only the runs that keep the next pass from fitting its fan-in, the runs over the fan-in plus one, and moves the others to the next list as they are, so most of the data is written once more, not once per pass. The order is total, so the grouping does not change the output.
  - Long keys require six slabs, including a key stream tail and a cache. Only the cache remains during merging.
- A long key equal to one of the last keys appended (16 kept by hash, checked byte for byte) reuses that copy in the key stream instead of appending another. Two long keys whose prefixes and lengths tie compare by their tails in the key stream. The sorter keeps the last two tails it read, each up to 2,048 bytes past the prefix, and when two tails are equal it points both records at the older copy, so a group of equal keys is read about once per run and per merge input. A longer tail is read in 4,096-byte chunks on each comparison.
  - A slab refused inside `g` with `CN_ERR_NO_GRANT` is `CN_ERR_INTERNAL`: the caller reserved `g`.
- Records stay within slabs. Each 20-byte entry has a zero-padded 16-byte prefix and a 32-bit record offset. Directories for records and entries each start with 256 pointers. Additional pages hold 8,192 pointers each. A run uses its share, reuses earlier grant growth, then asks for more. Larger areas reserve space for the output window. The sorter uses introsort with at most 64 frames and a heapsort fallback. For 65,536 or more entries with resident keys and ordinary comparisons, disjoint partitions can run on idle workers. The writer emits up to 256 records per turn. If all records fit, the final reader uses the sorted area directly.
- Run list: one descriptor per run, `TMP_SAVED_BYTES` (`tmp_stream_save`) followed by `records u64` (112 bytes). Descriptors are buffered in the workspace, 35 to a segment, and move to and from disk one segment at a time. A segment is a `TMP_FORWARD` stream holding `flag u8` (1 when a previous segment follows), the previous segment's descriptor (112 bytes when the flag is 1, zeros otherwise), `count u32`, and `count` run descriptors. A list moves only between merge steps, when no input is open. The number of runs is unbounded, while RAM holds two list buffers of 4 KiB each.
- A record is `key_len u16`, `payload_len u16`, `seq` LEB128, the key, the payload (04-format.md "Sorter record"). A record read from a run whose key or payload length breaks the sorter's shape is `CN_ERR_CORRUPT_TEMP`. A shape that the caller breaks at add is `CN_ASSERT`, since callers bound rows first, and so is a payload above 4,096 bytes in a combining sorter. The caller keeps every large value that a payload references alive until `sort_close`, even for records that `unique` or `limit` drop.
- Each forward reader has a head in a loser tree. An eight-byte prefix decides the winner when possible. Ties use the full comparison and sequence. Only the winning path changes. Contiguous payloads can be borrowed until the consumer asks for the next row. Each pass merges groups into a new list until one final group can stream to the consumer. With `one_run`, merging continues until a single run remains. A group popped but not opened is dropped when a later pop or open fails.
- `unique`: equal keys collapse to the record with the smallest `seq`. `combine`: equal keys merge into the record with the smallest `seq` by the caller's function, during run formation and every merge. The function is associative and commutative over partial states and never fails on a value, because the grouping into runs depends on the grant. `limit`: each run, each merge output and the final output keep their first `limit` records after the collapse. `unique` and `combine` are never set together.
- Errors: `CN_ERR_TEMP_FULL`, `CN_ERR_CORRUPT_TEMP`, the I/O errors, `CN_ERR_OS_COMMIT`, `CN_ERR_CANCELLED`, `CN_ERR_INTERNAL`, and any error of the combine function. The first error is sticky: every later call returns it. A refused page (`CN_ERR_NO_FRAME`) is returned once, and every later call returns `CN_ERR_MEMORY_LIMIT`: the caller starts over with another sorter, or the statement ends. `sort_close` frees every run, key stream and slab. Cleanup never writes the error object. A read error fails the statement and frees what the merge already read; extents are never the only copy of committed data. A segment or key stream block that cannot be read, or reads back corrupt, is forgotten: the runs it names stay counted as used until the temp space closes. Cancellation is checked at every call and every 4,096 records inside one.
- Park and unpark write the sorter's state to a park image and read it back. The image is a `TMP_FORWARD` stream whose saved form (`TMP_SAVED_BYTES`) stays in the handle. Park first finishes the spill of the area, or the group in progress, and writes a resident output or a final merge wider than its guaranteed fan-in to one run. The final merge's inputs keep their saved stream and their reader offset in the image. A park seals the key stream, so the image names it, and unpark reopens it for reads. Appends are not allowed after a park, so a sorter parks in the final phase or after `sort_finish_step` has begun, and `sort_add` after a park is `CN_ASSERT`. The image holds no slab. Unpark takes `slabs` (at least the parked fan-in plus 2, or plus 3 with long keys) and reads the image. After a failed read the handle still names the image, and `sort_close` reads it again.

## Paged containers

```c
/* pc.h — layer 6. Engine workers holding no latch and at most 8 pins; one task at a time per container. No page stays
 * fixed between calls. Indexes and counts are 64-bit and checked. */
enum : uint32_t { PC_ELEM_MAX = 512 };
enum : uint64_t { PC_HINT_GROW = UINT64_MAX }; /* as size_hint: no slab at open, then one grant slab at a time while the grant grows */
struct pc_array { alignas(8) uint8_t state[256]; };  /* and pc_stack, pc_queue, pc_pq: 256 bytes each; zeroed is closed */
cn_status pc_array_open(struct pc_array *, struct run_ctx *, uint32_t elem_size, uint64_t size_hint); /* 1 to PC_ELEM_MAX */
cn_status pc_array_get(struct pc_array *, uint64_t index, void *dst);   /* never allocates; holes read as zero */
bool pc_array_clone_resident(struct pc_array *out, struct run_ctx *, struct pc_array *src); /* independent in-memory copy, false on refusal */
const void *pc_array_view(struct pc_array *, uint64_t first, uint64_t n); /* one grant slab until mutation, park or close, else null */
cn_status pc_array_set(struct pc_array *, uint64_t index, const void *src);
cn_status pc_array_read_run(struct pc_array *, uint64_t first, uint64_t n, void *dst);        /* [first, first + n); each leaf page fixed once; holes read as zero */
cn_status pc_array_write_run(struct pc_array *, uint64_t first, uint64_t n, const void *src); /* each leaf fixed exclusively once; a failure may leave a prefix written */
cn_status pc_array_park(struct pc_array *);             /* moves in-grant contents to pages; holds no slab; idempotent */
cn_status pc_bitmap_test(struct pc_array *, uint64_t bit, bool *out);   /* on an array of elem_size 8 */
cn_status pc_bitmap_set(struct pc_array *, uint64_t bit);
cn_status pc_stack_open(struct pc_stack *, struct run_ctx *, uint32_t elem_size);
cn_status pc_stack_push(struct pc_stack *, const void *elem);
cn_status pc_stack_pop(struct pc_stack *, void *elem);                  /* CN_EOF when empty */
cn_status pc_queue_open(struct pc_queue *, struct run_ctx *, uint32_t elem_size);
cn_status pc_queue_push(struct pc_queue *, const void *elem);
cn_status pc_queue_pop(struct pc_queue *, void *elem);                  /* CN_EOF when empty */
cn_status pc_pq_open(struct pc_pq *, struct run_ctx *, uint32_t elem_size, uint32_t slabs); /* elements order by memcmp */
cn_status pc_pq_push(struct pc_pq *, const void *elem);
cn_status pc_pq_pop_min(struct pc_pq *, void *elem);                    /* CN_EOF when empty */
cn_status pc_pq_park(struct pc_pq *);                                   /* writes the heap and its runs' heads to an image; holds no slab */
cn_status pc_pq_unpark(struct pc_pq *, uint32_t slabs);                 /* at least 4; reads the image back */
void pc_array_close(struct pc_array *);                                 /* each close frees every page; safe zeroed, failed or parked */
uint64_t pc_array_size(const struct pc_array *);                       /* one past the highest index ever set */
void pc_stack_close(struct pc_stack *);
void pc_queue_close(struct pc_queue *);
void pc_pq_close(struct pc_pq *);
```

- Pages come from whole extents: a container takes 16 pages with one `tmp_pages_alloc` and uses pages 1 to 15 of each. Page 0 is the extent header (04-format.md "pc extent header page"), which links the previous extent. `close` walks the chain and frees each extent with `tmp_pages_free`, so pages that a failed call left unlinked are still freed. Every page of a container has its type at byte 4, the low 32 bits of the container id as its tree id, and the whole container id as the `u64` in its last 8 bytes. pc checks all three on every fix, because buf checks only the CRC and page id of temp pages. A page that another container's extent now holds fails the trailing id even where its tree id matches, so a checked inner entry can never yield a leaf of another container; `u_pc_stale_leaf` points one array's inner entry at another array's leaf and reads through it, and the read is refused with `CN_ERR_CORRUPT_TEMP`.
- `pc_array` has two modes. In-grant: when `size_hint × elem_size` fits the slabs `mem_grant_grow` gives, at most 8,192 data slabs plus one directory slab of slab pointers, the elements live in those slabs, zeroed at take; it never takes the part of the grant the account has not used, which is promised to the operators; a data slab holds `⌊65,536 / elem_size⌋` elements and no element spans two slabs. Paged: a radix tree of temp pages, `TEMP_DATA` leaves of `⌊4,056 / elem_size⌋` elements and `TEMP_INDEX` inner pages of 508 page numbers. Its height grows by one root level when an index exceeds the current capacity, up to 8 levels, which covers every 64-bit index. Untouched ranges have no pages, and `get` never makes one. A new page is made before any page is fixed for the link, and the root and height change last.
- `pc_array_set` past the in-grant slabs moves the array to pages first, then sets. `pc_array_park` moves an in-grant array to pages and gives its slabs back; a failed move leaves the array in its slabs, unchanged. It stays in pages from then on, and parking it again does nothing.
- A paged `pc_array_read_run` that reads the leaf after the one read last walks once to that leaf's parent and asks the pool for the next leaves under it, up to 64, in one batch (`buf_prefetch`), and again once the scan comes within 32 leaves of the last one asked for; a run that jumps to another leaf asks for none.
- A handle holds no pointer into itself: its bytes can be copied into exec's stage state. It holds one pointer to the statement's `run_ctx` (which must outlive it) and pointers to its own slabs; after a copy only one of the two copies may be used or closed.
- No page stays fixed between calls. `pc_stack` and `pc_queue` keep the page and slot of each end in the handle. Nothing is freed before `close`, so disk use is the total of pushes; exec's temp limit counts it.
- `pc_pq` keeps a heap in one workspace slab, and `slabs − 2` at most of its runs are open at once. When the heap is full it writes its contents as a sorted `TMP_FORWARD` run. When the runs outnumber the reader slabs, the oldest runs first merge into one run through the output slab. `pop_min` takes the smaller of the heap top and every open run head. `pc_pq_park` writes the heap and every run's saved form and offset to an image stream whose saved form stays in the handle; `pc_pq_unpark(slabs)` reads it back, at `slabs` of at least 4.
- Errors: `CN_ERR_TEMP_FULL`, `CN_ERR_CORRUPT_TEMP`, the I/O errors and a lost temp page's status (03-buffer.md), `CN_ERR_NO_FRAME`, `CN_ERR_OS_COMMIT`, `CN_ERR_CANCELLED`. A failed call leaves the container as it was before the call, and no error is sticky. Cleanup never writes the error object. A lost write of a page rewritten in place is not detected.

## Operators

`min` is `min_slabs`. An operator that needs ordered input (`Join`, `Aggregate` with a collecting or distinct aggregate or with unordered input) gets it from an explicit `Sort` or from an input that provides the order. `Minus`, `Catalog` (index builds), `Analyze`, the algorithms and the search procedures have sorters of their own.

| Operator | min | State and disk path |
|---|---:|---|
| `Scan` (node records, property column, adjacency, quads, key index) | 2 | One `store_iter` and one decoded block. A node `Scan` by `KS_NODE` or one label, without input, label program or count, fills its batch by columns: the element range and each property cursor are read a decoded block at a time, node ids go to the node vector, and a property whose first value is an integer, a float or a boolean has its column laid out as that `FIXED8` vector for the batch (one compare, one 8-byte store and one bit per row). A mixed first block uses cells so that the first batch exposes its different types. Otherwise the first value that does not fit ends the batch before its row and makes the column a cell column for the rest of the scan, so a property changes kind at most once. A batch with a cell column is filled row by row, its fixed columns still written into their vectors. The predicate is a selection vector on the finished batch (batch evaluation, else the row interpreter over the batch); a Scan that ends its stage, whose batch the driver reads whole, keeps the row path. Morsels are key ranges split by inner-page boundaries. No state grows. A node `Scan` with `props` (12-plan.md) takes one more slab to list its properties and two per cursor (the cursor with its decoded block, and the store iterator's), one cursor per property. When those slabs do not fit in a stage of the grant, `exec_chain_plan` gives the Scan what the operators above it leave in one stage, and at least 9 slabs, which is 3 cursors: the last cursor then reads the remaining properties in turn, a run of nodes at a time, their `prop_bounds` are not used, and a batch filled row by row reads them at their own keys. The number of properties therefore never makes a statement fail. The Scan reads each property a block at a time (`store_iter_next_block`) with one forward `KS_NPROP` cursor merged in node order, reopened at the node when the next value is more than one block of rows away. Under openCypher comparison, a `prop_bounds` entry whose value is an integer, a string or a float other than NaN gives that cursor a zone-map predicate on the first 8 bytes of the value's openCypher key, zero padded as the leaf summaries are; a node whose value sits in a leaf passed over reads null, which the bounding comparison drops. With `plan_scan.count` (14-optimizer.md) a node `Scan` of every node or of one label reads no row: it gives one row holding `STAT_NODES` of the label, or of the graph, at the statement's view (no row for 0, or for a label the dictionary lacks). With `early_bounds`, supported integer, date, boolean, string equality and prefix tests narrow a selection vector up to the nearest predicate block boundary. The scan tests each dictionary entry once per bound in that block. It fetches other properties only for survivors and rechecks residual expressions. Repeated codes in a block can share one copy of the string in the output batch. |
| `Seek` (batched point lookups) | 3 | Sorts the batch's keys in place by storage order, prefetches up to the backend's queue depth, restores row order from saved positions. One batch of state. Over an index it reads one key range per input row, or per distinct item of a list, and gives every element in it; the predicate above removes those that only share a cut key or an end |
| `Expand` | 3 | A directed read-only expansion with `PLAN_PARAM_ADJACENCY` over an ordered node scan merges the selected source ids with the matching interval of `KS_OUT` or `KS_IN` per batch. A single type permits leaf pruning. The operator reads checked blocks, writes fixed columns directly and saves the next key on a full batch. No pin survives the push. Other inputs use ranges per source, direction and listed type or the statement's source spans. An undirected loop counts once unless the plan requests both occurrences. Every parallel edge contributes separately. The far label and condition must hold for a match. The operator can test a label or boolean property in a bitmap and compare short string properties by node id, falling back to value comparison for other representations. An optional row with no match gets nulls for its new columns. Under `PLAN_PARAM_COUNT`, the operator emits partial totals, applying relationship uniqueness before counting. An optional count supplies both rows and non-null matches. A count of distinct scan sources contributes one per source with any match. With `PLAN_COUNT_PER_ROW` each input row that has a match is given once, followed by its count. The type names and the far label are looked up in the dictionary when the first rows come, so a write below in the same statement that creates them is seen. |
| `ExpandInto` (both ends known) | 3 | A `Seek` on the smaller side's range for `(src, type, dst, *)`; under `PLAN_PARAM_ADJACENCY` the adjacency set as `Expand` reads it |
| `PathSearch` | 6 | See "Variable-length paths" |
| `Filter`, `Project`, `Unwind`, `Limit`, `ProcedureCall` | 1; `ProcedureCall` 4 | Streaming. `Unwind` of a large list reads it through a `val_reader`. `Unwind` of a call of `range` never builds the list: it evaluates the call's arguments and counts the integers, so `UNWIND range(1, 1000000000000)` gives its first batch at once; arguments that are null, not integers or a step of 0 go to the call itself, which gives the null or the error. A table function registered by the host is called once per output batch |
| `Sort` | 6 | Sorter. Flags: `unique` (equal keys collapse to the first by identity), `combine` (equal keys merge partial aggregate states), `limit` (`TopK`). Keys are windows (below). A sorter holds a reference on each temp large value of its records; with `unique` or `limit` it may drop a record unseen, so it lists those references in a temp stream and gives them back when it closes, and a combined record gives its own back at once |
| `TopK` | 6 | A `Sort` with `limit`. With a limit of at most 124 and neither `unique` nor `combine`, the operator keeps the limit smallest keys so far in a heap in its record slab and does not encode or add a row whose key is at least the heap's largest, since that row's arrival number is larger too; keys of more than 192 bytes are always added, and a key of more than 8,000 bytes ends the heap. A full heap can reject a worse leading plain string before copying the row. |
| `Distinct` | 6 | A `Sort` with `unique`; first-occurrence order is a second `Sort` on the identity columns, a separate operator after a cut |
| `Aggregate` | 3 | Streams over input ordered on the group key: one state per aggregate in its state slab, emitted at each group-key change and at the end, so `RETURN count(*)` over any number of rows uses no temp space. When the input is not ordered, the plan puts `AggFanout` (one row per input row and collecting aggregate, plus one row of fixed partial states per input row for grouped input or per batch for an ungrouped aggregate) and a `Sort` with `combine` keyed by (group key, aggregate ordinal, order key, value, identity) below it, the order key of an item with neither `ORDER BY` nor `DISTINCT` being the input row's sequence number, which keeps its values in input order; the combining `Sort`, a `Distinct` and the `Aggregate` tell rows apart in the grouping mode, `CMP_SPARQL_TERM` for a SPARQL plan, and key a null of a SPARQL row as unbound, so one sorted stream feeds every aggregate of a group; the column layout is `AggFanout`'s in 12-plan.md, and only the fixed-state rows of one group share a key and combine. Integer sums keep an exact wide state checked at finalize. `min` and `max` break a tie between equivalent values by their value encoding (tag, then bytes), so `1` and `1.0` give the same answer at every grant and `N`. A host aggregate's state is at most 4,096 bytes (20-c-api.md). The fixed aggregates' states of one `AggFanout` row take at most 4,080 bytes, so the combining record holds them with its 3-byte head and a 12-byte side reference; an aggregate that would pass that bound is collected instead. When a combining record's other columns would pass 4,096 bytes, they go to a side temp stream of the `Sort` and the record keeps their offset and length. The `ORDER` column is already a normalized key, so the `Sort` appends its bytes as they are. `percentileDisc` and `percentileCont` read their group's values in order into a group spool of one slab, counting them; at the group's end they read the one or two values at the computed positions with `tmp_stream_read_at`. A single group of any size works. Slabs: state 1, temp large-value writer 1 (`collect` and other results above 1,000 bytes), group spool 1 |
| `HashAggregate`, `HashDistinct` | 9 | Grouping by hashing where the group order is free (14-optimizer.md). `HashAggregate` stands for an `AggFanout` and its combining `Sort` when every item keeps a fixed state or chooses one of its values (`min`, `max`): per input row it builds the group key as the combining `Sort` would (each key normalized in the grouping mode, with a 32,000-byte prefix and the digest of the complete key for longer keys), finds the group's record and steps each item's state in place; it gives one row per group in the `AggFanout` layout, which the `Aggregate` above finalizes. A choosing item's state is a value the record holds a reference on; it folds into another record's as one step with that value, and the group's row carries the value after the packed states, its reference passing to the `Aggregate`, which steps the item once with it. `DISTINCT` does not change what such an item gives. `HashDistinct` keys on the whole row and gives the first row of each group. A record is the key bytes, the states each on 16 bytes, then the key values; it counts a reference on each temp large value among them. The records live in slabs: the group uses 7 slabs without asking, then its share of the statement's grant (`slabs_extra`, stage rule 5) while the account gives those slabs, then one more for each slab `mem_grant_grow` gives, keeping 4 to 18 of them for the spill path as the count grows. A slab of the share that the account refuses, because the grant was asked back, is treated as a refused growth. Slots are an ordered linear-probing table (a slot's place never decreases with its hash), so a scan gives the records in (hash, arrival) order. When long prefixes and digests agree, the table compares the complete key values in grouping mode. Partition streams omit trailing zero blocks of 16 bytes from aggregate states. Short aggregate records use one presence mask per eight bytes and recover their hash from the key. A partition that fits in one writer buffer shares the pending stack's pages with other small partitions. The reader restores omitted zeros and checks cancellation at least every 4,096 records. Where the output contains only fixed states, trailing zeros can be omitted from a wide row and restored by the receiving aggregate. When no slab comes, every record is written to 2 to 16 partition streams by the next high bits of the hash and the table is emptied; after the input the partitions are read back in increasing order, depth first: a record that meets its key's record merges into it (the items' `merge`, a step for a choosing item), and a partition that does not fit is split again by the following bits. The table places and orders the records of a partition by the hash shifted left by the bits its ancestors used: those high bits are equal in the whole partition, and placed by the full hash its records would share one part of the table and each insert would move the cluster. A partition whose records all have one hash is handled in passes: each pass keeps the keys that fit, in arrival order, and writes the others to one stream for the next pass. So the output is the same sequence at every grant, and any number of groups works at the minimum. `park` in the output phase writes the records not yet given to one stream in order and gives back every slab but the control slab. Slabs: key and argument scratch 1, cached programs 1, the group 7. For a single direct string key, a batch-local table maps shared heap slices to group records until the first spill. Distinct writes the plain key values on first insertion. |
| `HashJoin` (inner) | 9 | An inner `Join` on keys that are never unbound, by hashing (14-optimizer.md). The left input is the operator's own input and streams through; the right input runs once as a sub-plan into a spool and its rows become the records of a multi table (the spilling hash table with one record per row and no merge): as much of the row's key as the record has room for, then its cells. Keys are built as the `Join`'s (`val_key` in the statement's mode; a null or unbound key never matches), and the hash is of the key's first 32,000 bytes. A left row is paired with every record of its hash whose kept key bytes are equal; the pair is written into the open output row, where the whole keys are compared a chunk at a time when one of them is longer than the bytes kept, the key values are compared with `val_equal` when the left key holds a NaN, a list or a map, and the predicate is tested; a pair that fails is taken back. The output is the bag of the sort-based `Join`'s rows in no stated order: bag equality is the contract (`u_exec_hjoin_equal`). When the table does not fit, its records go to partitions by the high bits of the hash and every left row follows as a probe record (its hash and its cells) into the partition of its hash, behind that partition's right rows; after the input each partition is read back: the right rows into the table, then each left row is given beside them. A partition whose right rows do not fit is split again with its left rows, and one hash whose right rows do not fit is handled in passes, each pass giving the left rows again to the right rows it holds, so any input works at the minimum and no pair comes twice. A partition without a right row is dropped unread past its first probe record. It takes its share of the grant (`EXEC_OP_GROWS`). Parked, it keeps what it holds, so it declares `EXEC_OP_HOLDS`: the cut after its stage reads the stage's whole output, and a stage switch never parks it between two output batches; it is not `EXEC_OP_PARK_INPUT`, so its input is complete before its stage starts. Slabs: state 1, side batch 1, the table 7; while it builds with a right key that is not a column, one more for the pair row, inside the table's two reader slabs that are idle then. Where the predicate has the vector shape (Expressions), a build record starts with the predicate's right-side values and their validity bits (`exec_vec_right`), and a pair is tested from the left row, laid out once per row (`exec_vec_row`), and those values before any row is made; a record whose cells are not what the test reads is tested as a row. Under `plan_join.count` (14-optimizer.md) a pair that its key bytes and those values decide adds one to a count and no row is made; the others are made as rows, tested and dropped, and the count goes out as one row per input batch in the column after the pair's. When the counted table did not spill and the predicate is absent or of the vector shape, each slot also gets a dense entry in a paged array (validity bits, the first slot of its hash's run that holds its key, the run's length in the run's first slot, the values): a left row compares its key with one record per key group of its run, at most 8 groups per run before the rest are tested through their records, and its predicate with the entries alone, read 2,816 bytes at a time. |
| `Join` (inner, left, cross) | 6 | Merge join over two inputs, each a sub-plan that ends in a `Sort` on the join key (left out when the input already provides the order) writing a rewindable spool. The merge reads both spools (a reader window and a batch each) and keeps the current group of equal right keys in a group stream of one slab (`TMP_REWINDABLE`, sealed and replayed when it outgrows its tail), replayed for each left row of the group. Each row gets its ordinal, its position in its side's spool. The SPARQL rule `UNBOUND_COMPATIBLE` compares keys as terms (2 and 2.0 do not join), and so do the `Sort`s below (`PLAN_NODE_SORT_TERMS`). A row with any unbound join variable gets the key prefix `0xFF` and sorts after every fully bound row: the merge handles the bound prefixes of both spools, and a nested loop handles (left rows with an unbound variable × all right rows) and (fully bound left rows × right rows with an unbound variable), reading the spools again; the two paths are disjoint, so each compatible pair is produced exactly once. For a left join, both paths set the bit of the left row's ordinal in one `pc_bitmap` they share for each pair kept (after the `OPTIONAL` filter), and a final pass over the left spool emits the unmatched rows. The padded right side of an unmatched row is null, or unbound under `PLAN_MISSING_UNBOUND`. A left key that is a list, a map or a NaN pairs only with right rows whose keys are equal to it by `val_equal`, since equal keys do not make such values equal. Slabs: 2 readers with batches, group stream 1. The nested loop over both whole inputs is the test oracle |
| `Apply` | 4 | Chunked, as described under "Stages and sub-plans". Inner rows carry the outer-row id in their first column, of kind `PLAN_COL_OUTER_ROW`: the Argument receives it before the argument columns and the output leaves it out. An inner sub-plan whose rows carry none runs one outer row per chunk. The output is the outer columns, then the inner ones (inner, cross, left with nulls, or unbound under `PLAN_MISSING_UNBOUND`), the outer columns alone (semi), or with `mark_col` (mark). Slabs: state 1, argument batch 1, inner reader batch 1 |
| Inline sub-plans (`Project`, `PathSearch`) | +3 | A `SUBQUERY` expression inside a comprehension, quantifier or `reduce` runs its sub-plan, an extra child of the holder, at each evaluation. The holder evaluates the row from the start again after each call, from the row's `rand()` state, so every replay makes the same calls with the same arguments. A memo in a temp stream keeps each call's result in evaluation order: a replay takes the k-th result for its k-th call, and a missing one writes the Argument row (the holder's input columns, then the arguments) and calls the sub-plan, with an `EXISTS` result true when it gives a row, and a `COUNT`, `COLLECT` or `VALUE` result its first row's value, else 0, `[]` and null. A row of K calls replays O(K²) steps. The memo is dropped when the row ends. Slabs: state 1, argument batch 1, result reader batch 1 |
| `Union`, `UnionAll`, `Minus` | 2; `Minus` 9 | `UnionAll` streams the branches in order. `Union` is `UnionAll` then a `unique` `Sort`. `Minus` (SPARQL) spools both inputs. Rows whose shared variables are all bound are removed by an anti-join on them, one pass over a sorter that holds both sides; a left row with an unbound shared variable, or any left row against right rows with one, is tested by a nested loop over the unbound tails: removed when some right row is compatible and shares at least one bound variable. A left row with no shared variable is never removed |
| `Eager` | 2 | A stage cut, not an operator: the stage below runs to its end into the cut's spool before the stage above starts, and the statement's index postings are flushed in between. On top of a chain it cuts nothing, since the chain's reader starts after the chain ends. Placed where a later operator's effects overlap an earlier operator's reads (12-plan.md) |
| `Create`, `Set`, `Remove`, `Delete`, `Merge`, `UpdateQuads` | 4 | Write through `store` in input sequence order. `UpdateQuads` spools its solutions to a rewindable temp stream, runs the delete template over every row, rewinds, then runs the insert template over every row, so no insertion of one row is deleted by another row (SPARQL 1.1 Update). `Delete` appends the (graph, node) of each node it deletes without `DETACH` to the statement's deleted-node list, a sealed segment per full batch and at its input's end; a node is listed once, since a second delete of it finds it deleted. `Merge` processes rows in sequence order; with a uniqueness constraint it probes `KS_KEY`; without one it probes storage, which already contains its own earlier writes. Tokens of covered text go to the statement's 1-slab token stream, sorted and installed by a stage of their own at each barrier (18-search.md). The slabs of that stream and of the tokenizer come from the statement's account, beside the operator's 4 |
| `MultiwayExpand` (cyclic patterns) | 6 | Binds the next pattern node of a cycle from two or more bound nodes at once: for each input row, opens one cursor per bound node on its sorted adjacency range (`KS_OUT (src, type, *)` or `KS_IN (dst, type, *)`), each yielding neighbour ids in order, and emits the neighbours present in every range by leapfrog intersection, seeking each cursor to the current largest candidate. Parallel relationships and their `rel_id`s are bound afterwards by an `ExpandInto` per pair. Holds one cursor and one decoded block per range: at most 4 ranges in its 6 slabs. A node bound from more ranges, up to 64, intersects the first 4 and tests each candidate against the others with a point read. For a read-only intersection with `far_label`, the operator records the answer to the label test once per candidate node id in a `pc_array` of bytes. At `adj_min_rows` the first four cursors may instead read the statement's ordered adjacency arrays, in chunks of 16 entries. Only ranges of one type and one direction are sorted by neighbour id, so the optimizer uses it only where every edge of the cycle names one type (14-optimizer.md) |
| `Repeat` (Gremlin), `SideEffect`, `Barrier` | 4 | The loop body is a sub-plan. Loop state and side-effect collections are temp streams or sorters. `Barrier` is a spool with optional bulk merge. A read-only `repeat` with post-body tests followed immediately by `limit(1)` can stop after its first result |
| `ConstructGraph` | 1 | Streams one `(subject, predicate, object)` row per solution and template quad that fits; the language core puts a keyless `Distinct` above it, which removes duplicate triples |
| `ConstructTree` | 4 | Streams rows in parent order through a stack of open objects in linked slabs, each building its JSON text in a temp builder; a finished item's text is copied into its parent, and a failed non-null field nulls its nearest nullable parent (16-languages.md). A list field flagged `PLAN_TREE_FIELD_ITEM_NON_NULL` keeps its items in its own builder until it closes: a null or failed item records its error and nulls the list, or its nearest nullable parent when the list is non-null |
| `Result` | 1 | A `Result` without columns takes its input and gives no row. Holds at most the result credit of batches; a writing statement's rows go through a spool first (07-mvcc.md) |
| `Algorithm` | 6 | Runs the algorithm itself on the statement's grant: it steps in `push`, one input row's run at a time, and each call of `push` calls the algorithm's `step` once; its rows go out through `exec_emit`, and while a row's run goes on `push` returns `CN_PENDING`, so the driver calls it again with the same input, whose cells every output row copies. `park` moves its paged containers to their pages and parks its sorter. No background task, ring or second grant exists, so nested and correlated calls follow the stage and `Apply` rules above (17-algorithms.md) |

Long keys: exec gives a sorter keys of at most 32,000 bytes (`EXEC_KEY_WINDOW`). A `Sort` row whose key is longer, a long row, does not enter the sorter: its whole key, in the sorter's form (each key normalized, a descending key's bytes inverted as they pass), then its encoded row go to a temp stream of the operator, and a record of where they lie and the row's `seq` goes to a paged array. When output starts the operator sorts that array in place by key, then `seq`, with a heap sort that reads the records by position and compares two keys through the stream, 30,720 bytes of each at a time; its output is then the merge of the sorter's records and the long rows, where a sorter key that is a prefix of a long key goes first. A unique `Sort` gives one long row per key, and a limited one counts the merged rows itself. A long row costs nothing while no key passes the window. A combining `Sort` merges long rows in the same order and passes their partial states to `Aggregate`. `AggFanout` streams long order keys into temp large values. `Join` and GraphQL's `graphql_after` keep one key the same way, its first 32,000 bytes in a slab and the rest in a temp stream, and compare the other key with it as it is made, so a cursor orders any key the sorter orders. `Minus` refuses a key above 32,000 bytes with `CN_ERR_UNSUPPORTED`.

Tests compare each of these operators with a simpler plan: `HashJoin` with the sort-based `Join` (`u_exec_hjoin_equal`, `u_exec_hjoin_spill`), `HashAggregate` and `HashDistinct` with the sort-based plan (`u_exec_hagg_equal`, `u_exec_hdistinct_equal`), and `MultiwayExpand` with the plan of `Expand` and `ExpandInto` (`u_exec_lang_cycle`, `x_opt_rewrites_off_equal`).

## Dense columns

A read-only single-stage node scan without a predicate can pass aligned property spans through a plain column projection to a blocking hash group. The scan consumes a span only after checking owner IDs, types and all required columns. A gap or an unsupported expression returns the rest of the input to ordinary batches. Profiling by operator uses ordinary batches.

For a short string key, the group accumulates counts and integer sums by dictionary code within a span, and merges occupied bins by the length and bytes of the key. A second small integer key can share the lookup word. Codes never identify values across blocks. Cached records expire on spill. For raw short strings, a distinct operator can instead order pairs of the group hash and the inline value, then collapse equal runs. A hash collision between unequal values sends the rows to the hash table.

Dense numeric batches can share one pass over a column for count, sum, average and extrema. Integers accumulate in 128 bits. Finite doubles accumulate by exponent into signed limbs before carrying into the exact sum. Selections, nulls and nonfinite values keep the individual aggregate steps.

For a limited sort, the full heap can send its worst key back to the scan. A packed integer range outside the threshold is skipped. Tied integers remain eligible for secondary ordering. A single ascending string key needs one comparison per dictionary code in a span, since equal strings already in the full heap arrived first.

An unlimited stable sort of two non-null integer columns can normalize the sign and direction bits and sort the pairs by byte, secondary key first. For a single key, the other word carries the payload. The output decodes the pair after sorting. Pair buffers use granted slabs for both sides. A refused allocation or an incompatible batch passes the buffered rows to the ordinary spilling operator. A result with matching columns can pass through an unselected batch.

## Repeated reads

After 64 node property lookups, a read-only statement can retain encodings of up to 39 bytes in direct-mapped slots. Each hit checks the graph, node and property key. A missing page uses a fresh slab grant. A denied grant leaves the existing pages usable, and misses read the store. Closing the statement returns all pages.

For string equality, a column scan can test a short bound against inline strings before it builds a row. The expression evaluator still checks the candidates. A fixed-width column consumes the matching property cursor entry as it fills each cell.

For counted joins, a dense build run with one full key and a single ordered integer inequality can use binary search. The build verifies monotone values and a stable validity mask. The probe counts the true prefix or suffix, including ties according to the comparison. A uniform run without a predicate contributes its length.

## Variable-length paths

The search keeps one adjacency `store_iter` per pushed batch and moves it with `store_iter_range` from node to node, closing it before the push returns. A label test `n:L` in an expression reads `store_node_has_label`.

`PathSearch` runs a product of the graph and the pattern's automaton. Which states it may drop depends on the plan node's path mode, selector and predicates, never on memory.

For a bound pair with a history-independent shortest search and no predicates but a test of the end, the two breadth-first frontiers advance a whole level at a time, always choosing the smaller frontier. The reverse search follows incoming automaton transitions, including empty steps. Forward enumeration checks the remaining distance against the reverse distances, and keeps ties and the order of the forward traversal.

History matters for a search when any of these holds: the mode is `TRAIL`, `SIMPLE` or `ACYCLIC` and the automaton has more than one state that can consume a relationship; a predicate that takes part in the search refers to more than one element of the path and is not compiled into the automaton, monotone or not; or the selector counts paths or lengths beyond the first (`SHORTEST k` with `k > 1`, `SHORTEST k GROUP`, `ANY k`) in a mode other than `WALK`.

| Case | What may be dropped | State |
|---|---|---|
| Enumerate all paths (`ALL`), any mode | Nothing by history. `TRAIL`: a path is not extended by a relationship already in it or bound elsewhere in the same uniqueness scope. `SIMPLE`, `ACYCLIC`: not by a node already in it | Depth-first: frames `(node, automaton state, adjacency cursor key)` in a `pc_array`, the path read back from them. Membership walks the current path |
| Reachable endpoints (SPARQL `*`, `+`; existence predicates), only when history does not matter | A `(node, state)` pair is expanded once per start. Valid because only the set of end nodes is asked and, without history, any walk can be replaced by another walk to the same pair. An existence test where history matters uses the last row and stops at the first match per start | Breadth-first per start: the queue, the `(node, state)` pairs and their predecessor edges in `pc_array`s; the visited set a paged hash table keyed by `(node, state)`, cleared per start by a generation tag |
| `ANY SHORTEST`, `ALL SHORTEST`, `shortestPath`, `allShortestPaths`, when history does not matter | A `(node, state)` pair is expanded at its first level only, keeping one predecessor (`ANY`) or every predecessor of that level (`ALL`). Valid in `WALK` mode because continuations of a pair do not depend on how it was reached; valid for a single-state automaton in `TRAIL` mode because a shortest walk in it repeats no relationship | Predecessor edges per `(node, state)` pair, as in the row above; paths rebuilt by walking them |
| `ANY SHORTEST`, `ALL SHORTEST`, `shortestPath`, `allShortestPaths` in `TRAIL` mode when only a length bound makes history matter | Nothing at first: the `(node, state)` breadth-first search of the row above runs, and its shortest walks that repeat no relationship are returned (for `ALL`, every such walk of that level). Only when none of them is a trail does length-ordered trail enumeration start, from that level. Valid: no trail is shorter than the shortest walk | As the row above; then as `ALL` |
| `SHORTEST k`, `SHORTEST k GROUP`, `ANY k` in `WALK` mode | A pair is expanded at its first `k` distinct levels. Valid: a walk among the `k` shortest lengths to its end passes every intermediate pair at one of that pair's first `k` levels, else `k` strictly shorter walks would exist | Predecessor edges with up to `k` levels per pair; enumeration in length order, cut after `k` paths or `k` lengths per `(start, end)` |
| Any selector when history matters | Nothing by product state | Length-ordered by iterative deepening: a breadth-first pass over `(node, state)` gives the shortest walk to an end, then one depth-first pass per length `ℓ` from there emits the matches of exactly `ℓ` relationships, the stack as in the `ALL` row; per-`(start, end)` counters in a `pc_array` record what is satisfied, and the passes stop when every end is served or no path reaches `ℓ`. The first match (`ANY SHORTEST`), every match of the first matching length (`ALL SHORTEST`), the first `k` matches (`SHORTEST k`), every match of the first `k` distinct matching lengths (`SHORTEST k GROUP`); matches of one length come in adjacency order |

- Relationship identity is the `rel_id`, carried with its endpoints and type. Parallel relationships are different. An undirected self-loop is matched once.
- A match is its path and what each group variable takes along it. An automaton that reaches one match through two state sequences emits it once. When the automaton has a state with two moves or a move without a relationship, each row keeps a paged hash set of the matches it has emitted, keyed by two 64-bit hashes, with each match's exact key (its path and what each binding takes at each position) in a paged spill. A hash hit counts only when the kept key is equal, so a collision never drops a match. A selector counts each match once.
- A bound relationship list `[rs*]` is followed element by element, in order and direction. It is a `Seek` per element, not a search.
- Uniqueness across the comma-separated patterns and fixed parts of one `MATCH` is enforced by a `UniqueRels` check placed where the last relationship of the scope is bound. When every checked column of a batch is a relationship column (one relationship or null per row), the check compares the graph and relationship id in place, with one comparison per pair of columns. A column that may hold a list is walked item by item. `PathSearch` receives the already-bound relationships of its scope and refuses them early, which is safe because the constraint only gets tighter along a path.
- Predicates. Per-element predicates (type, direction, property tests on one hop) are part of the automaton. A path-level predicate that is monotone along the path (`all(...)` over its elements, "at most one `Bad` node") cuts a path when it first fails. It still makes history matter: two prefixes that both pass at a pair can differ on every continuation, so neither is dropped for the other. Every other predicate that takes part in the search according to the language (15-opencypher.md for `shortestPath` with `WHERE`; the GQL text for inline `WHERE` in path patterns) makes history matter, so the last row applies and the search continues past the shortest length until a matching path is found or the frontier is empty. A predicate that reads the end of the path and the input row alone (`plan_path_search.end_predicate`: the label or the properties of an end that the search finds) keeps all the paths to an end or none. History does not matter for it: the breadth-first search runs as without it, and each end is tested before its paths are rebuilt. Predicates that the language applies after selection are an ordinary `Filter` above `PathSearch`.
- `park` moves every container to its pages, writes their handles to a forward stream, then gives back both slabs. `unpark` reads the handles back and rebuilds the rest, and the search resumes from the kept adjacency keys, as after a full output batch.
- Membership in a path (a relationship in `TRAIL`, a node in `ACYCLIC` and `SIMPLE`) is a walk over the path up to 64 steps. Past that, it is a per-path count of each member in a paged table, maintained as the depth-first walk pushes and pops. A quad is keyed by the ids of its pairs `(s, p)` and `(o, g)`, so all four ids tell quads apart.
- A refused page (`CN_ERR_NO_FRAME`) at any point of a row's search begins that search again: it finds the same paths in the same order, and passes by the ones already given.
- Depth has no limit. The output and the last row's frontier can be exponential. The statement stays cancellable, and its temp use is bounded by the temp limit.

## Statement semantics the executor guarantees

- A call whose arguments are constants, parameters, or lists and maps of them, of a function that is deterministic in one statement (its clock included), has one value for every row. Each worker evaluates it at the first row that needs it and keeps the value when it is stored inline; no row, no call, so an error in it rises only where a row would raise it.
- The wall clock and the statement's random seed are read once at statement start. `rand()` is evaluated once per row and expression instance from a counter-based generator keyed by (statement seed, expression id, row identity), so it does not depend on threads.
- `SKIP` and `LIMIT` expressions are evaluated once per execution.
- A projected value is computed once and carried. Later operators never evaluate its expression again.
- A node takes any number of labels: a write keeps the label ids of the node it changes in its scratch slab, and the ones past 112 in a paged array. It sorts them in place and interns the set through `store_intern_set_each`, which reads them by position.
- A write operator has any number of steps (one `CREATE` of thousands of nodes and relationships). What each of the row's first 500 steps made is kept in the operator's scratch slab, and what the later steps made in a `pc_array` whose handle is in the same slab.
- Writes run to completion regardless of later `LIMIT`, filters or aggregates: the planner places the write below them and an `Eager` after it when needed. An early stop ends the inputs of the operators below a satisfied `Limit` up to the first `Eager`, write or blocking operator, and closes them; nothing below that point is stopped. A `Limit` that has given its rows calls `exec_input_done`: the stage driver marks the operators before it in its stage finished without calling them again, drops their batches and reads no more of the stage's spool, so the stages above never run again and close with the statement; a `Limit` inside a sub-plan ends that sub-plan's frame the same way. The driver takes the stop only when the plan holds no write (`exec_ctx.read_only`, set by the api from `plan_readonly`), in a read-only or a read-write transaction alike; under a plan with a write the `Limit` skips the remaining rows.
- Deleted entities stay in rows as references. `type(r)` of a deleted relationship reads the identity. Property and label access raises `EntityNotFound` when the entity is not visible to the statement.
- Any error rolls back the statement (07-mvcc.md).

## Data structures

| Structure | Size |
|---|---|
| Batch | 1 slab |
| Operator control block | 512 bytes, in the control slab of its frame, whatever stage runs. State above 512 bytes (cursors, saved keys, decoded blocks, aggregate states) lives in the operator's slabs and goes to its park image when it parks |
| Frame (the root or a sub-plan) | 1 control slab: its state and stage list in 3,840 bytes, at most 64 control blocks, 31 stage spools and the counts per operator |
| Large-value table entry | 48 bytes in the statement's sparse `pc_array` |
| Sorter | 4 slabs minimum (1 workspace, 1 output, 2 inputs), 6 with long keys, as in `Sort`; a handle of 320 bytes; the run list on disk in segments |
| `pc_array` handle | a handle of 256 bytes and no page fixed between calls |

## Invariants

1. For every operator, every input, every grant ≥ `min_slabs` and every `N`, the output bag (or sequence, where order is defined) equals the output at an unlimited grant, and the reported error is the same.
2. An operator at its minimum makes progress on every `push` and every `finish` turn.
3. After `park`, the statement holds exactly its parked floor. The driver seals the active stage spools and gives back the reader windows, including that of the deleted-node reader. A paged array keeps the write scratch and the unfinished batches that own no other resources. Their slots in the control slab identify where to restore them on resume.
4. Temp extents in use never exceed the temp limit, and all of a statement's extents are free after it ends, whatever the outcome.
5. No operator reads a version that its statement must not see.
6. `PathSearch` returns exactly the paths that the mode and selector define, for every grant.
7. The C stack depth of execution does not depend on plan depth, nesting, stage count or expression depth.
8. No function of an operator returns while holding a buffer pin or an arena pin.
9. Every temp large value is dropped exactly once: when its last holder lets it go, or when its statement's table closes.

## Memory and spill

This file is the spill design. Every row of the operator table names its path, and every path is a temp stream, a sorter or a paged container.

## Failure modes

| Failure | Result |
|---|---|
| `CN_ERR_TEMP_FULL` or temp I/O error | Statement fails with the first error, rolls back, frees its extents |
| Temp extent CRC mismatch | `CN_ERR_CORRUPT_TEMP`, statement fails |
| Grant cannot grow | Disk path, slower, same result |
| Cancel | Statement ends within one turn |
| A single value larger than the temp limit | `CN_ERR_TEMP_FULL` |

## Tests

- `u_exec_wait_descriptor`: at `N = 1`, an operator meets a closed index gate, then a pending system transaction: each time the task parks on the armed word, the worker runs the builder or the system transaction, and the operator resumes at its kept position; a full downstream spool returns `CN_PENDING` and never parks; `CN_WAIT` at every store write's edit boundary installs nothing twice.
- `u_fn_lists`, `u_fn_strings`, `u_fn_convert`, `u_fn_math`, `u_fn_graph`, `u_fn_aggregates`: each builtin function and aggregate on short inputs, on inputs past an inline value, and on its errors, with no temp large value left live.
- `u_fn_temporal_construct`, `u_fn_temporal_parse`, `u_fn_temporal_truncate`, `u_fn_temporal_fields`, `u_fn_temporal_arith`, `u_fn_duration`: the temporal constructors from maps, text, other temporals, the epoch and the clock, truncation, every accessor, temporal and duration arithmetic, and durations with their fractions, on the TCK's rows and its error rules.
- `u_fn_registry`, `u_fn_signature_args`: every builtin row resolves by name and id, a call through the evaluator reaches the library, and a registration signature keeps its argument names and types.
- `u_fn_vector`: `vector(list [, type])` builds f64, f32, f16 and i8 vectors, inline and large, and refuses a null, non-finite or out-of-range item, an unknown type and a non-list.
- `u_fn_graphql`: GraphQL's `id`, `contains`, `startsWith` and `endsWith`; `graphql_cursor` and `graphql_after` round-trip inline and large keys, keys of 40,000 and 40,001 bytes that differ past the 32,000-byte window in both directions, follow the Sort order, and turn a malformed cursor into a value error.
- `u_fn_sparql_terms`: `STR` gives an IRI's text, a literal's lexical form and the canonical forms of native numbers (`1.5E3`, `2.0`); `LANG`, `IRI`, the `IS*` tests, `BOUND`, `SAMETERM`, `COALESCE` and `IF` with its effective boolean value; a blank node or an unbound argument is an error, the unbound value.
- `u_fn_sparql_strings`: `STRLEN`, `SUBSTR` with XPath rounding, `STRSTARTS`, `STRENDS`, `CONTAINS`, `STRBEFORE` and `STRAFTER` under the argument compatibility rule, keeping the first argument's language tag; `CONCAT`, `ENCODE_FOR_URI` and `LANGMATCHES`; a 3,000-byte string in and out.
- `u_fn_sparql_numbers`: `ABS`, `CEIL`, `FLOOR`, `ROUND` (half toward positive infinity) on integers, doubles, and decimals; `RAND` in [0, 1).
- `u_fn_sparql_dates`: `YEAR` to `SECONDS` (a decimal), `TIMEZONE` and `TZ` on a dateTime with an offset, in UTC and without one. `NOW` is a dateTime.
- `u_fn_sparql_hashes`: `MD5`, `SHA1`, `SHA256`, `SHA384` and `SHA512` match the RFC 1321 and FIPS 180 vectors, also over a million bytes read from a temp large value. `UUID` and `STRUUID` give version 4 identifiers.
- `u_fn_sparql_aggregates`: `SAMPLE` takes the first bound value and is an error over none. `GROUP_CONCAT` joins plain and language-tagged strings with the default or a given separator, and gives `""` over no rows and an error for any other value.
- `u_fn_sparql_casts`: `DATATYPE` of native values and of a language-tagged literal; the casts to `xsd:integer`, `xsd:decimal`, `xsd:double`, `xsd:boolean`, `xsd:string`, `xsd:dateTime` and `xsd:date` from native values and from XSD lexical forms, white space around them allowed. `xsd:string` writes the XPath form of a number, `2.5` for the double `2.5E0`. The text `Infinity` as `xsd:double`, `1e3` as `xsd:decimal` and any other text outside the lexical form are errors.
- `u_fn_sparql_iri`: `IRI(text, base)` resolves every normal and abnormal example of RFC 3986 section 5.4 against its base.
- `u_fn_case`: `toUpper` and `toLower` use the full Unicode 17.0.0 case mapping, so `ß` gives `SS` and `ǆ` gives `Ǆ`. The test also covers Greek, null and type errors, and a 3,000-byte string.
- `u_fn_sparql_case`: `UCASE` and `LCASE` use the same mapping and keep the language tag. The test also covers errors on an IRI, a number and an unbound value, and a 3,000-byte string.
- `u_fn_gremlin_convert`: asString, asBool and asNumber over strings, numbers, booleans, nulls, lists and a 3,000-digit string.
- `u_fn_gremlin_text`: concat, conjoin, substring with negative and empty ranges, and the six text predicates with non-string inputs.
- `u_fn_gremlin_collection`: index, combine, the set steps, product, unfold and select of keys and values, with empty, null, wrong-type and 3,000-item inputs.
- `u_fn_gremlin_set_ops` checks the set steps on lists with repeated values.
- `u_fn_gremlin_local`: the local list steps (count, sum, mean, min, max, dedup, limit, skip, range, tail, sample) with nulls and bad positions.
- `u_fn_gremlin_operator`: the sack operators, a zero divisor, overflow, an unknown operator name, and coin's probability bounds.
- `u_fn_gremlin_path`: simplePath and cyclicPath over short, empty, null and wrong-type paths.
- `u_fn_gremlin_large`: the local steps, simplePath and cyclicPath over inputs past the inline size.
- `u_fn_gremlin_edge`: outV, inV, bothV and otherV on a relationship, with bad inputs and a 3,000-item path.
- `u_fn_gremlin_aggregate`: count, sum, mean, min, max and fold over rows with nulls, no rows, and 3,000 rows.
- `u_fn_gremlin_large_text`: the string steps, over a 3,000-byte string.
- `u_fn_gremlin_large_list`: unfold, combine, difference, intersect, disjunct, and the local steps, over 3,000 items.
- `u_exec_gremlin_elements`: the element steps over the store: label, key, value, element, values, properties, valueMap, propertyMap and elementMap of nodes and relationships.
- `u_fn_gremlin_merge_map`: a merge of two maps keeps every entry, and the second map's value wins on a shared key.
- `u_fn_gremlin_local_forms`: the per-item forms of the string steps over lists, including a 3,000-item list.
- `u_fn_gremlin_group`: the group aggregate over key and value rows, with list values, a count reduction, a single key, no rows, and 40 distinct keys.
- `u_fn_gremlin_tail`: tail(n) over 5 rows (including n above the row count and n = 0), over no rows, and over 3,000 rows with n = 2,000.
- `u_fn_gremlin_math`: the expression language of the math step: operators with their precedence and associativity, the functions and constants, `_` and named variables, long expressions and deep nesting, and its errors.
- `u_fn_regex_syntax`: the accepted and rejected forms of the Java and XPath dialects.
- `u_fn_regex_unicode`: classes, properties, scripts, blocks, case folding and 4-byte characters.
- `u_fn_regex_captures`: groups, named groups, back-references, and unset spans.
- `u_fn_regex_lookaround`: look-ahead, look-behind, atomic and possessive matching.
- `u_fn_regex_xpath`: XPath flags, blocks, class subtraction and what only XPath rejects.
- `u_fn_regex_large`: a 100,000-instruction program, 100,000 nested groups, `(?:a{1000}){1000}`, a 3 MiB text, and a 100,000-deep unclosed nest that is a syntax error.
- `u_fn_regex_functions`: the functions registered per language, with nulls, wrong types, flags and language tags.
- `x_lang_regex`: 5,562 cases generated from JDK 17, for whole-match and search, with group spans. For `(a*)*` and `(a?)*` only the match result is compared.
- `u_exec_lang_sparql_regex`: `REGEX` and `REPLACE` through the SPARQL front end.
- `u_fn_sparql_typed_aggregates`: `COUNT`, `SUM`, `MIN`, `MAX` and `AVG` with XPath typing: integer, exact decimal and double sums, `AVG` as a decimal of up to 24 fractional digits rounded half-even, empty groups, a non-numeric input as an error, and a merge of two states.
- `u_exec_sparql_literals`: `STRDT` on its native and literal paths (a datatype IRI that the dictionary lacks is interned in graph 0, also after a wait), `STRLANG`, `DATATYPE`, the ranges of the derived integer types, integer results past 64 bits as `xsd:integer` literals, and `TIMEZONE` as an `xsd:dayTimeDuration` literal.
- `u_exec_sparql_float`: the `xsd:float` cast and its canonical form, and `ISNUMERIC`, `ABS`, `CEIL`, `FLOOR` and `ROUND` on `xsd:float` literals.
- `u_exec_sparql_derived_ints`: `ISNUMERIC`, `ABS`, `CEIL`, `FLOOR` and `ROUND` on literals of the derived integer types, including values past 64 bits.
- `u_exec_sparql_bnode`: `BNODE()` yields a blank node, and two calls differ. A writing statement takes the ids from graph 0's term sequence and replays a wait, while a statement that cannot write takes ids from 2^63 up.
- `u_exec_stage_min`: a plan of `Values`, `Filter`, `Project`, `Sort` and `Limit` gives the same rows at 16 slabs, where its stages are cut, and at 40, and gives every slab back. Chains of `Filter` that pass their batches on as selections give the expected rows, temp large values included.
- `u_exec_empty_row`: rows without columns. An `Argument` without a caller gives one, and a `Project` over it gives its column at 16 and 40 slabs. A `Result` without columns gives no row. 1,500 such rows from a `Values` pass a `Sort`, a `Limit` and the stage cuts of a 16-slab grant.
- `u_exec_batch_format`: the batch layout and capacity. Every cell kind round-trips, oversized rows spill, and `exec_batch_check` refuses each bad field alone.
- `u_exec_batch_overflow`: a 1,200-column schema keeps an inline body for a sparse row and streams a dense one that holds a large value. Every column reads back after a copy into the same and a shifted schema, a sorter record and a spool. An out-of-order overflow column and a bad inline body are refused. Dropped rows, open or streaming, and the large body give back every temp large value.
- `u_exec_spool_segments`: sealed segments, forward and rewindable reads, park and resume mid-segment, and `exec_spool_first`. Closing a spool in every state gives back every extent. 2,000 batches of one row, each in a slab laid out for 1,024, are read back whole and take at most 64 extents, where their slabs' bytes would take over 300.
- `u_exec_lobs_table`: temp large-value counts per first page, the drop at zero, and a close that drops what is left.
- The engine test file `tests/unit/api_engine` (20-c-api.md) also holds the exec cases that need the real store: `collect()` under a group key in input order after an `ORDER BY`, `DISTINCT` inside it, and `+` joining a string and a number with the number as its text.
- `u_exec_expr_eval`: postfix compilation and evaluation, three-valued logic, comparisons, and checked arithmetic with its detail codes. Outside the SPARQL modes, arithmetic on two values that are not both numbers is Cypher's: `+` joins two strings, appends to a list on either side, and adds a duration to a temporal value or to a duration. `-`, `*` and `/` take the temporal forms, and anything else is `CN_ERR_TYPE`.
- `u_exec_expr_arena`: 100 statements, each in its own arena and each with a `Values` node of 500 rows of two cells, keep the temp file within 1 MiB.
- `u_exec_expr_deep`, `u_exec_lang_long_expressions`: a sum of 100,000 terms nested to the left and to the right, 600 strings of 500 bytes joined, a list of 20,000 integers under `IN`, a list of 600 strings of 500 bytes, a list of 9 items and a list of two long lists. In Cypher: a map of 1,000 keys with one given twice, a sum of 5,000 terms, an `OR` of 3,000 tests and an `IN` list of 20,000 items.
- `u_exec_expr_values`: property reads on maps, nodes and relationships; `IN`; list and map literals; index and slice on inline and large lists with negative and out-of-range positions; the four quantifiers with nulls, nesting and a body longer than one instruction block; label tests on nodes and relationships; a name created by the statement that an earlier evaluation missed; deleted-element errors; searched and simple `CASE` that run only the branch taken and give null or unbound on a miss; and list comprehensions and `reduce` with filters, nesting, an accumulator rebuilt from itself and a large result.
- `u_exec_element_functions`: `labels` of nodes with 0, 1 and 3 labels, `type` of a relationship, `properties` and `keys` of an element in key order, null and wrong-type inputs, a deleted element, and the same calls found by name inside a `Project`.
- `u_exec_func_registry`: find, register, duplicate refusal and ids. 1,500 host registrations, which go past one slab of entries, each keep their id and their place.
- `u_exec_stage_plan`: the stage list against the grant, whole-input cuts above non-parking operators, an `Eager` that cuts a whole stage at any grant and makes no cut on top of a chain, and the order of the `EXPLAIN` list.
- `u_exec_op_slabs`: every operator declares at most `EXEC_OP_MIN_MAX` slabs.
- `u_exec_procedure_slabs`: two calls of a procedure that registers 9 slabs are cut into a stage each at `G_MIN`, the second starting once the first has ended, and share one stage at 40 slabs, with the same rows; a procedure that registers 10 is refused.
- `u_exec_long_chain`: a chain of 300 operators, `Filter` and `Sort` in turn over `Values`, goes past 64 operators and 32 stages. The top part reads the rest through a feed, which cuts it again, and the rows come out in the last sort's order.
- `u_exec_write_ops`: Create, SetProperty, SetLabels, RemoveProperty, RemoveLabels and Delete over a store double, with and without a `CN_WAIT` at every change, give the same rows and store state; of the written indexes, a full-text one that two writes declare is registered once and flushed at the `Eager` above the writes and again at the end, while a value index and a constraint, which store keeps itself, are not registered; the descriptors store keeps a pointer to last until the statement ends; the statement ends with one `store_stmt_check`, and an orphan it reports fails the statement with `CN_ERR_CONSTRAINT`; before it, a node deleted without `DETACH` is checked for leftover relationships: deleted before its relationships in one row over two rows (`u_api_engine_cypher_decisions`) or in a later clause it passes, and with one left (Delete1[7]) the statement fails with `EXEC_DETAIL_DELETE_CONNECTED` before `store_stmt_check` runs.
- `u_exec_unwind_ops`: `Unwind` of a list per row, of null and `[]` (no row, or one null row when optional), of a value that is not a list (itself), and of a large list from `range()` across emits, with the row cut at a full batch keeping its element and no temp large value left counted.
- `u_exec_lang_unwind_range`: a step of 250,000,000, a negative step, a range that ends at the largest integer, an empty range, a null bound, a bound read from the row, 100,000 integers counted and summed, and a step of 0 and a string bound as errors.
- `u_exec_inline_subquery`: under a `Project` over two rows, `VALUE`, `EXISTS` and `COUNT` subqueries inside `reduce` bodies and filters, a subquery whose argument is `rand()`, 60 calls in one row, and `VALUE { x } = x` for each `x` of `[rand(), rand(), rand()]` give the same values on every row.
- `u_exec_eval_term_id`: a function that asks for a term's id in a read-only statement finds a known term, interns a new one through a store wait, opens store's statement state once, and fails outside a transaction.
- `u_exec_unique_rels`: `UniqueRels` drops a row whose relationship columns and lists repeat a relationship, within one list or across columns, and keeps a row with null cells or with the same id in another graph. The same is checked over three relationship-typed columns, which are compared in place.
- `u_exec_lang_fixed_calls`: a call of constants is evaluated once for all rows and never without one, its error rises only at a row that needs it, `timestamp()` is one value and `rand()` one per row.
- `u_exec_lang_regex_kept`: 100 rows compile one pattern once and four alternating patterns four times; more patterns than are kept, a null pattern and patterns that differ by row match as they should.
- `u_exec_wait_replay`: an evaluation cut by a function's `CN_WAIT` runs again with the same `rand()` values.
- `u_exec_write_whole_maps`: with and without a `CN_WAIT` at every change, `SET n += map` sets and removes keys, `SET n = map` and `SET n = m` replace every property of a node, `SET n = n` changes nothing, `SET r += map` writes a relationship, `CREATE` takes its properties from a computed map, `SET n = null` removes every property and `SET n = 5` is a type error.
- `u_api_answers_set_map`: the value of a `SET` item is computed once, before its first change, so a map that reads the properties it replaces gives their old values, with new property names that make the write wait.
- `u_exec_write_new_names`: with and without a `CN_WAIT` at every change, a Create, SetProperty and SetLabels whose label, type and property names are all new intern them at their first row, including the key that `SET n[k] = v` names per row. They write under the interned ids, including for a 1,500-byte name held as a large value. A key that is not a string is `CN_ERR_TYPE`.
- `u_exec_hg_model`, `u_exec_hg_same_hash`, `u_exec_hg_park`, `u_exec_hg_close_early`: the spilling hash group is compared with a plain model over 60,000 random operations, at its minimum with partitions and unbounded, with the same key sequence both ways. At the minimum, the placements of the whole run move fewer than 40,000 slots (a partition that is read back spreads over the table). The other cases are every hash equal and 16 hash values, a park in the output phase, and a close before the end, which leaves no slab and no extent.
- `u_exec_hjoin_equal`, `u_exec_hjoin_expr_key`, `u_exec_hjoin_spill`, `u_exec_hjoin_one_key`, `u_exec_hjoin_long_key`: `HashJoin` gives the bag of the sort-based `Join` over rows whose keys mix integers, `1` and `1.0`, `0.0` and `-0.0`, NaN, null and strings, with one key, two keys, a residual predicate and the not-distinct rule; with a right key that is an expression; over 12,000 right rows at 32 slabs, which writes partitions, and at 200 slabs, which writes none; with 9,000 right rows of one key at 32 slabs (passes); with a key of 100,000 bytes that differs past the window.
- `u_exec_hjoin_count`: the counted join gives the plain join's row count without a predicate, with a vector predicate over values with nulls, with a constant term, with a predicate of another shape, with NaN and list keys, with keys above 32,000 bytes, with every hash equal over 20 keys, after a spill, over empty sides and over several input batches.
- `u_exec_hg_multi`: the multi table at its minimum. 30,000 build records over 5,000 keys go to partitions, 5,000 deferred probes come back, and each build record is met by its key's probe exactly once. The same holds with every hash equal over 3 keys, in passes.
- `u_exec_hagg_pass`: with growth switched off, a `HashAggregate` at the smallest grant it runs at writes at most 64 partitions. The table keeps its first record slab when a spill clears it, or else each later record would spill alone.
- `u_exec_hagg_grant`: with growth switched off, a `HashAggregate` over 6,000 groups writes partitions at a grant of 32 slabs and none at 96, with the same groups: the grant above the stage's minimums reaches the table.
- `u_exec_agg_large_args`: `GROUP_CONCAT` of strings of 1,001 and 64,064 bytes gives through `AggFanout` and its `Sort` what the `Aggregate` gives over its input directly: a `VALUE` list holding a value above 1,000 bytes, or above 32,000 bytes, is a temp large value.
- `u_exec_hagg_choose`: `min` and `max` in a `HashAggregate` give the sort-based plan's bag: over mixed types with `1` and `1.0`, `0.0` and `-0.0` and NaN, with `DISTINCT`, SPARQL's `MIN` and `MAX`, and over strings above 1,000 bytes in a table that spills at a grant of 32 slabs.
- `u_exec_hagg_equal`, `u_exec_hagg_spill`, `u_exec_hdistinct_equal`, `u_exec_hagg_limits`: `HashAggregate` and `HashDistinct` give the bag of the sort-based plan over generated rows with nulls, NaN, `1` and `1.0`, `0.0` and `-0.0` and duplicates as keys; over 20,000 rows at the minimum, which spills, the bag is the same and the row order equals the unbounded run's; 17 keys are refused at open.
- `u_pc_spill_event`: an array that parks its slabs to temp pages gives one `SPILL` with its slab bytes. Arrays that fit, or that open on pages from the start, give none.
- `u_pc_array_grows_run`: an array opened with `PC_HINT_GROW` and filled by `pc_array_write_run` stays in the slabs that its grant grew by and uses no temp page.
- `u_exec_hjoin_int_predicate`: a `HashJoin` with an integer comparison as its predicate, in the vector shape and not, gives the rows of the sort-based `Join`, including nulls.
- `u_exec_expand_ops` compares directed and undirected ranges, optional rows, type and label filters, bound targets, intersections, loops and relationship uniqueness with source spans and partial counts. It checks lazy source sharing, key validation, charged storage and idle eviction.
- `u_api_check_twin` removes one incoming entry, reopens the file, reads both directions and checks the full integrity report for a twin finding.
- `u_op_ordered_edges` checks labelled two-hop counts, filtered and unfiltered starts, and a source that spans output batches.
- `u_exec_lobs_foreign`: a value entered as foreign survives a count, an uncount and the table's close. A counted value is dropped at its uncount and cannot become foreign.
- `u_exec_scan_ops`: node scans by `KS_NODE`, by a `KS_LABEL` range and by label expressions; relationship scans by `KS_OUT` and by `KS_RTYPE` per source; a scan predicate; a scan over a child; id seeks on `KS_NODE`, `KS_OUT` and `KS_RTYPE`; an index seek and a unique constraint's seek through `store_index_range`; and quad scans of the default graph, any named graph, listed graphs and a merged `FROM` default graph through `store_term_find` and `store_term_get`. Output batches that fill mid-range resume at the kept key.
- `u_exec_scan_props`: a node `Scan` with `props` over the store double gives each node its values or null, for a deleted node's leftover value, values of ids no node has, a 300-byte string, a label range and a predicate on a property column, with no point read and one cursor descent per property plus one past a gap of more than a block; a `prop_bounds` entry `num >= 15` reaches the cursor as the 8-byte key of 15 as its low bound; 3,000 nodes over several output batches resume with no cursor left open and at most one descent per output batch.
- `u_exec_scan_columns_refused`: column scans of 200 nodes with three properties, plain, with a predicate and with a bound, with `CN_ERR_NO_FRAME` from one read of the store at a time, give the rows of an undisturbed scan, each once. The row scans, `u_exec_expand_ops` and the `u_path_*` tests repeat every plan the same way.
- `u_exec_join_ops`: inner and left `Join` over sub-plans run into rewindable spools: a predicate on the pairs, null keys that never match under `PLAN_NULL_NEVER_EQUAL`, unbound keys under `PLAN_UNBOUND_COMPATIBLE`, and a group of equal right keys larger than a batch, spilled and replayed for each left row.
- `u_exec_union_ops`: `UnionAll` over sub-plan branches in branch order, with empty branches first, in the middle, last and everywhere, column maps that reorder and pad an unbound column, runs larger than a batch unparked and parked, a `Union` under an `Apply` whose Argument both branches read, and large values released; a `Union` still flagged distinct is refused.
- `u_exec_construct_ops`: one and two template quads over several solutions, a quad skipped for an unbound value or a literal subject, duplicates removed by the `Distinct` above, 3,000 solutions unparked and parked, and a 1,500-byte literal object released.
- `u_exec_repeat_ops`: `Repeat` over sub-plan bodies, with a fixed number of iterations, a body that fans out, a body that ends the loop by yielding nothing, `until` tested before and after, `emit` before, after and with a predicate, the loop counter column, no input rows, a frontier of several batches unparked and parked, and a large value released.
- `u_exec_minus_ops`: `Minus` removes a left row when some right row is compatible and shares a bound variable. The cases are the plain one, no shared variable, an unbound shared variable on either side, two shared variables with one matching, duplicates kept, empty sides, large inputs unparked and parked, and large values released.
- `u_exec_catalog_ops`: `Catalog` creates, clears and drops a named graph, with and without `SILENT`, and checks one without writing. `NAMED` clears every named graph, and `ALL` drops them and clears the default graph, also when no graph is named. A GraphQL schema is stored and read back. Each operation gives the same result with a `CN_WAIT` at every store write, and input rows pass through. An index or constraint operation whose arguments do not fit its layout fails as a malformed plan.
- `u_exec_construct_tree_ops`: `ConstructTree` writes a flat object in field order, lists and 128 nested objects, two parallel relationships as two items, the same nested items again under the next parent, an empty list, null in its place where a `NULL_ON_UNBOUND` value is unbound, an unbound value with and without `PER_ROW`, a false condition, a null in a non-null field that nulls its nearest nullable parent and reaches the root, JSON escaping, a non-finite float as an error, 5,000 items unparked and parked, and a 100,000-character string.
- `u_exec_subplan_park`: while a Join's sub-plan runs, the caller's stage (three filters above the Join) holds no batch and the Join keeps only its state slab.
- `u_exec_join_park`: a left Join parked after every result batch, mid-merge and mid-group, gives back its five batch slabs and returns the same rows as an unparked run.
- `u_exec_spool_lob_release`: a rewindable spool that is read twice gives back the temp large values of its rows when it is closed, so 20 spools in one statement hold no more than one spool's worth.
- `u_exec_join_long_key`: Join keys of about 100 KB on both sides, equal or differing only past the 32,000-byte window, are compared through the window and then through the key's tail in a temp stream.
- `u_exec_agg_fanout_ops`: `AggFanout`, a combining `Sort` and `Aggregate` over input whose groups are interleaved. It uses fixed aggregates (one with a filter, one of two arguments, one with a 2,048-byte state that goes as a large value), collecting aggregates (`DISTINCT` of one and of two arguments, `ORDER BY` descending), and a second 2,048-byte aggregate past the combining bound, at 40 slabs and parked at 16. Four 990-byte keys send records to the side stream, also parked after every turn, merges included, with an order key that is a large value. 600 keys, whose fanout rows keep keys and state in the overflow column, also run parked. Without a key, there is one row over all input and the empty-aggregate row over none. A lone collecting aggregate whose filter drops every row still gives each group its row. Every slab goes back.
- `u_exec_distinct_ops`: `Distinct` on one key keeps each key once at its first row, in key order, with the float 1.0 equal to 1. On both columns every row stays, and with no keys the whole row is the key.
- `u_exec_join_unbound_padding`: under `PLAN_MISSING_UNBOUND`, a left join's unmatched left row and a full join's unmatched rows on both sides read their padded columns as unbound.
- `u_exec_apply_unbound_padding`: under `PLAN_MISSING_UNBOUND` or `PLAN_MISSING_NO_ROW`, the outer rows of a left `Apply` that does not have inner rows read their inner columns as unbound.
- `u_exec_apply_ops`: `Apply` of each kind (inner, cross, left, semi, anti, mark, count) per outer row and over whole chunks of tagged rows, at the minimum grant and a larger one.
- `u_exec_apply_compile_once`: a per-row `Apply` over 100,000 outer rows with a `Filter` inside grows the compile arena no more than over 1,000 rows: each expression and expression list is compiled once per statement, keyed by its plan ref.
- `u_exec_push_yield`: a `push` that returns `CN_PENDING` three times without output ends the turn each time and is called again with the same input. The rows are complete.
- `u_exec_merge_ops`: with and without a `CN_WAIT` at every change, a `Merge` under a one-row-per-chunk `Apply` over three outer rows creates its node at the first row, with its pattern's properties and `ON CREATE`, and matches it at the next two, which run `ON MATCH`; under `PLAN_MERGE_MARK` it writes true then false to `created_col`; a null property in the pattern fails with `EXEC_DETAIL_MERGE_NULL`; a relationship pattern takes its endpoints from the outer row. Merge's writes read the outer row (the Argument's one row) followed by the match row, in the binder's column numbers, and its output is that row after the outer columns, with what it created and the mark.
- `u_exec_procedure_call`: a table procedure called per input row yields 1,502 rows over several batches, called again where a full batch or a `CN_WAIT` stopped it, with string arguments that stay put across calls; a failure inside a row runs the cleanup the procedure set; a procedure with no outputs passes each input row once, reads the host object, and refuses with `CN_ERR_SEMANTIC` outside autocommit; the procedure sees the statement's graph, and one that declares writes opens the store's statement state while one that only reads does not.
- `u_exec_sort_long_keys`: four rows have one key each, a list of 39,600 bytes that is equal in three rows and differs in its last byte in the fourth. A `Sort` gives the equal ones in input order and the other last, and a unique `Sort` gives two rows.
- `u_exec_sort_store_keys`: a `Sort` on two keys that each read a property orders by both, the first descending. The operator builds each record in a slab of its own, because a key expression's store reads reuse the worker's decode scratch.
- `u_exec_topk_heap`: `TopK` with limits of 1, 10, 300 and 1,000 returns the first rows of the full `Sort` in the same order, with ties in input order. It runs over 5,000 integer rows with many equal keys (ascending, descending and on two keys) and over 1,000 rows with 600-byte string keys.
- `u_exec_sort_drop_refs`: rows wider than a batch row move cells to temp large values. A `Sort` that outputs them all, a `TopK` 1 and a `unique` `Sort` over equal keys each leave the statement's count of temp large values as it was. Closing a stage whose last spool read ended in its input slab gives back no reference twice.
- `u_exec_aggregate_ops`: `Aggregate` over rows ordered on the group key, with aggregates of no, one and two arguments and a `DISTINCT` one, across input and output batches at 16 and 40 slabs, and parked after every result batch. Without a key it gives one row over all the input, and the empty-aggregate row over none; with a key it gives no row over no input. 17 states of 4,096 bytes go through the paged array. A state that owns a slab parks through its own hooks, and a step that fails in the middle of a group gives every slab back.
- `u_exec_agg_column_args`: count, sum, avg, min, max and collect over an argument that is one input column, which the Aggregate reads from the batch without the interpreter, give the same results as over the same values through an expression, for integers, floats with NaN and both zeros, strings, nulls and mixed rows. min and max compare two integers or two non-NaN floats directly.
- `u_exec_long_key_cut`: `ORDER BY` a string above an `Apply` of 1,200 outer rows and above an `Eager` cut, at every grant from the smallest that runs to 40 slabs. The rows equal those of the plan without the `Sort`. At the smallest grant, no stage switch asks the `Sort` to park while it takes rows (`exec_sort_test_input_parks`).
- `u_exec_emit_stack`: a 64-operator stage and a 5,000-stage plan stay within the stack bound.
- `u_exec_no_pin_return`: every operator function returns holding no pin (the driver checks the pin counter). The plan has 8 `Expand`s and a `Sort` in one stage.
- `u_exec_no_frame_retry` injects `CN_ERR_NO_FRAME` at open, push and finish after an `Eager` cut. Startup resumes at the interrupted operator and produces the row once.
- `u_exec_segmented_spool`: a statement parked at every turn holds at most its parked floor, with spools, `Eager`, two registered full-text indexes and the deleted-node list crossing stages. The driver saves the overflow catalog entries when parked and renews borrowed pointers by catalog id on resume.
- `u_exec_lob_refcount`: a 2,000-byte value fanned out by `Expand` to 10^5 rows, joined and spooled, is freed once; a streaming `UNWIND` of 2 × 10^5 computed large values, 321 MB in all, and a string joined from 6,000 pieces in one `reduce` both run under a 64 MiB temp limit and leave no temp behind.
- `u_exec_identity_any_n`: `collect` without order, `rand()`, the reported error and `min(1, 1.0)` are equal at `N` = 1, 4, 16 and every grant, with morsel, batch and outer-row ids started near 2^32 and 2^63.
- `u_exec_smallest_error`: two failing rows in different morsels at `N` = 16: the smaller is reported in every run.
- `u_op_minus_merge`: `MINUS` of two 10^5-row bound results runs, in merge time under `b_api_engine`; unbound cases equal the nested-loop oracle.
- `u_exec_early_stop_write`: `MATCH … CREATE … RETURN … LIMIT 1` creates every node.
- `u_exec_lang_limit_stops`: `UNWIND range(1, 1000000000000)` under `LIMIT 3`, `SKIP 2 LIMIT 2`, `LIMIT 0`, a `LIMIT` below an aggregate, above a filter, above a scan and an unwind, above a sorted stage and inside a `CALL` subquery per row, each ending at once in a read-only transaction.
- `u_op_percentile_one_pass`: `percentileCont` and `percentileDisc` on groups of 1, 2 and 10^6 values.
- `u_exec_call_status`: `CN_CALL` never reaches the API; nested `Apply` to depth 1,000.
- `u_exec_cancel`: cancel during an expression of 10^6 steps, a 1 GiB value, a merge and a wait ends the statement cancelled; under `b_api_engine` it lands within a second.
- `u_tmp_read_while_append`: a stream is read at random offsets below its length while appends continue, across extent boundaries and inside the writer's tail. 100,000 offsets are recorded, and each old one is read again in turn.
- `u_tmp_stream_modes`: a `TMP_FORWARD` stream read past three extents rejects `read_at` and `rewind` below `retained` with `CN_ASSERT`, as it does a reader closed after the drop. It leaves no index entry for a freed extent while another stream reuses that extent. A `TMP_REWINDABLE` stream reads offset 0 after 1 GiB of appends.
- `u_tmp_stream_save`: a rewindable stream with an index page and a forward stream read past its first index page are saved, which leaves them owning nothing, and then loaded. They read from `retained` to the end and drop whole. An empty stream round-trips. Each field that the saver would not write is refused alone with its message. Saving an unsealed stream traps.
- `u_tmp_stream_edges`: empty, exactly full and unsealed streams, and a reader that follows a writer through its tail. A drop with tail, window and index pages gives back every extent and slab. `tmp_space_new_id` and new streams draw from one counter.
- `u_tmp_free_list`: 2,000 freed extents go to trunks and come back whole. An older trunk put back in place of the newest is refused, and none of its extents is handed out twice.
- `u_tmp_limit`: at every count of free extents, the append that needs one more, for data or index, fails with `CN_ERR_TEMP_FULL`, and so does every later call of the stream. The drop frees everything. The test also covers a `temp_max_bytes` below one extent, of 0 and past the largest file.
- `u_tmp_pages`: pages of 1 to 16, dirty, written or in flight, leave the pool when freed, and a stream reusing their extent reads back its bytes; a count of 0 or 17 or a first page inside an extent returns `CN_ASSERT`.
- `u_tmp_concurrent`: 8 tasks on 4 workers take and free hundreds of extents each, so trunks spill and load under the others, beside streams of both modes and temp pages. No extent is held twice, and all come back.
- `u_tmp_space_open`: 8 KiB logical sectors are refused, and 4 KiB ones taken whatever the physical sector. A failed geometry query and a pool with no free slot leave no slab held.
- `u_api_sim_large_sector` (`unit_api_sim`): on a disk with 16 KiB physical sectors, an in-memory database and a database file load and sort 20,000 nodes, and the file passes the full check after a crash.
- `u_tmp_trunk_schedules`: 40 os_sim seeds of two tasks that take and free extents across trunk spills and loads, beside a stream. No extent is held twice.
- `u_tmp_trunk_reuse_schedules`: 200 os_sim seeds of two tasks that take two extents and give two back at a trunk boundary, so each round loads and spills a trunk. No request is reused before its collector has stored `done`, and every extent comes back.
- `f_tmp_index_wrap`: stream ids pass 2^32. A stream whose id shares the low 32 bits of a dropped stream's id refuses that stream's index page left at the same place.
- `f_tmp_extent_faults`: failed, short, empty and refused extent writes fail the stream for good with "temp write failed", and the drop frees everything. Lost and misdirected writes, bit flips and a read past the end fail with `CN_ERR_CORRUPT_TEMP`. A failed read gives "temp read failed" and leaves the stream readable.
- `f_tmp_trunk_faults`: a spill that fails, is short or is refused loses its 510 extents and leaves the list as it was. A lost spill or a flipped load abandons the list on disk. A failed or refused load fails only that take, and the next take loads the trunk. No extent is handed out twice. An append that completed an extent before its take failed to read a trunk keeps that error.
- `f_tmp_index_faults`: a flipped index page read fails and the next read succeeds. An index page whose write was lost reads back as another stream's page and is refused. A forward read whose release fails to read an index page, at height 1 and at the level-2 page of a release that empties a level-1 page, returns nothing and fails nothing else, and the next read frees the extents. A `tmp_stream_release_below` that fails leaves the statement's error empty. An append whose index add fails to read the index page leaves the stream as it was, and the next append works. A drop that cannot read an index page twice keeps the statement's error, gives that page back and keeps what it names counted.
- `f_tmp_error_sweep`: past a free list with a trunk on disk, a run of takes, appends, a seal, forward reads with their releases, and drops is repeated with each of its reads failing once in turn. Each call fails alone and changes nothing, the same call made again works, and every extent comes back.
- `f_tmp_drop_errors`: a drop beside another stream's lost index page, a drop whose index page read fails once, and a height-2 drop whose lost level-1 page sits under an evicted level-2 page each give back every extent; then the file makes streams and pages again.
- `f_tmp_page_write_fail`: an index page and a temp page whose writes fail also fail their reads. Dropping them gives back every extent and lets the next stream and pages of the file work.
- `u_op_update_quads_swap`: from `:a :p :b` and `:b :p :a`, `DELETE { ?s :p ?o } INSERT { ?o :p ?s } WHERE { ?s :p ?o }` leaves both triples, at every `N` and with the solution spool forced to temp.
- `u_op_apply_limit_per_parent`: over two outer rows with two children each, `CALL { WITH p MATCH (p)-->(c) RETURN c ORDER BY c.k LIMIT 1 }` returns one child per parent. The same holds with `SKIP 1` and with `TopK`. `EXPLAIN` shows a chunk of one outer row.
- `u_op_aggregate_stream`: `RETURN count(*), sum(x), min(x)` over 10^9 rows streamed at `G_MIN`, with a temp limit of 64 MiB. No temp extent is used. A count grouped on an ordered input uses no temp either, 12 slabs above the smallest limit: its two aggregates run in one stage there. At the smallest limit it runs in two stages, and nested lists of 4,000,000 rows in several, within the 64 MiB. Grouping on the input, which is unordered, streams the count using the sorter.
- `u_path_modes`: parallel relationships, self-loops, a bound relationship list, two trails reaching one node with different used sets and different continuations, a valid trail of 200 hops, each mode around a 70-node cycle with a leaf off its start (paths past 64 steps), uniqueness across comma-separated patterns, 600 distinct matches whose hashes all collide, run plain and parked after every batch, each mode against a brute-force reference on small graphs.
- `u_path_selectors`: every selector giving the same rows in the same order at two grants, with memory held, and parked and unparked after every turn, with and without a test of the end; `SHORTEST 2 GROUP` where the two shortest lengths are a direct relationship and a two-hop path through an already-seen node; a `TRAIL` pattern with a mandatory suffix where the shorter prefix uses the relationship the suffix needs and a longer prefix does not, as a selector and as an existence test (`EXISTS`), both true; `shortestPath` with a non-monotone `WHERE` on the path; `s → b1 → v`, `s → a → c → v`, `v → b2 → t` with only `b1` and `b2` labelled `Bad` and the monotone predicate "at most one `Bad` node": `ANY SHORTEST` and `shortestPath` return `s → a → c → v → b2 → t`; every selector × mode against brute force.
- `s_path_spill`: a trail enumeration whose stack exceeds the limit, a reachability search whose visited set does, and a length-ordered frontier that does.
- `u_path_quads`: a walk over quads in the default graph, in one graph from `graph_expr`, in every named graph, over a `dataset` list with a name the store lacks, and over a negated predicate list. Path values run forwards, backwards and in a named graph. Trails go around a cycle of 70 quads, with a leaf quad that shares `(s, p)` with the first.
- `u_op_float_order`: the sum and average of adversarial floats are equal to the correctly rounded exact sum at all `N` and limits, including `DBL_MAX, DBL_MAX, −DBL_MAX`, subnormals, mixed infinities and NaN.
- `u_op_sparql_join_pairs`: joins and `MINUS` with unbound variables on both sides, several shared variables, and duplicates equal the nested-loop oracle as bags.
- `u_sort_order_stable`: equal keys come out by `seq`. Keys shorter than, equal to and longer than the prefix are ordered by the rule of the sorter section. `seq` 0 and 2^64 − 1 are both accepted.
- `u_sort_unique_combine_limit`: `unique`, `combine` and `limit` give the same output at every grant from 4 to 12 slabs.
- `u_sort_record_bounds`: a key of prefix + 1 bytes, a record of `SORT_RECORD_MAX` + 1 bytes and a combining payload of 4,097 bytes each trap in a child process. The largest legal ones sort.
- `u_sort_edges`: empty input, one record, `limit` 0, and a run list of 35 and 36 runs.
- `u_sort_long_keys`: keys with a shared prefix longer than the prefix are ordered by their full bytes, read in chunks from the sorter's key stream, and never by the prefix alone.
- `u_sort_many_runs`: 300 runs at 4 slabs, the pass count `⌈log_2(runs)⌉`, the slabs held never exceed the grant, and the run list crosses segment boundaries.
- `u_sort_cancel`: a cancel between calls and inside a merge gives `CN_ERR_CANCELLED`, sticky.
- `u_exec_agg_refused`: `Aggregate` with `CN_ERR_NO_FRAME` from one read of the plan, of a park image, of a paged state or of a value under construction at a time, over cached states, states past a slab, states that park by themselves, merged partial states and lists inline and large: the rows of an undisturbed run, or `CN_ERR_MEMORY_LIMIT`.
- `u_exec_tree_refused`: `ConstructTree` with each read of the plan refused in turn gives the text of an undisturbed run or ends with `CN_ERR_MEMORY_LIMIT`.
- `u_exec_spool_refused`: each read of a spool refused in turn, in both modes: the same batches, or `CN_ERR_MEMORY_LIMIT` from a `TMP_FORWARD` spool that gave back the start of the record; a cursor parked on a row comes back on it.
- `u_exec_hg_refused`: a hash group with a read of a partition refused gives every group once, or ends with `CN_ERR_MEMORY_LIMIT`.
- `u_path_refused`: a path search with a predicate on its moves, parked after every turn, with each reload refused in turn, gives the same rows.
- `u_sort_refused`: after `CN_ERR_NO_FRAME` in a spill, every later call of the sorter returns `CN_ERR_MEMORY_LIMIT`; a new sorter sorts.
- `f_sort_fault_sweep`: a fault at each call of the sorter's scenario on os_sim (fail, short, zero, flip, lost, misdirected), then the accounting check.
- `f_sort_temp_full_every_extent`: for each extent limit up to the scenario's extents, `CN_ERR_TEMP_FULL` at the first call that needs one more, the same afterwards, then the accounting check.
- `u_sort_offset_cap` proves that every entry offset fits a 32-bit word. `u_sort_wide_merge` merges 101 runs, parks mid-output and resumes at four slabs.
- `u_sort_excess_merge`: 41 runs at a fan-in of 32 merge the ten the list gives first in one group and move the other 31 as they are, so the large run among them is not written again; the output is in order and complete.
- `f_tmp_batch` fails the second write and read in fragmented batches, retries the read and closes a reader and writer with transfers outstanding.
- `u_tmp_reader_depth`: a reader asking for 2, 4, 8 and `TMP_DEPTH` slabs takes exactly that many and reads a 22-extent forward stream back whole.
- `u_pc_index_past_2_32`: `pc_array` reads and writes at indexes 2^32 + 1 and 2^63 in a sparse array, and `pc_array_size` follows the highest index set; `pc_bitmap` at bit 2^40.
- `u_op_wide_properties` (tests/unit/api_engine): 1 to 1,000 properties of a node and of a relationship, returned, tested in `WHERE` and aggregated, at the smallest limit, 64 MiB and 1 GiB: missing values, one property of two types and a large value included.
- `u_pc_park`: an in-grant array of 1,000 elements parks into pages, and reads the same values and the same `pc_array_size` before and after the move.
- `u_pc_array_runs`: runs of element sizes 1, 8, 24 and 512, paged and in grant, across leaf boundaries, holes, a slab boundary and the grant's end, read what `pc_array_get` reads; a write past the grant moves the array to pages and `pc_array_size` follows; a paged read of two leaves takes exactly 2 × (height + 1) buffer fixes, plus height for the walk to their parent that reads ahead; a read past the tree's capacity reads zero; a run near 2^62 crosses a leaf on a grown tree.
- `u_pc_scan_reads_ahead`: with every page of an eight-leaf array out of the pool, a run of leaf 3 misses on its own pages only, a run of leaf 4 then misses once, and the runs of leaves 5 to 7 find their pages already asked for.
- `u_pc_pq_park`: a priority queue with runs parks and unparks during pushes and pops and pops in order; a parked queue closes without an unpark and frees every run.
- `f_pc_temp_full_every_extent`: for each temp limit up to the scenario's extents, `CN_ERR_TEMP_FULL` at the first call that needs one more, then the accounting check.
- `u_sort_turns`: a full run area spills in several turns, a cancel between two turns stops the spill, and the add after a spill stores.
- `u_sort_long_prefix_keys`: four groups of 8,000 keys, each group a proper prefix of the next, stream through run formation and merges; the output keeps group order, group size, and seq order inside each group, and a shorter key sorts before a longer one that shares its bytes.
- `u_pc_array_grows`: an array opened with `PC_HINT_GROW` holds 200,000 elements in slabs its account's grant grew by, uses no temp page, reads every element and hole back, and its close leaves the grant as it found it; `PathSearch` opens its containers this way, so a search stays in memory while the grant can grow and moves a container to pages at the first slab it cannot.
- `u_pc_grant_cycles`: 1,000 opens and closes of an in-grant array that needs more slabs than the account has free leave the account's grant unchanged after the first cycle.
- `u_pc_stale_leaf`: an inner entry points at another container's leaf and is refused with `CN_ERR_CORRUPT_TEMP`.
- `u_sort_pc_concurrent`: four tasks at once on one temp space sort, fill arrays and fill queues, and the space balances.
- `u_sort_park_resume`: park and unpark at random points of feed, finish and output. A parked output closes without an unpark.
- `u_sort_park_combine`: a combining sorter that is parked and unparked after every add, spill turn, finish turn and output record gives the combined order.
- `s_sort_long_tie_reads`: on os_sim, 16,000 long keys tied on prefix and length, fed in groups and interleaved, sort with fewer extent reads than 2 and 1 per record. Re-reading both keys on every tie reads 3 to 20 times more.
- `u_sort_park_drained`: a sorter is parked after its output has ended, every input is read or cut by a limit, the sorter closes with no extent used and unparked in between or not; one with long keys is also parked after every step of its finish, with an area not yet written.
- `u_pc_array_edges`: indexes 0, 2^32 − 1, 2^32 and 2^63 in a sparse array, with element sizes 1 and 512. Holes read as zero, and `get` makes no page.
- `u_pc_bitmap`: bits set on leaf boundaries test as set, and their neighbours as clear.
- `u_pc_stack_queue`: LIFO and FIFO order across extent boundaries, and every element survives `close` accounting.
- `u_pc_pq_order`: pops are returned in memcmp order over several runs.
- `f_pc_fault_sweep`: a fault at each fallible call of push, set and growth on os_sim, followed by the accounting check and a later operation that works. The test also writes and reads back a dense run, and fails on a wrong value that comes without an error.
- `u_op_eager_visibility`: the Create3[3,4], Merge1[14] and List12[1,2] shapes at every `N`.
- `u_op_apply_empty_agg`: `MATCH (n) CALL { WITH n MATCH (n)-->(m) RETURN count(m) AS c } RETURN n, c` returns 0 for nodes without relationships, `collect` gives `[]`, and `OPTIONAL CALL` does the same, at chunk sizes 1 and full.
- `u_path_end_test`: a test of the end over a chain of 299 hops reads the relationships of each node once, whether the nearest end passes or the farthest.
- `u_path_trail_shortest_bfs`: `shortestPath` with `*2..6` in `TRAIL` mode at degree 50 finishes in breadth-first work; a pair whose only shortest walks repeat a relationship falls back to enumeration and equals the enumeration oracle.
- `u_op_flat_state` checks the assertion predicate that the driver applies before each operator push, with every group marked unflat in turn.
- `u_op_aggregate_grant_independent`: `sum` over `MAX, 1, −1` and `min` over `1, 1.0` in one group give the same answer at 6 slabs and at 4 GiB, and a host aggregate with a 4,096-byte state merges across runs.
- `u_exec_agg_fixed_equal`: count(*), count(x), sum, avg, min and max over a `FIXED8` column and over the same values as cells give the same text: all null, one value, 2,000 rows in several batches, a sum past INT64_MAX, both INT64 limits, 0.0 and -0.0 in both orders, a NaN, a selection vector.
- `u_exec_agg_fixed_resume`: an item that returns CN_WAIT in the middle of a batch does not make the batch-stepped count(*) step twice.
- `u_exec_agg_fixed_step`: each `step_fixed` leaves the bytes that `step` leaves over the same rows, also with a selection. A NaN, and a min or max state that holds a string, decline with the state unchanged.
- `u_exec_project_columns_equal`, `u_exec_project_columns_layout`, `u_exec_project_columns_refused`: a `Project` of plain columns and fixed-width expressions written by columns gives the rows that the row interpreter gives. Its output keeps a `FIXED8` vector where the input has one, across batches whose layouts differ. An expression that the batch evaluator declines takes the row path.
- `u_exec_topk_vectors_equal`: `TopK` over integer key vectors gives the same rows in the same order as over the same keys as cells. The cases are limits 1, 10 and the heap's capacity, one to three keys, ascending and descending, ties, both INT64 limits, nulls in a third of the rows, sorted input, a selection vector, a later batch whose key is a cell column, and a limit above the heap.
- `u_exec_hagg_vectors_equal`: `HashAggregate` over `FIXED8` columns gives, group for group, what it gives over cells and what the sort-based plan gives. The cases are integer, float and boolean keys, a key that is an expression beside a plain one, three keys with shared prefixes, count, sum and avg with nulls, an item with a filter, a sum past INT64_MAX, an argument that changes column kind between batches, a selection vector, and the minimum grant with spill.
- `u_exec_update_quads`: quad updates that swap terms in the default graph and in named graphs.
- `u_exec_scan_columns`: a label scan of 3,100 nodes with an integer, a float and a string property gives, by columns, the rows, order and status of the row path, over several batches whose ends do not fall on block ends.
- `u_exec_scan_columns_mixed`: a property that is an integer on every node but one, where it is a string, comes as `FIXED8` before that node's batch and as cells from it on, with the row path's rows. The string is put at each of 21 places around the end of the first batch, including the first row of the second. A column read before it still gives every value, because its cursor goes back.
- `u_exec_scan_columns_kinds`: the batches hold the node column, the integer property as `FIXED8` integers, the float one as `FIXED8` floats and the string one as cells, with nulls where a node has no value.
- `u_exec_scan_columns_pred`: a comparison that the batch evaluator decides, a string comparison that the row interpreter decides over the batch, and an addition that overflows on one row (with the row path's error status) give the row path's rows. So does a Scan with a predicate that ends its stage.
- `u_exec_scan_columns_resume`: a scan with a predicate over 3,100 nodes, handed on batch by batch, gives every row once.
- `u_exec_vprog_equal`: 113 expressions over integer, float, boolean and node columns with nulls and edge values (INT64 limits, 2^53 and its neighbours, NaN, infinities, -0.0), on all rows, on every third row and on the last row. Where the batch call answers, no row raises an error in the interpreter and every row's result is equal. Where it declines, a row raises an error or the case is one of the listed declines. Other shapes give no program, a cell layout declines, and on data without edge values every expression without a division is answered.
- `u_exec_vprog_chunks`: row counts 0, 1, 63, 64, 65, 127, 128, 1,000 and 1,024 with every row, no row and the last row selected agree with the interpreter.
- `u_exec_lang_triangles_named`: a typed triangle written by name finds the six rows of the two directed triangles in K and none from the other edges.
- `u_exec_lang_graphql_schema`: the schema text is accepted and the statement returns no rows.
- `u_exec_lang_graphql_select`: field selection with `orderBy`, lookup by `id`, the `contains`, `startsWith` and `gt` filters, and an `ID` written as a string.
- `u_exec_lang_graphql_nested`: nested relationship fields, `knows` and `likes`, return the related nodes.
- `u_exec_lang_graphql_filters`: `every` over no related node, over a null property and with an empty filter; `or` and `not` with an empty filter.
- `u_exec_lang_graphql_type_conditions`: a selection under a type condition gives the fields of the nodes of that type only, and is merged with the others of its response key.
- `u_exec_lang_graphql_pagination`: `first` limits the rows and `first: 0` returns no rows.
- `u_exec_lang_graphql_variables`: `Int!` and `String!` variables fill a filter.
- `u_exec_lang_graphql_directives`: `@skip` with a literal and with a variable drops a field.
- `u_exec_lang_graphql_fragments`: aliases and named fragments select fields.
- `u_exec_lang_graphql_introspection`: `__type`, `__schema` and `__typename` return the type, the query root and the type name.
- `u_exec_lang_graphql_mutation`: a `createP` mutation creates a node and returns its name.
- `u_exec_lang_gremlin_source`: `V` and `E` with ids, labels and `id()` read the nodes and relationships, and a missing id gives no row.
- `u_exec_lang_gremlin_steps`: the navigation steps `out`, `in`, `both`, `outE`, `inV`, `toV` and `bothV` give the expected nodes and relationships.
- `u_exec_lang_gremlin_has`: `has` and `hasNot` with values, with the predicates `gt`, `within`, `between`, `neq` and `without`, with `TextP` and with label tests select the expected elements.
- `u_exec_lang_gremlin_values`: `values`, `valueMap`, `properties` and `elementMap` return the property values and maps.
- `u_exec_lang_gremlin_aggregate`: `count`, `sum`, `mean`, `min`, `max`, `fold` and `dedup` give the expected numbers and lists. `count` of an absent label is zero.
- `u_exec_lang_gremlin_order`: `order` with `by`, `Order.desc`, `limit`, `range`, `skip` and `tail` gives the expected order.
- `u_exec_lang_gremlin_filter`: `filter`, `not`, `where`, `and`, `or`, `is`, and `hasValue` return the expected rows.
- `u_exec_lang_gremlin_select`: `as`, `select`, `by`, `path` and `simplePath` give the labelled bindings and the paths.
- `u_exec_lang_gremlin_loops`: `repeat`, `times`, `emit`, `until` and `loops` give the expected nodes at each loop count.
- `u_exec_lang_gremlin_bulk`: a `repeat` whose rows end in `count`, `sum`, `min`, `max`, `dedup`, `groupCount` or a counting `group` runs each round once per distinct traverser, with a bulk. It gives the same values as the unmerged rows, and fails when a bulk passes int64.
- `u_exec_lang_gremlin_branch`: `flatMap` and `union` give the rows of each branch, with duplicates kept.
- `u_exec_lang_gremlin_group`: `project`, `group` and `groupCount` build maps and rows keyed by name or label.
- `u_exec_agg_group_map`: Gremlin `group` over 6,000 pairs of 2,000 keys, under a small grant, gives one map with every key once and the last value given for it; the pairs are sorted 16 at a time and their maps joined level by level, so the number of pairs has no bound.
- `u_exec_lang_gremlin_math`: the string steps, `math` with its arithmetic, and one expression of 1,321 bytes give the expected values.
- `u_exec_lang_gremlin_write`: `addV`, `property`, `drop`, `mergeV` with `onMatch`, and `addE` write nodes, properties and relationships that later statements of the list read back.
- `u_exec_lang_gremlin_params`: the parameters in order of first appearance are `'P'`, `'K'`, null and 5. `hasLabel` and `out` with them give the expected nodes, and `hasLabel` with all four fails with `CN_ERR_TYPE`.
- `u_exec_lang_gremlin_types`: `P.typeOf` and `typeOf` test values, vertices, edges and lists. `asNumber` casts, and 32768 to `SHORT` and 300 to `BYTE` fail with `CN_ERR_ARGUMENT`. `asDate` takes strings and epoch milliseconds, and a float or null fails with `CN_ERR_ARGUMENT`. `sample`, `fold`, `format` and `dateAdd` give the expected rows. `call()` with no name fails with `CN_ERR_UNSUPPORTED`.
- `u_exec_lang_gremlin_together`: `union`, `choose` and `branch` children run over all traversers at once and give the expected rows. `local()` inside `union` counts per vertex, and an `as()` label before a `union` still selects its vertex.
- `u_exec_lang_sparql_bgp`: basic graph patterns over the default graph, with a constant or a repeated variable.
- `u_exec_lang_sparql_filter`: `FILTER`, with comparisons, string functions, `EXISTS`, `IN`, whose error item is an error unless another item is equal.
- `u_exec_lang_sparql_optional`: `OPTIONAL` with and without a filter inside, its unbound values, and the joins that fail inside it.
- `u_exec_lang_sparql_bind`: `BIND` of an expression over a variable, of a constant, and of a variable that a `FILTER` then reads.
- `u_exec_lang_sparql_construct`: `CONSTRUCT` over the knows edges, and `DESCRIBE` of one node in the default graph.
- `u_exec_lang_sparql_values`: `VALUES` as one or several variables, with `UNDEF`, and joined with patterns.
- `u_exec_lang_sparql_order`: `ORDER BY`, `LIMIT`, and `OFFSET` over bound values.
- `u_exec_lang_sparql_distinct`: `DISTINCT` with and without repeated solutions, and with an `ORDER BY` that reads a variable or an aggregate that is not selected: a row is where its first solution is.
- `u_exec_lang_sparql_aggregate`: aggregates with and without grouping, with `HAVING`, and over no rows; an average of 2 and 4 renders as 3; `COUNT(DISTINCT *)`; literals of any lexical form read by their value, `xsd:float` kept.
- `u_exec_lang_sparql_subquery`: subqueries with their own `LIMIT`, inside a pattern, projecting an aggregate, and `EXISTS` in the projection.
- `u_exec_lang_sparql_path`: property paths: sequence, alternative, closures, inverse, negated set, and a path into a bound end.
- `u_exec_lang_sparql_union`: `UNION` of two patterns, with duplicates kept.
- `u_exec_lang_sparql_minus`: `MINUS` removes the left rows that have no compatible right row over their shared bound variables.
- `u_exec_lang_sparql_graph`: `GRAPH` with a constant and with a variable name, `FROM`, and `ASK` with and without a solution; `FROM NAMED` alone gives an empty default graph and `FROM` alone no named graph, for triples, graph names and paths, and a graph named twice is read once.
- `u_exec_lang_sparql_functions`: built-in string, numeric and term functions, and the type of a literal, over constants and bound values; an integer or a double token keeps its lexical form; two integers are divided as decimals; hour 24 of `xsd:dateTime`; only a relative IRI is resolved.
- `u_exec_lang_sparql_errors`: statements that fail to compile, with the status they end with.
- `u_exec_lang_sparql_update`: updates in order, each followed by the `SELECT` that reads it.
- `u_exec_lang_sparql_graph_each`: over two named graphs, `GRAPH ?g` gives a subquery with a count, an order and a limit once per graph, and `OPTIONAL`, `UNION`, `MINUS` and `EXISTS` over a part that reads no triple once per graph; `MINUS` does not take the graph for a shared variable.
- `u_exec_lang_sparql_graphs`: `CREATE`, `CLEAR` and `DROP` of graphs, with and without `SILENT`; an implicit graph stops existing when its last quad goes.
- `u_exec_lang_sparql_bnode`: a blank node label in a `CONSTRUCT` template makes one node per solution, each with its own blank subject.
- `u_exec_lang_sparql_bnode_insert`: a blank node label in an `INSERT` template makes one node per solution.
- `u_exec_lang_sparql_all_graphs`: `CLEAR` and `DROP` over every named graph.
- `u_api_e2e_sparse_sum_spill`: a grouped count and sum of 20,000 rows in 100 groups spills at the smallest limit and gives the exact sums.
- `u_exec_agg_reduce_dense`: the batched float sum against the row steps, state byte for state byte, over wide exponents, subnormals and a batch it refuses for an infinity.
- `u_exec_hg_cancel`: a hash group of 60,000 keys that is cancelled ends with `CN_ERR_CANCELLED`, single and multi-valued.
- `u_exec_scan_sparse_cuts`: a label scan that keeps one node in three is cut and resumed on the next node, with no row lost or given twice.
- `u_op_hagg_temp_volume`: a grouping of 2,000,000 rows into 1,000,000 groups at the smallest limit stays within its bound of temp bytes.
- `u_op_in_long_list`: `IN` with 100,000 literals gives the same count with an index and without.
- `u_op_batch_set`: a `SET` over many rows reads each row's own value, and a node that comes twice reads what the row before it wrote.
- `u_op_optional_columns`: a filter on an `OPTIONAL MATCH` reads its columns from the scan, and gives the rows of the plain plan with null, empty and false values.
- `u_op_date_bounds`: date and string bounds move into the scan with no `Filter` left; an invalid date over no rows is no error.
- `u_api_parallel_scan`: counts, sums, groupings, distincts, limits and joins give the same rows over the parallel scan as with one worker.
- `u_sort_short_run`: a run of 513 records with a key of one byte and 40,000 bytes of payload crosses its inline directory and reads back in order.
- `u_tmp_shrink_idle`: the temp file is empty again after each dropped stream, also one with more extents than the free list holds in memory.
- `x_op_any_n_any_ram`: the generated statements of `x_opt_rewrites_off_equal`, on a database opened again with 1 or 4 workers and mostly at the smallest limit, give the bag of rows they gave with 2 workers and 256 MiB.

## Lessons applied

2, 3, 4 (progress when one key dominates), 14, 18 (no fixed depth), 19, 21, 25, 27, 31, 33, 34.

## Adjacency reuse

A directed read visits its own relationship order. The executor checks key lengths, block dimensions and the range of ids before using them. Page validation protects the encoding. The full integrity check (`cn_check` with `CN_CHECK_FULL`) compares both orders, including relationship identity. A validly encoded mismatch can change a query result.

For random access, the statement shares source spans by graph, side and type list. Once the observed range cost reaches `adj_after`, the first request for a source reads its range and appends `(type, far, rel_id)` in order. Even an empty range is recorded. Lists longer than four types and type expressions share all types for that source. The directory and its entries use spillable arrays. A bound target with a short type list uses one binary search per type. Without a free set slot, the operator keeps its range cursors.

Between input rows, a multiway intersection can borrow a completed resident set. For a range whose entries have spilled, it uses the ordered store cursor to avoid random reads of the temporary edge lists. Other ranges keep their resident sets.

For a two-hop count, the scan marks eligible starts. One pass over the directed order accumulates the qualifying incoming and outgoing degrees by midpoint. Each edge completes paths with previously read edges. A loop cannot pair with itself. When all three nodes require the same single label, both endpoints must be in the start bitmap.

An open database can retain one degree column for a read-only transaction and plan. Its key includes the snapshot, fold generation, graph, direction, relationship type, far label, property test and count shape. The two-hop key includes the start label. A single-hop cell holds one plus the qualifying degree, with zero for an unseen source. Two-hop cells hold both degrees. Their dot product minus the qualifying loop count gives the number of paths. The exclusive borrower releases the slot on close. Contention bypasses the slot, and a different key replaces its content. The resident copy uses a separate memory account bounded by one sixteenth of the arena. Statement admission evicts an idle copy under pressure. A reopened database starts with an empty slot.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X14 minimums, batch rows, fan-in, temp compression | Smallest minimums at which every `u_exec_stage_min`, `x_op_any_n_any_ram` case passes; LZ4 for temp streams only if total time drops 20% or temp bytes drop 20% at equal time | The minimums of the operator table; 1,024 rows; a fan-in of 3 in `Sort` at its minimum; no compression |
| X16 hash join and hash aggregation | Choose a hash operator over the sort-based one only where it is at least 20% faster on the join workload or uses 20% less temp, with identical results | Hash where the order of the result is free, else sort-based (D-SORTONLY) |
| X15 traversal: visited-set layout, multi-source bit lanes, merge against gallop intersection in `MultiwayExpand`, factorized rows (unflat column groups), hub ranges split across parallel instances with the whole-morsel identity rule kept | Adopt a variant that is at least 20% faster on the path workload within the grant, with identical results | Sorted runs; `MultiwayExpand` by leapfrog for cycles, binary joins and `ExpandInto` otherwise; flat column groups |
| X10 long keys: recursive prefix splitting in the sorter | Add it if bytes read by `u_sort_long_keys` grow faster than input size times pass count | Reads the rest of each long key from the key stream |
