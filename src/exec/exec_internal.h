/* Exec's private helpers shared by its files. */
#ifndef CN_EXEC_INTERNAL_H
#define CN_EXEC_INTERNAL_H

#include "exec.h"
#include "pc.h"

/* Whether a value of tag keeps its body in u.s (bytes in the batch heap), in u.raw, or in neither. */
enum exec_body : uint8_t { EXEC_BODY_NONE, EXEC_BODY_SCALAR, EXEC_BODY_RAW, EXEC_BODY_BYTES };
enum exec_body exec_tag_body(uint8_t tag);
bool exec_tag_known(uint8_t tag);

/* The temp large value a LOB_REF value names; false for a database value. */
bool exec_lob_is_temp(const struct run_ctx *run, const val_ref *src_value);
/* The temp large values the statement still counts. */
const struct run_ctx *exec_lobs_run(const struct exec_lobs *lobs);
/* Marks a counted overflow body whose own references the table gives back when it drops the body. */
cn_status exec_lob_mark_body(struct exec_lobs *lobs, const lob_loc *loc);
/* The values an expression evaluation makes (fn_out_end) are marked made: their one count is the evaluation's.
 * exec_lobs_mark is a position in the order they were made; exec_lobs_made_drop gives back the count of every value
 * marked made since from, but those the keep values name, which stay listed from from on. An evaluation does it at its
 * end for all but its results, and a loop at each item for all but its accumulator; the caller of an evaluation does
 * it once it stored the results (cell set takes its own count). Marks nest: a drop is made before any older mark's.
 * A value any count of which was given back is no longer marked. lobs may be nullptr. */
void exec_lob_made(struct exec_lobs *lobs, const lob_loc *loc);
uint64_t exec_lobs_mark(const struct exec_lobs *lobs);
void exec_lobs_made_drop(struct exec_lobs *lobs, uint64_t from, const val_ref *keep, uint32_t n_keep);
/* Whether an expression program is running on ctx, not only a function with the scratch of exec_scratch_run. */
bool exec_expr_running(const struct exec_ctx *ctx);
void exec_ov_body_drop(struct exec_lobs *lobs, const struct run_ctx *run, const lob_loc *loc);

/* One value as bytes: its tag, then 8 bytes of a scalar, the 40 raw bytes, or a u16 length and the content. Read
 * borrows from cursor; false for a tag or length the writer never writes. */
bool exec_value_write(base_wcursor *cursor, const val_ref *value);
bool exec_value_read(base_cursor *cursor, val_ref *out);

/* Wide batches: the logical columns held as physical ones; the rest live in the overflow column, the last physical
 * one. Physical get and set see the overflow column as one cell (its body, inline or a temp large value), for code
 * that moves whole rows; refs adds or gives back the references one physical cell holds. */
uint32_t exec_batch_direct(const struct exec_batch *batch);
/* In the open row, columns first to end that keep a bound bitmap read as unbound: the padded side of a LEFT row under
 * PLAN_MISSING_UNBOUND. Overflow columns are left null. */
void exec_batch_pad_unbound(struct exec_batch *batch, uint32_t first, uint32_t end);
uint32_t exec_batch_phys(const struct exec_batch *batch);
void exec_cell_phys_get(const struct exec_batch *batch, uint32_t col, uint32_t row, val_ref *out);
cn_status exec_cell_phys_set(struct exec_ctx *ctx, struct exec_batch *batch, uint32_t col, const val_ref *value);
cn_status exec_cell_refs(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t col, uint32_t row, bool add);
/* A predicate that is one comparison, or an AND of comparisons, between integer columns, the ids of node columns
 * (id(n)) and integer constants, in Cypher's mode: tested from the batch's vectors with no value in between. */
enum : uint32_t { EXEC_VEC_TERMS = 4 };
struct exec_vec_side {
    int64_t value; /* a constant's */
    uint32_t col;
    uint8_t kind;
    uint8_t pad[3];
};
struct exec_vec {
    uint32_t n; /* terms; 0 for a program of another shape */
    uint8_t op[EXEC_VEC_TERMS];
    struct exec_vec_side side[EXEC_VEC_TERMS][2];
};
cn_status exec_expr_vec(struct exec_expr *compiled, struct exec_vec *vec);
/* Whether batch holds every column the test reads as the vector it expects. Then exec_vec_test is true for exactly the
 * rows exec_expr_test gives 1 for, and the program raises no error on any row. */
bool exec_vec_fits(const struct exec_vec *vec, const struct exec_batch *batch);
bool exec_vec_test(const struct exec_vec *vec, struct exec_batch *batch, uint32_t row);
/* The same test over a pair that is not a row yet. A side whose column is below n_left reads the left batch's row,
 * and exec_vec_row lays those out once per left row (never: one of them is null, so no pair passes); the others read
 * values and valid, by side (term * 2 + side), which exec_vec_right took from the right row once (false when a cell
 * there is not what its side reads, and the pair is then tested as a row). left_fits: whether the left batch holds the
 * left sides as the vectors expected. */
struct exec_vec_row {
    uint32_t n;
    uint8_t op[EXEC_VEC_TERMS];
    uint8_t right[EXEC_VEC_TERMS][2];
    bool never;
    int64_t value[EXEC_VEC_TERMS][2];
};
bool exec_vec_left_fits(const struct exec_vec *vec, const struct exec_batch *left, uint32_t n_left);
bool exec_vec_right(const struct exec_vec *vec, uint32_t n_left, const struct exec_batch *right, uint32_t row,
                    int64_t *values, uint64_t *valid);
void exec_vec_row(const struct exec_vec *vec, struct exec_batch *left, uint32_t row, uint32_t n_left,
                  struct exec_vec_row *out);
static inline bool exec_vec_row_test(const struct exec_vec_row *test, const int64_t *values, uint64_t valid)
{
    for (uint32_t i = 0; i < test->n; i++) {
        const uint64_t need = (uint64_t)test->right[i][0] << (2 * i) | (uint64_t)test->right[i][1] << (2 * i + 1);
        const int64_t lhs = test->right[i][0] ? values[2 * i] : test->value[i][0];
        const int64_t rhs = test->right[i][1] ? values[2 * i + 1] : test->value[i][1];
        const uint8_t oper = test->op[i];
        if ((valid & need) != need) return false;
        if (!(oper == PLAN_CMP_EQ   ? lhs == rhs
              : oper == PLAN_CMP_NE ? lhs != rhs
              : oper == PLAN_CMP_LT ? lhs < rhs
              : oper == PLAN_CMP_LE ? lhs <= rhs
              : oper == PLAN_CMP_GT ? lhs > rhs
                                    : lhs >= rhs))
            return false;
    }
    return true;
}
/* A program as postfix steps over a batch's column vectors; n is 0 for a program the batch evaluator does not run. */
enum : uint32_t { EXEC_VPROG_STEPS = 16, EXEC_VPROG_DEPTH = 5, EXEC_VPROG_CHUNK = 64 };
struct exec_vstep {
    uint8_t kind;
    uint8_t op;
    uint8_t tag;
    uint8_t argc;
    uint32_t col;
    uint64_t bits;
};
struct exec_vprog {
    uint32_t n;
    uint8_t int_overflow, div_zero;
    uint8_t pad[2];
    struct exec_vstep step[EXEC_VPROG_STEPS];
};
cn_status exec_vprog_open(struct exec_expr *compiled, struct exec_vprog *out);
/* The rows (nullptr: 0 to n - 1) whose predicate holds, in order; false when the row interpreter must run them. */
bool exec_vprog_select(const struct exec_vprog *prog, struct exec_batch *batch, const uint16_t *rows, uint32_t n,
                       uint16_t *out, uint32_t *n_out);
/* The rows' values (nullptr: 0 to n - 1), with valid bit i set for a non-null one. */
bool exec_vprog_values(const struct exec_vprog *prog, struct exec_batch *batch, const uint16_t *rows, uint32_t n,
                       uint64_t *values, uint64_t *valid, uint8_t *tag);
/* The tag exec_vprog_values would give for this batch (FMT_TAG_INTEGER, FMT_TAG_FLOAT or FMT_TAG_TRUE), 0 when the
 * batch's columns do not resolve to a number or a boolean. */
uint8_t exec_vprog_tag(const struct exec_vprog *prog, const struct exec_batch *batch);
/* A direct column's flags (exec_col_def.flags). */
uint8_t exec_col_flags_of(const struct exec_batch *batch, uint32_t col);
/* The input column the program reads when it is exactly one column reference (*col), else UINT32_MAX. */
cn_status exec_expr_column(struct exec_expr *compiled, uint32_t *col);
/* A row's overflow columns in order, null ones left out; out borrows the batch or buf until the next call. */
struct exec_ov_iter {
    struct exec_ctx *ctx;
    bool done;
    alignas(16) uint8_t state[160];
    uint8_t buf[FMT_INLINE_VALUE_MAX];
};
cn_status exec_ov_open(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t row, struct exec_ov_iter *iter);
/* Delete: a batch of (graph, node) integers, nodes deleted without DETACH, appended to the statement's deleted-node
 * list as one sealed segment. */
cn_status exec_deleted_add(const exec_op *oper, const struct exec_batch *ids);
/* The same over a body taken out of its batch, such as one a sorter kept. */
cn_status exec_ov_open_body(struct exec_ctx *ctx, const val_ref *body, uint32_t n_cols, struct exec_ov_iter *iter);
/* Adds or gives back the references a body holds on temp large values, as its row does. */
cn_status exec_body_refs(struct exec_ctx *ctx, const val_ref *body, uint32_t n_cols, bool add);
cn_status exec_ov_next(struct exec_ov_iter *iter, uint32_t *col, val_ref *out); /* CN_EOF after the last */
/* exec_cell_read for several columns of one row: a column at or after the last one read costs only the overflow
 * entries between the two, so a wide row read in column order is one pass over its body. open is false before a row's
 * first read; out borrows the batch or the reader until the next read. */
struct exec_row_reader {
    struct exec_ov_iter iter;
    val_ref value; /* the entry read ahead, of column at; at is UINT32_MAX after the last entry */
    uint32_t at, last;
    bool open, ahead;
};
cn_status exec_row_read(struct exec_ctx *ctx, struct exec_row_reader *reader, const struct exec_batch *batch,
                        uint32_t row, uint32_t col, val_ref *out);

/* Writes a value's bytes to a new temp large value and returns its LOB_REF, counted once in lobs. */
cn_status exec_lob_spill(struct exec_ctx *ctx, const val_ref *src_value, val_ref *out);
/* Bytes only exec reads back, through lob_read (overflow bodies): no length head. */
cn_status exec_lob_spill_raw(struct exec_ctx *ctx, cn_slice bytes, val_ref *out);

/* The fixed bytes one row takes in a batch of these columns: cells, selection entry and bitmap bits rounded up. */
uint32_t exec_row_fixed_bytes(const struct exec_batch *batch);

/* A row as bytes, for sorter payloads: per cell a tag then its body; LOB_REF cells keep their lob_loc. */
enum : uint32_t { EXEC_ROW_ENC_MAX = EXEC_ROW_BYTES_MAX + 3 * EXEC_COLS_MAX };
/* Physical cells: the overflow column of a wide batch travels as one cell. */
cn_status exec_row_encode(const struct exec_batch *batch, uint32_t row, uint8_t *out, uint32_t cap, uint32_t *len);
/* Appends the encoded row to b: CN_PENDING when it does not fit, CN_ERR_CORRUPT_TEMP for bytes encode never writes. */
cn_status exec_row_decode_append(struct exec_ctx *ctx, struct exec_batch *batch, cn_slice row);

/* Whether the open row already failed to fit: row_end will return CN_PENDING, so its cells cannot be read. */
bool exec_batch_row_overflow(struct exec_batch *batch);
/* Whether a cell holds a large value; and one more reference on each temp large value, for rows read from a
 * rewindable spool, which keeps its own until it is closed. */
bool exec_batch_has_lobs(const struct exec_batch *batch);
cn_status exec_batch_ref(struct exec_ctx *ctx, const struct exec_batch *batch);
/* The Argument source of the operator's sub-plan frame, nullptr in the root frame. */
struct exec_spool *exec_op_arg(const exec_op *oper);

/* A row cursor over a rewindable spool, batch by batch, whose rows the spool keeps referenced. A stale cursor (its
 * batch went with a park) reads its spool again up to ord. get: CN_EOF after the last row. */
struct exec_cursor {
    struct exec_spool *spool;
    struct exec_batch *batch;
    uint64_t ord; /* the current row's position in its spool */
    uint32_t idx;
    uint8_t loaded;
    uint8_t stale;
};
cn_status exec_cursor_get(struct exec_cursor *cur, uint32_t *row);
void exec_cursor_next(struct exec_cursor *cur);
cn_status exec_cursor_rewind(struct exec_cursor *cur);

/* Whether any row of at most EXEC_ROW_BYTES_MAX fits what is left of b. */
bool exec_batch_room(const struct exec_batch *batch);

/* Copies of arena objects, pinned only for the copy. */
cn_status exec_node_get(struct exec_ctx *ctx, plan_ref node, struct plan_node *out);
cn_status exec_object_get(struct exec_ctx *ctx, plan_ref ref, void *out, uint32_t bytes);
/* The batch columns of a node's output columns: n is the column count; defs holds the physical ones (at most
 * EXEC_COLS_MAX - 1 for a wide schema, whose overflow column exec_batch_init adds). */
cn_status exec_out_defs(struct exec_ctx *ctx, plan_ref node, struct exec_col_def *defs, uint32_t *n);

/* Expression lists: each expression compiled into its own arena object, evaluated by index. */
cn_status exec_exprs_open(struct exec_ctx *ctx, plan_ref exprs, plan_ref *compiled, uint32_t *n);
cn_status exec_exprs_eval(struct exec_ctx *ctx, plan_ref compiled, uint32_t idx, const struct exec_batch *dest,
                          uint32_t row, val_ref *out);

struct exec_update {
    struct exec_expr program;
    val_ref rhs;
    uint8_t op;
    bool enabled;
};
cn_status exec_row_local(struct exec_ctx *ctx, plan_ref compiled, bool *ok);
cn_status exec_update_open(struct exec_ctx *ctx, plan_ref compiled, uint32_t col, uint64_t prop, struct exec_update *out);
cn_status exec_update_apply(void *arg, struct store_update *rows, uint32_t n);

/* The statement's compile cache: what an operator compiled from the arena object at ref, so reopening a sub-plan per
 * row compiles nothing again. get gives {0, 0} for a ref never put. */
cn_status exec_compiled_get(struct exec_ctx *ctx, plan_ref ref, uint64_t out[2]);
cn_status exec_compiled_put(struct exec_ctx *ctx, plan_ref ref, uint64_t first, uint64_t second);
/* A record of n bytes (at most PLAN_OBJECT_MAX) kept for ref: save writes it, in place when one is kept; load gives
 * found false when none is. */
cn_status exec_compiled_save(struct exec_ctx *ctx, plan_ref ref, const void *bytes, uint32_t n);
cn_status exec_compiled_load(struct exec_ctx *ctx, plan_ref ref, void *out, uint32_t n, bool *found);

/* Operator helpers shared by exec_ops.c and exec_write.c. */
uint32_t exec_live_count(const struct exec_batch *batch); /* the selection vector's rows when it has one */
uint32_t exec_live_row(struct exec_batch *batch, uint32_t idx);
/* Copies one cell into the open row when both columns are the same fixed kind (integers, floats or booleans of one
 * tag, or relationships) with or without a bound bitmap alike: the bytes and the null bits, with no value in between.
 * false: nothing was copied and the caller sets the cell from its value. */
bool exec_cell_copy_fixed(const struct exec_batch *batch, uint32_t col, uint32_t row, struct exec_batch *out,
                          uint32_t out_col);
/* Whether rows of batch go to out by exec_rows_repeat: neither is wide, out's first columns are batch's with the same
 * fixed kind and flags, and no column of either is a cell column. */
bool exec_batch_fixed_prefix(const struct exec_batch *batch, const struct exec_batch *out);
/* Appends n copies of batch's row to out, which has room for them; out's columns past batch's are null. Returns the
 * first new row: the caller stores the other columns' values there and marks them with exec_rows_valid. */
uint32_t exec_rows_repeat(const struct exec_batch *batch, uint32_t row, struct exec_batch *out, uint32_t n);
void exec_rows_valid(struct exec_batch *out, uint32_t col, uint32_t first, uint32_t n);
/* Whether left can stand for right, the batch an operator's plan lays out: neither is wide and each column has the
 * same kind and flags, or is a cell column in right that left holds as a fixed-width vector for this batch. */
bool exec_batch_same_layout(const struct exec_batch *left, const struct exec_batch *right);
/* A row-dropping operator hands its input batch on as its output, the rows it keeps as the batch's selection vector,
 * in place of copying them. exec_pass_ok: whether it may for this input (it is not the last operator of its stage, its
 * output batch is empty and has the input's layout); then it writes the selection and calls exec_pass before it
 * returns CN_OK. */
bool exec_pass_ok(exec_op *oper, const struct exec_batch *input);
void exec_pass(exec_op *oper);
/* Whether the operator is the last of its stage: the driver then reads every row of its output batch, so the batch
 * must carry no selection vector. */
bool exec_op_ends_stage(exec_op *oper);
exec_op *exec_consumer(exec_op *oper);
bool exec_single_stage(exec_op *oper);

/* Stable ordering of short keys. The second word may instead be the payload. */
struct exec_pair { uint64_t first, second; };
enum : uint32_t { EXEC_PAIRS = MEM_SLAB_BYTES / sizeof(struct exec_pair), EXEC_PAIR_PAGES = 2048 };
struct exec_radix {
    struct exec_pair *page[2][EXEC_PAIR_PAGES];
    uint32_t hist[8][256];
    uint32_t pages, rows, pos, side;
    uint32_t first_col;
    uint64_t mask[2];
    bool secondary;
};
static inline struct exec_pair *exec_pair_at(struct exec_radix *run, uint32_t row)
{
    return &run->page[run->side][row / EXEC_PAIRS][row % EXEC_PAIRS];
}
cn_status exec_radix_room(exec_op *oper, struct exec_radix **run, uint32_t n, bool *fits);
cn_status exec_radix_sort(exec_op *oper, struct exec_radix *run);
void exec_radix_close(exec_op *oper, struct exec_radix **run);

/* A dense scan can deliver a borrowed span directly to a blocking consumer in the same stage. */
struct exec_span {
    const struct fmt_numbers *numbers;
    const struct fmt_value_ref *values; /* the first value; all of them only when numbers has no tag */
    uint32_t at;
};
static inline struct fmt_value_ref exec_span_value(const struct exec_span *span, uint32_t i)
{
    return span->numbers->tag ? fmt_value_at(span->numbers, span->at + i) : span->values[i];
}
struct exec_group_slot {
    uint64_t key;
    struct exec_hg_rec *rec;
};
enum : uint32_t { EXEC_GROUP_SLOTS = 2048 };
cn_status exec_project_columns(exec_op *oper, uint32_t *cols, uint32_t *n);
struct exec_threshold {
    cn_slice text;
    int64_t integer;
    uint32_t col;
    bool descending;
};
cn_status exec_top_threshold(exec_op *oper, struct exec_threshold *limit);
bool exec_span_numbers(const struct exec_span *span, uint32_t n, uint64_t *out);
cn_status exec_group_span(exec_op *oper, const struct exec_span *cols, uint32_t n_cols, uint32_t n,
                          struct exec_group_slot **cache, bool *taken);
/* Whether oper is an Aggregate of nothing but count(*), whose input rows exec_count_add may give it by number. */
bool exec_counts_rows(exec_op *oper);
void exec_count_add(exec_op *oper, uint64_t rows);
enum exec_reduction { REDUCE_NONE, REDUCE_COUNT, REDUCE_SUM, REDUCE_AVG, REDUCE_MIN, REDUCE_MAX };
/* Whether several instances may share the operator's input. Counts kept for the next statement are filled by one
 * operator over the whole scan, so they are given up when that many rows would not fit. */
bool exec_expand_split(exec_op *oper, uint64_t rows);
exec_op *exec_stmt_source(struct exec_stmt *stmt);
uint64_t exec_scan_size(exec_op *oper);
cn_status exec_scan_cuts(exec_op *oper, uint32_t n, uint64_t *cuts);
void exec_scan_range(exec_op *oper, uint64_t low, uint64_t high);
bool exec_partial_ok(exec_op *oper);
cn_status exec_partial_merge(exec_op *dest, exec_op *src);

enum exec_reduction exec_reduction_of(const struct exec_agg_vtab *vt);
bool exec_sum_ints(uint8_t *state, __int128 total, uint32_t count);
bool exec_reduce_dense(uint8_t **states, const uint64_t *values, uint32_t n, uint8_t tag);
cn_status exec_node_write_only(exec_op *oper, bool *eligible);
/* The definitions of a batch's columns as laid out, for a batch that is not wide: an operator that gives a column
 * another kind for one batch changes its entry and lays the empty batch out again with exec_batch_init. */
void exec_batch_defs(const struct exec_batch *batch, struct exec_col_def *defs);
/* Copies row of in to out's columns from first. */
cn_status exec_copy_cells(struct exec_ctx *ctx, const struct exec_batch *batch, uint32_t row, struct exec_batch *out,
                          uint32_t first);
/* CN_OK, or out emitted and CN_PENDING so the caller makes the row again. */
cn_status exec_row_begin_or_emit(exec_op *oper, struct exec_batch *out);
cn_status exec_row_end_or_emit(exec_op *oper, struct exec_batch *out);
cn_status exec_row_fail(exec_op *oper, struct exec_batch *out, cn_status status);
cn_status exec_no_park(exec_op *oper);
cn_status exec_no_shrink(exec_op *oper, uint32_t want_slabs, uint32_t *freed);
void exec_no_close(exec_op *oper);

/* Element values: a node's body is graph then id, a relationship's graph, src, type, dst, rel_id, each u64 LE. */
static inline uint64_t exec_u64_at(const uint8_t *raw, uint32_t idx)
{
    uint64_t value = 0;
    for (uint32_t byte = 0; byte < 8; byte++) value |= (uint64_t)raw[8 * idx + byte] << (8 * byte);
    return value;
}

static inline val_ref exec_element(uint8_t tag, const uint64_t *ids, uint32_t n)
{
    val_ref value = {.tag = tag};
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t byte = 0; byte < 8; byte++) value.u.raw[8 * i + byte] = (uint8_t)(ids[i] >> (8 * byte));
    return value;
}

/* Logical store keys: the keyspace tag (u16 BE), the graph, then u64 BE columns. */
enum : uint32_t { EXEC_KEY_HEAD = 10, EXEC_KEY_COLS_MAX = 5 };
uint32_t exec_key_make(uint8_t *out, uint16_t tag, uint64_t graph, const uint64_t *cols, uint32_t n);
/* The first key past every key that starts with prefix; length 0 (the end) when it is all ones from the graph on. */
uint32_t exec_key_after_prefix(const uint8_t *prefix, uint32_t len, uint8_t *out);
static inline bool exec_id_valid(uint64_t id)
{
    return id && id < FMT_ID_SPACE_MAX;
}
/* All n of them, without a branch per id: a zero sets the high bits on subtraction. */
static inline bool exec_ids_valid(const uint64_t *ids, uint32_t n)
{
    uint64_t bits = 0;
    for (uint32_t i = 0; i < n; i++) bits |= ids[i] | (ids[i] - 1);
    return bits < FMT_ID_SPACE_MAX;
}
cn_status exec_adj_key(cn_slice key);
cn_status exec_adj_block(struct exec_ctx *ctx, struct store_iter *iter, struct fmt_block *block);
/* The mode that tells groups and distinct rows apart under a plan's comparison mode: SPARQL groups by term identity
 * (06-model.md, CMP_SPARQL_TERM), every other language by its one mode. */
static inline uint8_t exec_group_mode(uint8_t mode)
{
    return mode == VAL_CMP_SPARQL_VALUE ? VAL_CMP_SPARQL_TERM : mode;
}
/* Before a value is keyed or compared in mode: a null in a SPARQL row (an aggregate fanout's fixed row, an optional
 * side without a match) is an unbound variable, which val's SPARQL modes order first; they refuse null. */
static inline void exec_mode_value(uint8_t mode, val_ref *value)
{
    if (value->tag == FMT_TAG_NULL && (mode == VAL_CMP_SPARQL_TERM || mode == VAL_CMP_SPARQL_VALUE))
        value->tag = FMT_TAG_UNBOUND;
}
uint64_t exec_key_col(const uint8_t *key, uint32_t col);

struct exec_prop_slot {
    uint64_t graph, node, key;
    uint8_t len;
    uint8_t bytes[39];
};
struct exec_prop_slot *exec_stmt_prop_slot(struct exec_ctx *ctx, uint64_t node, uint64_t key);

/* Random access by source, shared by read-only operators until statement close. */
enum : uint32_t { EXEC_ADJ_TYPES = 4 };
struct exec_adj_entry {
    uint64_t type, far_node, rel_id;
};
struct exec_adj_span {
    uint64_t start, count;
};
struct exec_adj {
    struct pc_array spans;
    struct pc_array entries;
    uint64_t graph;
    uint64_t types[EXEC_ADJ_TYPES];
    uint32_t n_types; /* 0: every type */
    uint8_t side;     /* 0 KS_OUT, 1 KS_IN */
    uint8_t built;
    uint8_t full;     /* every source with a relationship has its span */
    uint64_t seeks;   /* sources read one by one */
    uint8_t borrowed; /* another instance's full set: its arrays are only read */
};
static inline bool exec_adj_entries_resident(struct exec_adj *adj)
{
    return !pc_array_size(&adj->entries) || pc_array_slabs(&adj->entries) != nullptr;
}

/* The full sets that the instances of a statement share. One instance reads a set; the others keep reading sources one
 * by one until it is ready. The arrays stay with the instance that read them, until every instance is done. */
enum : uint8_t { ADJ_FREE, ADJ_TAKEN, ADJ_READING, ADJ_READY };
struct exec_adj_team {
    struct {
        _Atomic uint8_t state; /* the set's key is there from ADJ_READING on, its arrays from ADJ_READY on */
        struct exec_adj set;
    } slots[8];
};
/* Turns adj into the shared full set once it is ready. Positions taken from its spans before no longer hold. */
void exec_adj_borrow(struct exec_ctx *ctx, struct exec_adj *adj);
/* Forgets the borrowed sets of a statement that goes on after its instances end. */
void exec_adj_return(struct exec_ctx *ctx);
/* With build false only look up a set another operator opened. */
cn_status exec_adj_get(struct exec_ctx *ctx, uint64_t graph, uint32_t side, const uint64_t *types, uint32_t n_types,
                       bool build, struct exec_adj **out);
cn_status exec_adj_span_of(struct exec_ctx *ctx, struct exec_adj *adj, uint64_t node, struct store_iter *iter,
                           struct fmt_block *block, struct exec_adj_span *span);
cn_status exec_adj_read(struct exec_adj *adj, uint64_t start, uint32_t n, struct exec_adj_entry *out);
/* The position in span of its first entry at or after (type, far). */
cn_status exec_adj_seek(struct exec_adj *adj, const struct exec_adj_span *span, uint64_t type, uint64_t far_node,
                        uint64_t *pos);
void exec_adj_close(struct exec_ctx *ctx);
/* The slab of the open statement's sets, zeroed while it has none (exec_stmt.c). */
mem_slab *exec_stmt_adj(struct exec_ctx *ctx);

/* Hash grouping that spills (exec_hg.c): one record per key, in slabs of the statement's account. It uses min_slabs
 * without asking, extra_slabs while the account has them, and one more for each slab mem_grant_grow gives; when none
 * comes it writes every record to partition streams by the next bits of the hash and goes on, and after the input it
 * handles the partitions in order, splitting one again when its records do not fit. Records come out in (hash, seq)
 * order, the same sequence of keys at every grant: seq grows with the arrival of a key's first row. */
enum : uint32_t {
    EXEC_HG_MIN_SLABS = 7, /* control, a slot segment, a record slab, two writers, a reader and its record */
    EXEC_HG_REC_BYTES = 32,
    EXEC_HG_RECORD_MAX = 65472, /* head, key, padding and body of one record */
    EXEC_HG_PROBE = 2,          /* flags: a probe record of a multi table, written by exec_hg_defer */
};
enum : uint64_t { EXEC_HG_FIRST = UINT64_MAX };
/* A record's head. The key follows, then the body at the next multiple of 16 from the record's start; records start
 * on 16 bytes, in memory and when read back. */
struct exec_hg_rec {
    uint32_t key_len;
    uint32_t body_len;
    uint64_t hash;
    uint64_t seq;
    uint32_t flags;
    uint32_t omitted;
};
static_assert(sizeof(struct exec_hg_rec) == EXEC_HG_REC_BYTES);
struct exec_hg_spec {
    uint32_t min_slabs;   /* at least EXEC_HG_MIN_SLABS */
    uint32_t extra_slabs; /* an allowance on top: taken while the account gives them, never counted on */
    uint32_t state_bytes; /* aggregate states at the start of the body */
    /* A record read back from a partition meets the record of its key: next folds into acc, whose seq is already the
     * smaller of the two. Their body lengths are equal. */
    cn_status (*merge)(void *ctx, struct exec_hg_rec *acc, const struct exec_hg_rec *next);
    cn_status (*equal)(void *ctx, struct exec_hg_rec *rec, cn_slice values, bool *same);
    void *ctx;
    bool multi; /* a join's build side: every insert is a record of its own, no find, no merge */
    bool outer; /* multi: a probe record is given even when its pass holds no build record */
};
struct exec_hg;
static inline uint8_t *exec_hg_key(struct exec_hg_rec *rec)
{
    return (uint8_t *)rec + EXEC_HG_REC_BYTES;
}
static inline uint8_t *exec_hg_body(struct exec_hg_rec *rec)
{
    return (uint8_t *)rec + ((EXEC_HG_REC_BYTES + rec->key_len + 15u) & ~15u);
}
static inline uint32_t exec_hg_record_bytes(uint32_t key_len, uint32_t body_len)
{
    return ((EXEC_HG_REC_BYTES + key_len + 15u) & ~15u) + ((body_len + 15u) & ~15u);
}
cn_status exec_hg_open(struct exec_hg **out, struct run_ctx *run, const struct exec_hg_spec *spec);
/* The record of the key, nullptr when it has none. A record pointer holds until the next exec_hg call. */
cn_status exec_hg_find(struct exec_hg *hg, uint64_t hash, const uint8_t *key, uint32_t key_len,
                       cn_slice values, struct exec_hg_rec **rec);
/* A new record after a find that gave nullptr, its body zeroed, its seq the next arrival number. A record of more than
 * EXEC_HG_RECORD_MAX bytes is CN_ERR_INTERNAL. */
cn_status exec_hg_insert(struct exec_hg *hg, uint64_t hash, const uint8_t *key, uint32_t key_len, uint32_t body_len,
                         struct exec_hg_rec **rec);
/* After the last insert; then next gives each record once, CN_EOF after the last. */
cn_status exec_hg_finish(struct exec_hg *hg);
cn_status exec_hg_next(struct exec_hg *hg, struct exec_hg_rec **rec);
/* After finish: the records of the current table not yet given go to one temp stream in order and every slab but
 * the control slab is given back; next reads on from the stream. Idempotent. */
cn_status exec_hg_park(struct exec_hg *hg);
void exec_hg_close(struct exec_hg *hg); /* safe on nullptr; drops every stream and slab */
uint64_t exec_hg_hash(const uint8_t *key, uint32_t len);
/* For tests: ANDed onto the hash of every find and insert (all ones otherwise), and the partition streams written. */
extern uint64_t exec_hg_test_mask;
extern bool exec_hg_test_fixed;       /* for tests: mem_grant_grow is never asked: min_slabs and extra_slabs are all */
extern _Atomic uint64_t exec_hg_test_spilled; /* for tests: partition streams written by every table so far */
extern uint64_t exec_sort_test_input_parks; /* for tests: parks asked of a Sort that was still taking rows */
extern _Atomic uint64_t exec_hg_test_moved;   /* for tests: slots moved right by every placement so far */
uint64_t exec_hg_spills(const struct exec_hg *hg);
/* A multi table. Its build records go in with exec_hg_insert. exec_hg_built ends the build: *spilled
 * says whether the records went to partitions. If not, exec_hg_match gives the records of a hash in arrival order
 * (the caller compares their keys): *at starts as EXEC_HG_FIRST and *rec is nullptr after the last; the table must
 * not change in between. If spilled, every probe goes in with exec_hg_defer as a record of its body without a key,
 * into the partition of its hash behind that partition's build records; after exec_hg_finish, exec_hg_next_probe gives
 * the probe records back one at a time, CN_EOF after the last, each while the table holds the build records it can
 * match (exec_hg_match), and each exactly once with every build record of its hash: a partition that does not fit is
 * split again with its probes, and one hash whose build records do not fit is handled in passes that each give the
 * probes again. A probe record of a pass that holds no build record is not given unless spec.outer. The record given
 * holds until the next call, and exec_hg_probe_done follows its pairs: *last is whether no later pass gives it again;
 * if one does, it gives it with flags added to its own. */
cn_status exec_hg_built(struct exec_hg *hg, bool *spilled);
cn_status exec_hg_match(struct exec_hg *hg, uint64_t hash, uint64_t *at, struct exec_hg_rec **rec);
/* A built multi table that did not spill, by slot: the records of one hash stand in consecutive slots, in arrival
 * order, which is the order exec_hg_match gives them in and the slot it leaves in *at. nullptr for an empty slot. */
uint64_t exec_hg_slots(const struct exec_hg *hg);
struct exec_hg_rec *exec_hg_slot(struct exec_hg *hg, uint64_t slot);
/* The slots from a filled one on that exec_hg_match gives for its record's hash. */
uint64_t exec_hg_run(const struct exec_hg *hg, uint64_t slot);
cn_status exec_hg_defer(struct exec_hg *hg, uint64_t hash, const uint8_t *body, uint32_t body_len);
cn_status exec_hg_next_probe(struct exec_hg *hg, struct exec_hg_rec **rec);
cn_status exec_hg_probe_done(struct exec_hg *hg, struct exec_hg_rec *rec, uint32_t flags, bool *last);

/* A label expression (LABEL, WILDCARD, AND, OR, NOT) as a postfix program, tested against one element's labels or its
 * one relationship type. */
struct exec_label_insn {
    uint64_t id; /* LABEL: the id, PLAN_ID_ANY for a name the database does not hold */
    uint32_t n_children;
    uint8_t kind;
    uint8_t pad[3];
};
/* The id of a name record's name at the transaction's view; *found false while the database has none. kind stands in
 * for a record without one. */
cn_status exec_name_find(struct exec_ctx *ctx, plan_ref ref, uint8_t kind, bool *found, uint64_t *id);
/* A name record's name as a string value: its bytes in the running evaluation's, or its large value. */
cn_status exec_name_value(struct exec_ctx *ctx, plan_ref ref, val_ref *out);
/* Cypher's + on two values that are not both numbers: lists, strings and temporal values. */
cn_status exec_value_add(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out);

/* The evaluator's value steps (exec_value.c). Results borrow the running evaluation's bytes or are counted temp large
 * values. prop: the element's property key, null when it has none; get: a map's value at a string key, null when
 * absent; map: pairs holds n (key, value) pairs and is sorted in place, the last of equal keys wins. */
cn_status exec_value_prop(struct exec_ctx *ctx, const val_ref *element, uint64_t key, val_ref *out);
cn_status exec_value_get(struct exec_ctx *ctx, const val_ref *map, const val_ref *key, val_ref *out);
cn_status exec_value_map(struct exec_ctx *ctx, val_ref *pairs, uint32_t n, val_ref *out);
/* The union of two maps; for a key in both, the entry of upper. */
cn_status exec_value_map_join(struct exec_ctx *ctx, const val_ref *lower, const val_ref *upper, val_ref *out);
/* The n items in a list, inside wraps more lists of one item each. */
cn_status exec_value_list(struct exec_ctx *ctx, const val_ref *items, uint32_t n, uint64_t wraps, val_ref *out);
struct in_slot {
    uint64_t len, tail;
    uint8_t bytes[16];
};
struct pc_array *exec_in_cache(struct exec_stmt *stmt);
cn_status exec_in_probe(struct exec_ctx *ctx, struct pc_array *array, uint64_t base, uint64_t count,
                        uint8_t mode, const val_ref *value, bool insert, bool *found);
cn_status exec_value_in(struct exec_ctx *ctx, uint8_t mode, const val_ref *item, const val_ref *list, val_ref *out);
cn_status exec_value_index(struct exec_ctx *ctx, const val_ref *subject, const val_ref *index, val_ref *out);
/* from and upto are nullptr for a bound the slice leaves out. */
cn_status exec_value_slice(struct exec_ctx *ctx, const val_ref *list, const val_ref *from, const val_ref *upto,
                           val_ref *out);

/* A term's id in graph's dictionary from inside an evaluation, interned when missing: store's statement state is opened
 * at the first call, in a read-only statement too. CN_WAIT while the intern is acknowledged; the evaluation's replay
 * makes the same call, which then gives the id. CN_ERR_INTERNAL outside a transaction. */
cn_status exec_eval_term_id(struct exec_ctx *ctx, uint64_t graph, const val_ref *term, uint64_t *id);
/* Ephemeral blank node ids start at 2^63 (CKPT_ID_SPACE in ckpt.h), above every durable sequence id. */
enum : uint64_t { EXEC_EPHEMERAL_ID_BASE = 1ull << 63 };
/* BNODE's id: graph 0's term sequence below 2^63 when the transaction can write, else an ephemeral id from 2^63 up. */
cn_status exec_eval_blank_id(struct exec_ctx *ctx, uint64_t *id);
/* run(ctx, arg) with the byte area of an evaluation, for a caller outside one (the loader making RDF terms); what run
 * returns may borrow it until the next evaluation. */
cn_status exec_scratch_run(struct exec_ctx *ctx, cn_status (*run)(struct exec_ctx *ctx, void *arg), void *arg);

/* Inline sub-plans, for an operator that holds a SUBQUERY run at each evaluation (a Project, a PathSearch): children
 * 1 on are the sub-plans, and the holder takes EXEC_INLINE_SLABS more than its minimum. Before each evaluation of a
 * row the holder calls exec_inline_begin, which sets ctx->subqueries, and clears it after. An evaluation that returns
 * CN_CALL needs a sub-plan: the holder drops its half-built row and returns CN_CALL. Each call adds to the row's memo;
 * the holder replays the row from its start until it ends, then calls exec_inline_row_done. */
enum : uint32_t { EXEC_INLINE_SLABS = 3 };
cn_status exec_inline_open(exec_op *oper, struct exec_inline **out);
void exec_inline_close(struct exec_inline *inl); /* safe on nullptr */
cn_status exec_inline_begin(struct exec_inline *inl);
void exec_inline_row_done(struct exec_inline *inl);
/* The SUBQUERY step: child the sub-plan's child position, n_input the holder's input columns its Argument gets before
 * the arguments, oper its plan_subquery. */
cn_status exec_inline_value(struct exec_ctx *ctx, uint64_t child, uint64_t n_input, uint8_t oper, const val_ref *args,
                            uint32_t argc, const struct exec_batch *batch, uint32_t row, val_ref *out);

cn_status exec_labels_compile(struct exec_ctx *ctx, plan_ref expr, struct exec_label_insn *prog, uint32_t cap,
                              uint32_t *n);
/* stack: n entries of scratch. */
bool exec_labels_match(const struct exec_label_insn *prog, uint32_t n, const uint64_t *ids, uint32_t n_ids,
                       bool *stack);

/* Expand and ExpandInto, MultiwayExpand. */
extern const exec_vtab exec_expand_vtab;
extern uint32_t
    exec_expand_test_adj_after; /* for tests: when not 0, the input row at which the adjacency sets are built */
extern const exec_vtab exec_multiway_vtab;

/* Scan and Seek. */
extern const exec_vtab exec_scan_vtab;
extern const exec_vtab exec_seek_vtab;

/* The write operators: Create, SetProperty, SetLabels, RemoveProperty, RemoveLabels, Delete, Merge. */
extern const exec_vtab exec_write_vtab;
cn_status exec_write_save(exec_op *oper);
cn_status exec_save_slab(exec_op *oper, mem_slab *slot);
extern const exec_vtab exec_join_vtab;
extern const exec_vtab exec_apply_vtab;
extern const exec_vtab exec_union_vtab;
extern const exec_vtab exec_side_effect_vtab;
extern const exec_vtab exec_repeat_vtab;
extern const exec_vtab exec_minus_vtab;
extern const exec_vtab exec_construct_vtab;
extern const exec_vtab exec_tree_vtab;
extern const exec_vtab exec_path_vtab;
/* Test hook, reassigned only by unit tests: ANDed into PathSearch's match hashes, so 0 makes every pair collide. */
extern uint64_t exec_path_key_mask;
extern const exec_vtab exec_proc_vtab;
/* UpdateQuads (exec_quads.c), and its template quad over a row, which ConstructGraph shares: s, p, o and g in vals (g
 * null when the quad names none), inline bytes copied to buf (4 x FMT_INLINE_VALUE_MAX); fits false, nothing held, for
 * an unbound value or one its position cannot hold. release gives back the temp large values the evaluation counted. */
extern const exec_vtab exec_quads_vtab;
/* Catalog (exec_catalog.c): the data-definition statements of every language, one per input row. */
extern const exec_vtab exec_catalog_vtab;
/* The Catalog operator's index and constraint operations (exec_schema.c), state in a slab of exec_schema_bytes():
 * one call per input row until it returns other than CN_WAIT, then exec_schema_reset. */
struct exec_schema;
size_t exec_schema_bytes(void);
cn_status exec_schema_step(struct exec_ctx *ctx, struct exec_schema *st, uint16_t op, const val_ref *args,
                           uint32_t n_args);
void exec_schema_reset(struct exec_schema *st);
cn_status exec_quad_eval(struct exec_ctx *ctx, plan_ref quad, const struct exec_batch *batch, uint32_t row,
                         val_ref vals[4], uint8_t *buf, bool *fits);
void exec_quad_release(struct exec_ctx *ctx, val_ref vals[4]);
extern const exec_vtab exec_aggregate_vtab;
/* An aggregate's value over no row: the plan's plan_empty_result, else the function's own empty value. */
cn_status exec_agg_empty(struct exec_ctx *ctx, uint8_t empty_result, const struct exec_agg_vtab *vtab, val_ref *out);
/* The content of a string, bytes or list value, inline or large, into dst; CN_ERR_INTERNAL past cap. */
/* The AggFanout STATE bound: a combining Sort's payload holds it with a 3-byte head and a 12-byte side reference. */
enum : uint32_t { EXEC_FANOUT_STATE_MAX = 4080 };
/* Sets a cell through a temp large value of ours when a bytes body passes the inline bound. */
cn_status exec_cell_put(struct exec_ctx *ctx, struct exec_batch *out, uint32_t col, const val_ref *value);
cn_status exec_value_bytes(struct exec_ctx *ctx, const val_ref *value, uint8_t *dst, uint32_t cap, uint32_t *len);
/* AggFanout, and the merge of two fanout STATE values of the plan_aggregate agg (a Sort's combine). */
extern const exec_vtab exec_fanout_vtab;
/* HashAggregate and HashDistinct (exec_agg.c): one row per group, by hashing the keys. */
extern const exec_vtab exec_hgroup_vtab;
extern const exec_vtab exec_hjoin_vtab;
cn_status exec_agg_layout(struct exec_ctx *ctx, plan_ref agg, plan_ref *items, uint32_t *n_items);
cn_status exec_agg_merge(struct exec_ctx *ctx, plan_ref items, uint32_t n_items, uint8_t *acc, const uint8_t *next);

/* The built-in operator kinds' vtables, nullptr for a kind this version does not run. */
const exec_vtab *exec_op_vtab(uint16_t kind);

/* Ops and stages of one frame. A longer chain keeps its top part and reads the rest through a feed. */
enum : uint32_t { EXEC_CHAIN_MAX = EXEC_STAGE_OPS_MAX, EXEC_STAGES_MAX = 32 };
struct exec_chain {
    plan_ref node[EXEC_CHAIN_MAX]; /* upstream first */
    uint8_t stage[EXEC_CHAIN_MAX];
    uint8_t whole[EXEC_STAGES_MAX]; /* the stage's input spool is complete before it starts */
    uint8_t eager[EXEC_STAGES_MAX]; /* and an Eager cut it: index postings are flushed first */
    uint32_t n_ops;
    uint32_t n_stages;
    uint32_t peak; /* slabs of the costliest stage */
    uint8_t feed; /* node[0] is the rest of a longer chain, run as a sub-plan whose rows the chain reads */
};
cn_status exec_chain_plan(struct plan_arena *arena, plan_ref root, uint32_t grant_slabs, struct exec_chain *out);

/* The builtin library (exec_fn_*.c, exec_agg_*.c): each file's registry rows, numbered after exec_func.c's own in
 * this order. */
const struct func_entry *exec_fn_core_rows(uint32_t *n);
const struct func_entry *exec_fn_time_rows(uint32_t *n);
const struct func_entry *exec_fn_graphql_rows(uint32_t *n);
const struct func_entry *exec_fn_sparql_rows(uint32_t *n);
cn_status fn_sparql_ebv(struct exec_ctx *ctx, const val_ref *value, bool *truth, bool *okay);
cn_status fn_sparql_date(struct exec_ctx *ctx, const val_ref *value, val_ref *midnight);
/* The native value of an RDF literal of a numeric XSD type or xsd:boolean whose lexical form is valid; any other value
 * as it is. */
cn_status fn_sparql_native(struct exec_ctx *ctx, const val_ref *value, val_ref *out);
cn_status fn_sparql_date_diff(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out);
const struct func_entry *exec_fn_gremlin_rows(uint32_t *n);
const struct func_entry *exec_fn_element_rows(uint32_t *n);
const struct func_entry *exec_agg_core_rows(uint32_t *n);
const struct func_entry *exec_effect_rows(uint32_t *n);
const struct func_entry *exec_fn_gtype_rows(uint32_t *n);
const struct func_entry *exec_fn_gby_rows(uint32_t *n);
cn_status fn_entry_part(struct exec_ctx *ctx, const val_ref *entry, bool keys, bool token, val_ref *out);
const struct func_entry *exec_agg_gremlin_rows(uint32_t *n);
void exec_effects_close(struct exec_ctx *ctx);

/* Temporal and duration values for the evaluator: a property of one (CN_ERR_NOT_FOUND, no error set, for a name it
 * lacks), temporal + duration in either order, temporal - duration, duration +- duration, duration * number in either
 * order and duration / number. */
cn_status fn_temporal_field(struct exec_ctx *ctx, const val_ref *value, cn_slice name, val_ref *out);
cn_status fn_temporal_add(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out);
cn_status fn_temporal_sub(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out);
cn_status fn_duration_mul(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out);
cn_status fn_duration_div(struct exec_ctx *ctx, const val_ref *left, const val_ref *right, val_ref *out);

uint64_t fn_rand_u64(struct exec_ctx *ctx);
/* nextDouble() of the java.util.Random stream of a seeded Gremlin step (seed, number), as coin() draws it. */
cn_status fn_seeded_double(struct exec_ctx *ctx, const val_ref *seed, const val_ref *number, double *out);
bool exec_batch_flat(const struct exec_batch *batch);
cn_status fn_type_error(struct exec_ctx *ctx);    /* CN_ERR_TYPE, EXEC_DETAIL_ARG_TYPE */
cn_status fn_value_error(struct exec_ctx *ctx);   /* CN_ERR_ARGUMENT, EXEC_DETAIL_ARG_VALUE */
bool fn_is_null(const val_ref *value);            /* null or unbound */
uint8_t fn_tag(const val_ref *value);             /* a large value's inner tag */
bool fn_number(const val_ref *value, double *out);
bool fn_number_of(struct exec_ctx *ctx, const val_ref *value, double *out);

struct fn_dec_total {
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 3];
};
val_ref fn_total_get(const struct fn_dec_total *total);
void fn_total_close(struct exec_ctx *ctx, struct fn_dec_total *total);
cn_status fn_total_calc(struct exec_ctx *ctx, struct fn_dec_total *total, uint8_t op, const val_ref *a,
                        const val_ref *b, int64_t scale);

/* The value encoding of a decimal or integer result, in a fixed buffer; fn_enc_write fails with CN_ERR_UNSUPPORTED past
 * it, and fn_dec_status names that limit in the statement's error. */
struct fn_enc_sink {
    struct val_sink base;
    uint32_t len;
    uint8_t bytes[FMT_INLINE_VALUE_MAX + 16];
};
cn_status fn_enc_write(struct val_sink *sink, const uint8_t *bytes, uint32_t n);
cn_status fn_decimal(struct exec_ctx *ctx, uint8_t op, const val_ref *left, const val_ref *right, int64_t scale,
                     uint8_t rounding, val_ref *out);
cn_status fn_dec_status(struct exec_ctx *ctx, cn_status status);
uint32_t fn_int128_text(uint64_t lo, int64_t hi, char *text); /* 41 bytes of text */
/* An RDF literal of datatype type (an IRI value, interned in graph 0 when missing; CN_WAIT passes on), lang "" for
 * none. */
cn_status fn_literal_out(struct exec_ctx *ctx, const val_ref *type, const uint8_t *lex, uint64_t n, const uint8_t *lang,
                         uint64_t lang_n, val_ref *out);
cn_status fn_xsd_out(struct exec_ctx *ctx, const char *local, const uint8_t *lex, uint64_t n, val_ref *out);

/* The element walks: name-sorted (name, key | value | property item) pairs, by mode. */
enum fn_entry : uint8_t { FN_ENTRY_KEY, FN_ENTRY_VALUE, FN_ENTRY_ITEM };
cn_status fn_element_name(struct exec_ctx *ctx, uint8_t kind, uint64_t id, val_ref *out);
cn_status fn_element_labels(struct exec_ctx *ctx, const val_ref *element, cn_status (*label)(void *arg, uint64_t label),
                            void *arg);
cn_status fn_element_entries(struct exec_ctx *ctx, const val_ref *element, uint8_t mode, uint32_t *n, val_ref **pairs);
cn_status fn_item_field(struct exec_ctx *ctx, const val_ref *item, uint64_t meta, val_ref *out);
cn_status fn_item_value(struct exec_ctx *ctx, const val_ref *item, val_ref *out);
cn_status fn_element_props(struct exec_ctx *ctx, const val_ref *element, bool values, val_ref *out);

/* A string, list, map or path result: content appended in order (list items, map keys then values, in key order; a
 * path's step count, then its body), inline when it fits and otherwise a temp large value the statement counts once,
 * which end hands to the caller. */
struct fn_out {
    struct exec_ctx *ctx;
    uint64_t count;
    uint32_t len;
    uint8_t tag;
    bool large;
    bool raw; /* bytes were added other than as whole items */
    uint8_t pad;
    struct val_builder builder;
    struct lob_writer lob; /* a large path */
    uint8_t buf[FMT_INLINE_VALUE_MAX];
};
void fn_out_init(struct fn_out *out, struct exec_ctx *ctx, uint8_t tag);
cn_status fn_out_add(struct fn_out *out, const uint8_t *bytes, uint64_t n);
cn_status fn_out_list(struct fn_out *out, const val_ref *value);
cn_status fn_out_item(struct fn_out *out, const val_ref *value);
/* One item: the n items in a list, inside levels more lists of one item each. */
cn_status fn_out_nested(struct fn_out *out, const val_ref *items, uint32_t n, uint64_t levels);
cn_status fn_out_key(struct fn_out *out, const uint8_t *key, uint64_t n);
cn_status fn_out_end(struct fn_out *out, val_ref *result); /* closes out */
/* fn_out_end for an out in an aggregate state: an inline result lives in out until it is used again. */
cn_status fn_out_keep(struct fn_out *out, val_ref *result);
void fn_out_close(struct fn_out *out);
cn_status fn_string(struct exec_ctx *ctx, const uint8_t *bytes, uint64_t n, val_ref *out);
/* The operator needs no more input (a satisfied Limit): in a transaction that cannot write, the driver ends the
 * inputs of the operators before it; elsewhere it changes nothing and the operator keeps skipping rows. */
void exec_input_done(exec_op *oper);
/* Cypher's range(from, upto[, step]); Unwind gives its items without building the list. */
cn_status fn_range(struct exec_ctx *ctx, const val_ref *args, uint32_t n, val_ref *out);

/* The items of a list, set or map, inline or large; a map's key comes as a string. */
struct fn_iter {
    struct exec_ctx *ctx;
    struct val_items *items; /* large values only, in slab */
    mem_slab slab;
    base_cursor cur;
    uint64_t count;
    uint8_t tag;
};
cn_status fn_iter_open(struct fn_iter *iter, struct exec_ctx *ctx, const val_ref *value); /* CN_ERR_TYPE */
cn_status fn_iter_next(struct fn_iter *iter, val_ref *key, val_ref *value);               /* CN_EOF */
void fn_iter_close(struct fn_iter *iter);

/* A string, bytes or IRI value's content by byte offset, inline or large, and its code points in order. */
struct fn_text {
    struct exec_ctx *ctx;
    const uint8_t *bytes;
    uint64_t len;
    lob_loc loc;
    uint64_t head; /* a large value's offset of the first byte */
    bool large;
};
cn_status fn_text_open(struct fn_text *text, struct exec_ctx *ctx, const val_ref *value); /* CN_ERR_TYPE */
cn_status fn_text_at(const struct fn_text *text, uint64_t off, uint8_t *dst, uint32_t n);
cn_status fn_text_copy(struct fn_out *out, const struct fn_text *text, uint64_t from, uint64_t upto);
cn_status fn_text_piece(struct exec_ctx *ctx, const struct fn_text *text, uint64_t from, uint64_t upto, val_ref *out);
bool fn_parse_integer(cn_slice text, int64_t *out);
bool fn_parse_float(cn_slice text, double *out);
/* Whether needle occurs in hay at off; the first offset at or after from where it occurs, or UINT64_MAX. */
cn_status fn_text_equal_at(const struct fn_text *hay, uint64_t off, const struct fn_text *needle, bool *equal);
cn_status fn_text_find(const struct fn_text *hay, const struct fn_text *needle, uint64_t from, uint64_t *pos);
/* A text's code points; the byte offset of code point n, or the end. */
cn_status fn_cp_count(const struct fn_text *text, uint64_t *count);
cn_status fn_cp_offset(const struct fn_text *text, uint64_t n, uint64_t *off);
struct fn_cps {
    const struct fn_text *text;
    uint64_t pos;
    uint64_t win_at;
    uint32_t win_len;
    uint8_t window[256];
};
void fn_cps_open(struct fn_cps *cps, const struct fn_text *text, uint64_t pos);
cn_status fn_cps_next(struct fn_cps *cps, uint32_t *code_point, uint32_t *len); /* CN_EOF */

/* A string's text, or an RDF literal's lexical form. */
cn_status fn_lexical_text(struct exec_ctx *ctx, const val_ref *value, struct fn_text *lex);
/* text in upper or lower case into out, or only counted in bytes when out is null. */
cn_status fn_case_copy(struct fn_out *out, const struct fn_text *text, bool upper, uint64_t *bytes);

/* MD5, SHA-1, SHA-256, SHA-384 and SHA-512 over bytes fed in pieces; end writes the digest and returns its length. */
enum : uint8_t { FN_MD5, FN_SHA1, FN_SHA256, FN_SHA384, FN_SHA512 };
struct fn_hash {
    uint64_t total;
    uint32_t h32[8];
    uint64_t h64[8];
    uint8_t pending[128];
    uint32_t used;
    uint8_t kind;
    uint8_t pad[3];
};
void fn_hash_init(struct fn_hash *hash, uint8_t kind);
void fn_hash_add(struct fn_hash *hash, const uint8_t *bytes, uint64_t n);
uint32_t fn_hash_end(struct fn_hash *hash, uint8_t *digest);

#endif
