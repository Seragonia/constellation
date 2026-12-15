/* Layer 10: the typed logical algebra, semantics flags, effects and Eager placement, the paged compile arena, EXPLAIN.
 * Compile and statement tasks on engine workers; one task at a time per arena. */
#ifndef CN_PLAN_H
#define CN_PLAN_H

#include "base.h"
#include "buf.h"
#include "tmp.h"

typedef uint64_t plan_ref; /* arena page index × PS + offset in the page (at least FMT_PAGE_HDR_BYTES); 0 = none */
enum : uint32_t { PLAN_PIN_MAX = 8, PLAN_OBJECT_MAX = 4056 };
struct plan_arena {
    alignas(8) uint8_t state[256];
}; /* zeroed is closed */

enum plan_op : uint16_t {
    PLAN_OP_ARGUMENT = 1,
    PLAN_OP_VALUES,
    PLAN_OP_SCAN,
    PLAN_OP_SEEK,
    PLAN_OP_PROCEDURE_CALL,
    PLAN_OP_EXPAND,
    PLAN_OP_PATH_SEARCH,
    PLAN_OP_FILTER,
    PLAN_OP_PROJECT,
    PLAN_OP_UNWIND,
    PLAN_OP_LIMIT,
    PLAN_OP_DISTINCT,
    PLAN_OP_SORT,
    PLAN_OP_TOP_K,
    PLAN_OP_JOIN,
    PLAN_OP_APPLY,
    PLAN_OP_UNION,
    PLAN_OP_INTERSECT,
    PLAN_OP_EXCEPT,
    PLAN_OP_MINUS,
    PLAN_OP_AGGREGATE,
    PLAN_OP_EAGER,
    PLAN_OP_REPEAT,
    PLAN_OP_SIDE_EFFECT,
    PLAN_OP_BARRIER,
    PLAN_OP_UNIQUE_RELS,
    PLAN_OP_CREATE,
    PLAN_OP_SET_PROPERTY,
    PLAN_OP_SET_LABELS,
    PLAN_OP_REMOVE_PROPERTY,
    PLAN_OP_REMOVE_LABELS,
    PLAN_OP_DELETE,
    PLAN_OP_MERGE,
    PLAN_OP_UPDATE_QUADS,
    PLAN_OP_LOAD,
    PLAN_OP_COPY_FROM,
    PLAN_OP_CATALOG,
    PLAN_OP_RESULT,
    PLAN_OP_CONSTRUCT_GRAPH,
    PLAN_OP_CONSTRUCT_TREE,
    PLAN_OP_EXPLAIN,
    PLAN_OP_PROFILE,
    /* Physical only: the optimizer's choices, run by exec. */
    PLAN_OP_EXPAND_INTO,
    PLAN_OP_MULTIWAY_EXPAND,
    PLAN_OP_SPOOL,
    PLAN_OP_ANALYZE,
    PLAN_OP_ALGORITHM,
    PLAN_OP_AGG_FANOUT,
    PLAN_OP_HASH_AGG,      /* an AggFanout and its combining Sort in one: a row per group, by hashing */
    PLAN_OP_HASH_DISTINCT, /* a Distinct on the whole row, by hashing */
    PLAN_OP_HASH_JOIN,     /* an inner keyed Join by hashing: the left input streams, the right is the table */
    /* COPY (query) TO, registered by ld: a FileWrite, or for Parquet a ParquetWrite over a Sort over a
     * ParquetTranspose, whose rows are (group, column, row, value) and (group, -1, rows in the group, null). */
    PLAN_OP_FILE_WRITE,
    PLAN_OP_PARQUET_TRANSPOSE,
    PLAN_OP_PARQUET_WRITE,
    PLAN_OP_COUNT
};

/* Effect kinds; PLAN_EFFECT_ANY intersects every entry, and the id PLAN_ID_ANY every id of its kind (a write whose keys
 * are known only at run time, SET n += $map). */
enum plan_effect_kind : uint8_t {
    PLAN_EFFECT_LABEL = 1,
    PLAN_EFFECT_TYPE,
    PLAN_EFFECT_PROP_KEY,
    PLAN_EFFECT_NODE_EXISTENCE,
    PLAN_EFFECT_REL_EXISTENCE,
    PLAN_EFFECT_GRAPH,
    PLAN_EFFECT_CATALOG,
    PLAN_EFFECT_INDEX,
    PLAN_EFFECT_FILE,
    PLAN_EFFECT_TXN,
    PLAN_EFFECT_ANY
};
#define PLAN_ID_ANY UINT64_MAX

enum plan_row_order : uint8_t { PLAN_ROW_ORDER_ANY, PLAN_ROW_ORDER_SEQUENCE };
enum plan_null_target : uint8_t { PLAN_NULL_IGNORE, PLAN_NULL_ERROR };
/* Why plan_place_eager put an Eager: the rule of the Eager pass that required it. */
enum plan_eager_reason : uint8_t {
    PLAN_EAGER_LATER_READ = 1,
    PLAN_EAGER_READS_OWN_WRITE,
    PLAN_EAGER_HALLOWEEN,
    PLAN_EAGER_TRUNCATION,
    PLAN_EAGER_UNION_ORDER
};
/* plan_node.flags. ONE_ROW_PER_CHUNK marks an Apply whose inner sub-plan runs once per outer row; SORT_* are the
 * Sort flags; DISTINCT makes a Union, Intersect or Except drop duplicates; EARLY_STOP marks a streaming operator below
 * a Limit with no Eager or write between them; SEEK_EACH makes a Seek's one key a list, sought item by item, each
 * distinct non-null item once. */
enum : uint8_t {
    PLAN_NODE_ORDERED_BRANCHES = 1,
    PLAN_NODE_ONE_ROW_PER_CHUNK = 2,
    PLAN_NODE_SORT_UNIQUE = 4,
    PLAN_NODE_SORT_COMBINE = 8,
    PLAN_NODE_SORT_LIMIT = 16,
    PLAN_NODE_DISTINCT = 32,
    PLAN_NODE_EARLY_STOP = 64,
    PLAN_NODE_SEEK_EACH = 128
};
/* plan_node.join_kind of Join and Apply; 0 elsewhere. */
enum plan_join_kind : uint8_t {
    PLAN_JOIN_INNER = 1,
    PLAN_JOIN_LEFT,
    PLAN_JOIN_FULL,
    PLAN_JOIN_SEMI,
    PLAN_JOIN_ANTI,
    PLAN_JOIN_MARK,
    PLAN_JOIN_COUNT,
    PLAN_JOIN_CROSS
};

struct plan_effect {
    uint8_t kind;
    uint8_t pad[7];
    uint64_t id;
};
/* Two entries inline, the rest in an arena list of references to plan_effect objects. */
struct plan_effects {
    struct plan_effect inline_entries[2];
    plan_ref overflow;
};

/* A set of value tags (bit FMT_TAG_x), flags, and for a list its element type (0 = ANY). */
enum : uint8_t { PLAN_TYPE_NULLABLE = 1, PLAN_TYPE_MAY_BE_UNBOUND = 2 };
#define PLAN_TYPE_ANY_TAGS UINT32_MAX
struct plan_type {
    uint32_t tags;
    uint8_t flags;
    uint8_t pad[3];
    plan_ref element;
};
static_assert(sizeof(struct plan_type) == 16);

/* The flags a front end sets per plan; values per flag as the plan algebra defines them. */
struct plan_sem {
    uint8_t cmp_mode, result_kind, path_mode, missing, bad_type_rule, null_order, int_overflow, div_zero;
    uint8_t clock, write_visibility, error_scope, union_columns, merge_rule, empty_agg;
    uint8_t path_selector;
    uint8_t value_keyed : 1; /* the plan cache keys parameter-dependent shapes on the values' hash */
    uint8_t drop_null_properties : 1;
    uint8_t pad[16];
};
static_assert(sizeof(struct plan_sem) == 32);

enum plan_missing : uint8_t { PLAN_MISSING_NULL = 1, PLAN_MISSING_UNBOUND, PLAN_MISSING_NO_ROW };
enum plan_result_kind : uint8_t { PLAN_RESULT_BAG = 1, PLAN_RESULT_BAG_BULK, PLAN_RESULT_SET, PLAN_RESULT_TREE };
enum plan_path_mode : uint8_t {
    PLAN_PATH_NONE = 0,
    PLAN_PATH_WALK,
    PLAN_PATH_TRAIL,
    PLAN_PATH_SIMPLE,
    PLAN_PATH_ACYCLIC
};
enum plan_path_selector : uint8_t {
    PLAN_SELECT_ALL = 1,
    PLAN_SELECT_ANY_K,
    PLAN_SELECT_ANY_SHORTEST,
    PLAN_SELECT_ALL_SHORTEST,
    PLAN_SELECT_SHORTEST_K,
    PLAN_SELECT_SHORTEST_K_GROUP,
    PLAN_SELECT_REACHABLE
};
enum plan_bad_type : uint8_t {
    PLAN_BAD_TYPE_COMPILE = 1,
    PLAN_BAD_TYPE_RUNTIME,
    PLAN_BAD_TYPE_NULL,
    PLAN_BAD_TYPE_FALSE,
    PLAN_BAD_TYPE_ERROR_VALUE
};
enum plan_null_order : uint8_t { PLAN_NULLS_LARGEST = 1, PLAN_NULLS_LAST, PLAN_NULLS_BY_MODE };
enum plan_int_overflow : uint8_t { PLAN_OVERFLOW_ERROR = 1, PLAN_OVERFLOW_PROMOTE };
/* Integer division by zero, then float division by zero: an error and IEEE, an error and an error, or no value
 * (unbound, SPARQL's expression error) and IEEE. */
enum plan_div_zero : uint8_t { PLAN_DIV_ERROR_IEEE = 1, PLAN_DIV_ERROR, PLAN_DIV_ERROR_VALUE };
enum plan_clock : uint8_t {
    PLAN_CLOCK_PER_FUNCTION = 1,
    PLAN_CLOCK_STATEMENT,
    PLAN_CLOCK_TRANSACTION,
    PLAN_CLOCK_REALTIME
};
enum plan_visibility : uint8_t {
    PLAN_VIS_CLAUSE = 1,
    PLAN_VIS_STATEMENT,
    PLAN_VIS_STEP,
    PLAN_VIS_REQUEST,
    PLAN_VIS_FIELD_ORDER
};
enum plan_error_scope : uint8_t { PLAN_ERRORS_STATEMENT = 1, PLAN_ERRORS_REQUEST, PLAN_ERRORS_FIELD };
enum plan_union_columns : uint8_t {
    PLAN_UNION_NONE = 0,
    PLAN_UNION_BY_NAME,
    PLAN_UNION_BY_POSITION,
    PLAN_UNION_PAD_UNBOUND
};
/* merge_rule: 1 when a Merge sees its own earlier rows; empty_agg: the cn_lang whose empty-aggregate row applies. */

/* A name record: the kind store_name_find takes (0 for a name the store never interns, such as a variable) and the
 * byte length. With is_lob 0, bytes is an arena object of len bytes; with is_lob 1 (names above 1,000 bytes), bytes is
 * an arena object holding the lob_loc of a temp large value of len bytes, counted in the statement's exec_lobs. lang
 * fills it; opt and exec read it. */
struct plan_name {
    uint64_t len;
    uint8_t kind;
    uint8_t is_lob;
    uint8_t pad[6];
    plan_ref bytes;
};
static_assert(sizeof(struct plan_name) == 24);

/* An output column: its type, the column group (the columns one operator added together) and its kind. */
enum plan_column_kind : uint8_t {
    PLAN_COL_VALUE = 1,
    PLAN_COL_NODE,
    PLAN_COL_RELATIONSHIP,
    PLAN_COL_PATH,
    PLAN_COL_OUTER_ROW,
    PLAN_COL_AGG_STATE,
    PLAN_COL_BULK
};
struct plan_column {
    struct plan_type type;
    uint32_t group;
    uint8_t kind;
    uint8_t pad[3];
    plan_ref name; /* the name record of the column's variable, or 0 */
};
static_assert(sizeof(struct plan_column) == 32);

/* Expression nodes, which exec compiles into a postfix program. arg and aux per kind: CONST the encoded value's
 * reference and length; PARAM the parameter's index; COLUMN the input column's index; LOCAL the depth of the
 * comprehension or quantifier that binds it; CALL the function registry id; PROP the key id, or PLAN_ID_ANY with aux
 * the key's name record when the key is unknown at compile time; SUBQUERY the sub-plan's child position in the node
 * that holds the expression, and aux the input columns its Argument receives, then one column per child, a value
 * computed where the expression is evaluated (a comprehension's variable), the sub-plan running again at each
 * evaluation; LABEL the label or type id, or PLAN_ID_ANY with aux the name record. A label expression is a tree of
 * LABEL, WILDCARD, AND, OR and NOT; HAS_LABELS tests its first child against the label expression in its second. A
 * MAP's children are PROP expressions, each with the key id in arg and the value as its one child. op is the
 * comparison, arithmetic or quantifier of its kind. */
enum plan_expr_kind : uint8_t {
    PLAN_EXPR_CONST = 1,
    PLAN_EXPR_PARAM,
    PLAN_EXPR_COLUMN,
    PLAN_EXPR_LOCAL,
    PLAN_EXPR_CALL,
    PLAN_EXPR_PROP,
    PLAN_EXPR_AND,
    PLAN_EXPR_OR,
    PLAN_EXPR_XOR,
    PLAN_EXPR_NOT,
    PLAN_EXPR_COMPARE,
    PLAN_EXPR_ARITH,
    PLAN_EXPR_IS_NULL,
    PLAN_EXPR_IN,
    PLAN_EXPR_CASE,
    PLAN_EXPR_LIST,
    PLAN_EXPR_MAP,
    PLAN_EXPR_INDEX,
    PLAN_EXPR_SLICE,
    PLAN_EXPR_COMPREHENSION,
    PLAN_EXPR_QUANTIFIER,
    PLAN_EXPR_SUBQUERY,
    PLAN_EXPR_LABEL,
    PLAN_EXPR_HAS_LABELS,
    PLAN_EXPR_WILDCARD
};
/* plan_expr.op per kind: COMPARE plan_cmp_op, ARITH plan_arith_op, QUANTIFIER plan_quantifier, IS_NULL 1 for IS NOT
 * NULL, COMPREHENSION plan_comprehension, SUBQUERY plan_subquery, CASE plan_case; 0 elsewhere. */
/* CASE children: SEARCHED, when1, then1, when2, then2 ... and an optional last else (an odd count); SIMPLE, the tested
 * value first, then the same pairs, each when compared to it with val_equal. With no else and no when matched the
 * result is null, or unbound under PLAN_CASE_UNBOUND_ON_MISS in plan_expr.flags. */
enum plan_case : uint8_t { PLAN_CASE_SEARCHED = 1, PLAN_CASE_SIMPLE };
enum : uint16_t { PLAN_CASE_UNBOUND_ON_MISS = 1 };
/* A CONST too large for the arena: arg is the arena object that holds the lob_loc itself (what a plan_name with
 * is_lob 1 has in bytes, not a plan_name), of a temp large value counted in exec_lobs; the value is FMT_TAG_LOB_REF at
 * that loc, whose inner tag gives its type; aux is the value's length. */
enum : uint16_t { PLAN_EXPR_CONST_LOB = 2 };
/* A PROP inside MAP with its key and value as children, instead of a name in aux. */
enum : uint8_t { PLAN_PROP_PAIR = 1 };
/* The top 8 bits of plan_expr.flags are the front end's own lowering markers; validate, opt and exec ignore them. The
 * low 8 bits are the plan's, each named above. */
enum : uint16_t { PLAN_EXPR_FLAGS_FRONTEND = 0xff00 };
enum plan_cmp_op : uint8_t { PLAN_CMP_EQ = 1, PLAN_CMP_NE, PLAN_CMP_LT, PLAN_CMP_LE, PLAN_CMP_GT, PLAN_CMP_GE };
enum plan_arith_op : uint8_t {
    PLAN_ARITH_ADD = 1,
    PLAN_ARITH_SUB,
    PLAN_ARITH_MUL,
    PLAN_ARITH_DIV,
    PLAN_ARITH_MOD,
    PLAN_ARITH_POW,
    PLAN_ARITH_NEG
};
enum plan_quantifier : uint8_t { PLAN_QUANT_ALL = 1, PLAN_QUANT_ANY, PLAN_QUANT_NONE, PLAN_QUANT_SINGLE };
/* Children: the list, then the filter (or 0), then the mapping (or 0); REDUCE adds the initial value first. */
enum plan_comprehension : uint8_t { PLAN_COMPREHEND_LIST = 1, PLAN_COMPREHEND_REDUCE };
enum plan_subquery : uint8_t {
    PLAN_SUBQUERY_EXISTS = 1,
    PLAN_SUBQUERY_COUNT,
    PLAN_SUBQUERY_COLLECT,
    PLAN_SUBQUERY_VALUE
};
struct plan_expr {
    uint8_t kind;
    uint8_t op;
    uint16_t flags;
    uint32_t child_count;
    struct plan_type type;
    uint64_t arg;
    uint64_t aux;
    plan_ref children;
};
static_assert(sizeof(struct plan_expr) == 48);

/* A Sort key: an expression, descending, and nulls first when the sort's null order leaves it open. */
struct plan_sort_key {
    plan_ref expr;
    uint8_t descending;
    uint8_t nulls_first;
    uint8_t pad[6];
};

/* Operator parameter records, named by plan_node.params. Expressions are plan_expr references (0 = none); columns are
 * indices into the input row, the left child's columns then the right child's, and output columns follow the input
 * ones; PLAN_COL_NONE is no column. Lists are arena lists of references, or of plain integers where stated. Effect
 * sets stay on the node. */
#define PLAN_COL_NONE UINT32_MAX
enum plan_element : uint8_t { PLAN_ELEMENT_NODE = 1, PLAN_ELEMENT_RELATIONSHIP, PLAN_ELEMENT_QUAD };
enum plan_direction : uint8_t { PLAN_DIR_OUT = 1, PLAN_DIR_IN, PLAN_DIR_BOTH };
/* FAR_CACHE: the statement writes nothing, so the far label may be answered from a bitmap built once. COUNT: the
 * Expand's matches are only counted (plan_expand). LOOP_TWICE: a BOTH Expand reads an undirected self-loop from both
 * of its ends, as Gremlin's both() does. */
enum : uint8_t {
    PLAN_PARAM_TO_BOUND = 1,
    PLAN_PARAM_OPTIONAL = 2,
    PLAN_PARAM_FAR_CACHE = 4,
    PLAN_PARAM_ADJACENCY = 8,
    PLAN_PARAM_COUNT = 16,
    PLAN_PARAM_LOOP_TWICE = 32,
    PLAN_PARAM_COUNT_PAIR = 64, /* same directed type twice, distinct relationships, scan input */
    PLAN_PARAM_PAIR_SAME_LABEL = 128 /* all three nodes use the start scan's one label */
};
enum : uint32_t { PLAN_EXPAND_UNIQUE_MAX = 16 };

/* A quad pattern or template: subject, predicate, object and graph expressions. */
struct plan_quad {
    plan_ref s, p, o, g;
};

/* Scan: elements of one kind of graph, those matching labels (nodes: a label expression; relationships: a type
 * expression) or quad; the element goes to out_col. props, set by opt on a node Scan without a child, lists at most
 * EXEC_SCAN_PROPS_MAX property key ids (plain integers) whose values (null when absent) go to out_col + 1 + i.
 * prop_bounds lists plan_scan_bound objects: a Filter right above keeps only rows whose property prop compares true
 * with value, so its cursor may pass over base leaves whose zone maps prove that no value there does. */
struct plan_scan_bound {
    uint32_t prop; /* the index in props */
    uint8_t op;    /* plan_cmp_op with property on the left, or 0 for STARTS WITH */
    uint8_t pad[3];
    plan_ref value; /* a CONST or PARAM expression */
};
/* With count set, by opt alone, a node Scan of every node or of one label, without child, predicate or props, gives
 * one row whose one column out_col holds the number of its nodes, read from the graph's statistics (no row when there
 * is none). */
struct plan_scan {
    uint8_t element;
    uint8_t count;
    uint16_t early_bounds; /* leading bounds from a scan predicate made entirely of bound comparisons */
    uint32_t out_col;
    uint64_t graph;
    plan_ref labels;
    plan_ref quad;    /* struct plan_quad for PLAN_ELEMENT_QUAD */
    plan_ref dataset; /* list of graph-name expressions, 0 for the default graph */
    plan_ref predicate;
    plan_ref props;
    plan_ref prop_bounds;
    bool graph_names; /* place each visible named graph in quad column 3 */
    uint16_t unused; /* leading columns from out_col unread by the direct consumer */
};

/* Seek: the rows of keyspace (or of index when not 0) whose key equals keys, a list of expressions, in graph (the
 * statement's bound graph, as in Scan). keys are the leading key columns in keyspace order: KS_NODE node; KS_OUT src,
 * type, dst, rel_id; KS_IN dst, type, src, rel_id; KS_LABEL label, node; KS_RTYPE type, src, rel_id; each an integer
 * or an element value whose id is taken. Fewer keys than columns seek a prefix range. index is 0 or the catalog id of
 * a CAT_INDEX or a CAT_CONSTRAINT (catalog ids share one sequence): exec finds its kind with store_catalog_get and
 * probes its key_index range, and the keys are then the indexed values. A Seek with a child runs once per input row. */
struct plan_seek {
    uint32_t keyspace;
    uint32_t out_col;
    uint64_t index;
    plan_ref keys;
    uint64_t graph;
};

/* Values: rows lists of expression lists, each of n_cols. */
struct plan_values {
    uint32_t n_rows;
    uint32_t n_cols;
    plan_ref rows;
};

/* ProcedureCall, and the operator a procedure runs as (Analyze, Algorithm): func is the registry id; args
 * the argument expressions in signature order; yields a list of integers, the output column of each procedure output
 * or PLAN_COL_NONE. mode is the procedure's side effect (func_side_effect of exec.h); graph the statement's bound
 * graph, which an operator procedure runs on. */
struct plan_procedure_call {
    uint32_t func;
    uint8_t mode;
    uint8_t pad[3];
    plan_ref args;
    plan_ref yields;
    uint64_t graph;
};

/* Expand: from from_col along relationships of types (a type expression, 0 for any) to to_col, which is an input
 * column when PLAN_PARAM_TO_BOUND is set; the relationship goes to rel_col. where, 0 for none, is a predicate over the
 * output row that a relationship must pass to count as a match (the optimizer's form of an OPTIONAL MATCH's WHERE).
 * A far_label under PLAN_PARAM_FAR_CACHE may be answered from a bitmap of the label's nodes, since a statement that
 * writes nothing sees the same labels throughout. Under PLAN_PARAM_COUNT the Expand gives no row per match: its output
 * is an integer to_col (optional also gives the non-null count after it), and its rows sum to the row count, which
 * the Aggregate above adds up; rel_col is PLAN_COL_NONE. unique, then, lists at most PLAN_EXPAND_UNIQUE_MAX input
 * columns (integers) that each hold one relationship or null, the UniqueRels the Expand stands for: a match equal to
 * one of them does not count, and a row that holds one relationship in two of them counts nothing. */
struct plan_expand {
    uint32_t from_col;
    uint32_t to_col;
    uint32_t rel_col;
    uint8_t direction;
    uint8_t flags;
    uint8_t far_tag; /* TRUE/FALSE for a neighbour comparison, STRING for equal endpoint properties */
    uint8_t count_sources; /* count each scan node with at least one match once */
    uint64_t far_key;
    uint64_t graph;
    plan_ref types;
    plan_ref where;
    /* 0, or a PLAN_EXPR_LABEL the far node must have (the optimizer's form of a label Filter above). */
    plan_ref far_label;
    plan_ref unique;
    /* Observed range cost before reusing source spans, measured in sequential relationships. */
    uint64_t adj_after;
};

/* MultiwayExpand: ranges is a list of plan_expand whose to_col is this node's; an ExpandInto with TO_BOUND above binds
 * each range's rel_col afterwards. */
struct plan_multiway_expand {
    uint32_t to_col;
    uint32_t n_ranges;
    uint64_t graph;
    plan_ref ranges;
    uint64_t adj_min_rows; /* first input row that builds adjacency sets, zero for ranges only */
    plan_ref far_label;    /* label of the intersection node, read-only plans only */
};

/* One edge of a path automaton: from state to state over one relationship of types matching predicate, or, with
 * direction 0, a move that takes no relationship. rel_binding is 1 + the index in bindings that takes the
 * relationship (0: none); node_bindings a list of 1 + the indices that take the node after the move. row_predicate
 * reads only the input row and this move's elements, which stand at PLAN_PATH_COL_REL, PLAN_PATH_COL_FROM and
 * PLAN_PATH_COL_TO (a move without relationship has a null REL and FROM equal to TO), so a search over (node, state)
 * pairs can test it; a test that reads across moves belongs to plan_path_search.predicate. */
#define PLAN_PATH_COL_REL  (UINT32_MAX - 3)
#define PLAN_PATH_COL_FROM (UINT32_MAX - 2)
#define PLAN_PATH_COL_TO   (UINT32_MAX - 1)
struct plan_path_transition {
    uint32_t from_state;
    uint32_t to_state;
    uint8_t direction;
    uint8_t pad[3];
    uint32_t rel_binding;
    plan_ref types;
    plan_ref predicate; /* over the relationship and its target, as columns 0 and 1 */
    plan_ref node_bindings;
    plan_ref row_predicate;
};

/* PathSearch: mode is plan_path_mode, selector plan_path_selector with k for the counted ones; transitions a list of
 * plan_path_transition, accepting a list of integer states; bindings a list of integers, the output columns the
 * transitions fill: each the list of the elements its transitions took, in path order, or with PLAN_PATH_BIND_ONE the
 * last of them, or with PLAN_PATH_BIND_POS the positions of the steps that took them (the number of steps before
 * each); predicate 0 or a test of each path reaching an accepting state, over the output row (input, to_col,
 * path_col, bindings), so that only the paths it keeps count for the selector; bound_rels a list of integer columns,
 * the relationships of uniq_scope bound below. Over quads, as in Scan:
 * graph_expr, an expression over the input row, keeps the walk to quads whose g equals it; when it is 0, dataset is a
 * list of graph-name expressions (FROM, FROM NAMED, USING), and both 0 is the default graph. The node reads (GRAPH, id)
 * of each graph it may walk, (GRAPH, ANY) when that set is not known at compile time. */
struct plan_path_search {
    uint32_t from_col;
    uint32_t to_col;
    uint32_t path_col;
    uint32_t uniq_scope;
    uint8_t mode;
    uint8_t selector;
    uint8_t flags;
    uint8_t pad;
    uint32_t start_state;
    uint64_t k;
    uint64_t graph;
    plan_ref transitions;
    plan_ref accepting;
    plan_ref bindings;
    plan_ref bound_rels;
    plan_ref graph_expr;
    plan_ref dataset;
    plan_ref predicate;
    uint64_t min_hops, max_hops; /* a single repeated relationship, zero maximum means unrestricted */
};
#define PLAN_PATH_BIND_ONE (1ull << 32)
#define PLAN_PATH_BIND_POS (1ull << 33)

/* Filter. */
struct plan_filter {
    plan_ref predicate;
};

/* Project: items, one expression per output column; the input columns pass through first when keep_input is 1. */
struct plan_project {
    plan_ref items;
    uint8_t keep_input;
    uint8_t pad[7];
};

/* Unwind: each element of list goes to out_col; PLAN_PARAM_OPTIONAL keeps a row with null for an empty list. */
struct plan_unwind {
    plan_ref list;
    uint32_t out_col;
    uint8_t flags;
    uint8_t pad[3];
};

/* Limit: skip and limit expressions (0 for none); ties keeps rows equal on the input order to the last one. */
struct plan_limit {
    plan_ref skip;
    plan_ref limit;
    uint8_t ties;
    uint8_t pad[7];
};

/* Distinct: the key expressions; 0 keys the whole row. */
struct plan_distinct {
    plan_ref keys;
};

/* Sort and TopK: a list of plan_sort_key and the limit expression (PLAN_NODE_SORT_LIMIT); unique and combine are node
 * flags. Under PLAN_NODE_SORT_COMBINE, combine is the plan_aggregate of the AggFanout below: rows with equal keys are
 * one record whose state column the aggregate's fixed items merge. */
struct plan_sort {
    plan_ref keys;
    plan_ref limit;
    plan_ref combine;
};

/* An aggregate call: func is the registry id; order_by a list of plan_sort_key; filter an expression; empty_result a
 * plan_empty_result, the value of the row an empty input gives (also in Apply's empty-aggregate rows). FUNCTION, the
 * zero default, takes the function's own exec_agg_vtab.empty, or null when it has none. */
enum plan_empty_result : uint8_t {
    PLAN_EMPTY_FUNCTION = 0,
    PLAN_EMPTY_NULL,
    PLAN_EMPTY_INT_ZERO,
    PLAN_EMPTY_FLOAT_ZERO,
    PLAN_EMPTY_STRING,
    PLAN_EMPTY_LIST,
    PLAN_EMPTY_UNBOUND
};
struct plan_agg_item {
    uint32_t func;
    uint8_t distinct;
    uint8_t error_rule;
    uint8_t empty_result;
    uint8_t pad;
    plan_ref args;
    plan_ref order_by;
    plan_ref filter;
};

/* Aggregate: group keys (expressions) then one output column per plan_agg_item of functions. */
struct plan_aggregate {
    plan_ref keys;
    plan_ref functions;
};
/* AggFanout takes the plan_aggregate of the Aggregate it feeds, through a Sort with PLAN_NODE_SORT_COMBINE whose keys
 * are the columns before STATE in column order, and an Aggregate over such a Sort reads this layout. An item is fixed
 * when it has no DISTINCT and no ORDER BY, its function has a merge, and its state fits beside the fixed items before
 * it in EXEC_FANOUT_STATE_MAX (4,080 bytes); any other item is collected. Each input row gives one fixed row and one
 * row per collected item that passes its filter. Its columns are the k group keys, then from column k: ORDINAL, the
 * item's index in functions, or the item count in a fixed row; ORDER, the item's order_by values as one sort key
 * (bytes), empty without; VALUE, the argument (a list for several), null in a fixed row; IDENTITY, the input row's
 * sequence number, 0 in a fixed row, so the fixed rows of one group share a key and combine; STATE, the fixed items'
 * packed states (bytes, possibly empty, or a temp large value above 1,000 bytes), null in a collecting row; a
 * HashAggregate's row follows them with the value of each choosing item (exec_agg_chooses), which the Aggregate steps. */
enum : uint32_t {
    PLAN_FANOUT_ORDINAL,
    PLAN_FANOUT_ORDER,
    PLAN_FANOUT_VALUE,
    PLAN_FANOUT_IDENTITY,
    PLAN_FANOUT_STATE,
    PLAN_FANOUT_COLUMNS
};

/* Window: partition expressions, a list of plan_sort_key, and the plan_agg_item list, one output column each. */
struct plan_window {
    plan_ref partition;
    plan_ref order;
    plan_ref functions;
};

enum plan_missing_rule : uint8_t { PLAN_NULL_NEVER_EQUAL = 1, PLAN_SQL_NOT_DISTINCT, PLAN_UNBOUND_COMPATIBLE };

/* Join (kind in plan_node.join_kind): equal left_keys and right_keys (expression lists of one length), then
 * predicate; mark_col takes the MARK or COUNT output. With count set, by opt alone on an inner HashJoin, the pairs are
 * only counted: the node has one more column after the pair's, an integer, and its rows hold null pair columns and sum
 * in that column to the number of pairs, which the Aggregate above adds up. */
struct plan_join {
    plan_ref left_keys;
    plan_ref right_keys;
    plan_ref predicate;
    uint32_t mark_col;
    uint8_t missing_rule;
    uint8_t count;
    uint8_t pad[2];
};

/* Apply (kind in plan_node.join_kind; OPTIONAL is LEFT): arguments a list of integers, the outer columns the inner
 * Argument receives; mark_col as Join. */
struct plan_apply {
    plan_ref arguments;
    uint32_t mark_col;
    uint8_t pad[4];
};

/* Union, Intersect, Except, Minus (all unless PLAN_NODE_DISTINCT): by_name is plan_union_columns; columns a list per
 * child of integer lists mapping each output column to the child's column or PLAN_COL_NONE; Minus keys on keys, the
 * shared columns as integers. A Union with keys lists per child the first output column its map covers: output column
 * start + j is the child's column map[j] and the others are unbound, so many narrow branches side by side take their
 * total width, not width times branches. */
struct plan_set_op {
    plan_ref columns;
    plan_ref keys;
    uint8_t by_name;
    uint8_t pad[7];
};

/* Repeat: the body is child 1; until, emit and times are expressions; flags say whether until and emit test before the
 * body, and PLAN_REPEAT_TIMES_FIRST whether times tests before each pass, the first included (times(n) before repeat()
 * runs no pass when n is 0; repeat().times(n) runs one pass then). */
enum : uint8_t {
    PLAN_REPEAT_UNTIL_FIRST = 1,
    PLAN_REPEAT_EMIT_FIRST = 2,
    PLAN_REPEAT_TIMES_FIRST = 4,
    PLAN_REPEAT_FIRST_RESULT = 8
};
struct plan_repeat {
    plan_ref until;
    plan_ref emit;
    plan_ref times;
    uint8_t flags;
    uint8_t pad[7];
};

/* SideEffect: the named collection (name record) gets the value of expr per row. */
struct plan_side_effect {
    plan_ref name;
    plan_ref expr;
    uint8_t keep_null; /* ProductiveByStrategy: a by() with no value adds null, else adds nothing */
};

/* UniqueRels: no two of columns (a list of integers) hold the same relationship within scope. */
struct plan_unique_rels {
    plan_ref columns;
    uint32_t scope;
    uint8_t pad[4];
};

/* One element a Create or Merge makes: a node with labels (a list of LABEL expressions) and properties (a MAP
 * expression), or a relationship of one type from from_col to to_col; out_col takes it. */
struct plan_create_item {
    uint8_t element;
    uint8_t direction;
    uint8_t pad[2];
    uint32_t out_col;
    uint32_t from_col;
    uint32_t to_col;
    plan_ref labels;
    plan_ref properties;
};

/* One SET or REMOVE item on the element in target_col: a property (key, or PLAN_ID_ANY with name the name record, or
 * PLAN_ID_ANY with key_expr the expression whose string value names it per row), all properties (REPLACE or MERGE with
 * a map), or a label. */
enum plan_write_op : uint8_t {
    PLAN_WRITE_PROPERTY = 1,
    PLAN_WRITE_PROPS_REPLACE,
    PLAN_WRITE_PROPS_MERGE,
    PLAN_WRITE_LABEL
};
enum : uint8_t { PLAN_PROP_SINGLE, PLAN_PROP_LIST, PLAN_PROP_SET, PLAN_PROP_META };
struct plan_write_item {
    uint8_t op;
    uint8_t cardinality;
    uint8_t pad[2];
    uint32_t target_col;
    uint64_t key;
    plan_ref name;
    plan_ref value;
    plan_ref key_expr;
};

/* graph in the write records is the statement's bound graph, where every created node and relationship goes.
 * Create: a list of plan_create_item. SetProperty, SetLabels, RemoveProperty, RemoveLabels: a list of
 * plan_write_item. */
struct plan_writes {
    plan_ref items;
    uint64_t graph;
};

/* Delete: the target expressions; detach deletes a node's relationships too. */
struct plan_delete {
    plan_ref targets;
    uint64_t graph;
    uint8_t detach;
    uint8_t pad[7];
};

/* Merge: pattern, a list of plan_create_item (a path merge creates several elements, a single-element merge is a
 * one-item list), matched by child 0 and created when no row matches; on_create and on_match lists of
 * plan_write_item. Under PLAN_MERGE_MARK, Merge also writes created_col: true on a row it created, false on a matched
 * one. */
enum : uint8_t { PLAN_MERGE_MARK = 1 };
struct plan_merge {
    plan_ref pattern;
    plan_ref on_create;
    plan_ref on_match;
    uint64_t graph;
    uint32_t created_col;
    uint8_t flags;
    uint8_t pad[3];
};

/* UpdateQuads: lists of plan_quad templates, written to graph, the statement's bound graph as in Scan. ConstructGraph
 * uses insert_template alone. */
struct plan_update_quads {
    plan_ref delete_template;
    plan_ref insert_template;
    uint64_t graph;
};

/* Load: a document from source (an expression) in format. CSV options are the header and delimiter expressions. */
struct plan_load {
    plan_ref source;
    plan_ref options;
    uint64_t graph;
    uint8_t format;
    uint8_t pad[7];
};

/* CopyFrom: a leaf that loads the items, a list of plan_copy_item, into graph; options a MAP expression or 0. */
struct plan_copy_from {
    plan_ref items;   /* list of plan_copy_item */
    plan_ref options; /* MAP expression or 0 */
    uint64_t graph;   /* as plan_load.graph */
    plan_ref reject;  /* OPTIONS' reject, kept out of the map: a path or a parameter bound to a host sink; 0 for none */
};

/* FileWrite and ParquetWrite: the query's columns 0 to n - 1, named by names (n name records), to target, an
 * expression: a path or a parameter bound to a host sink; options a MAP expression or 0. The query is the child, or
 * for ParquetWrite the child of the ParquetTranspose under its Sort. Its one output row is the rows written. graph is
 * 1 for COPY GRAPH to CSV or GraphML, whose query gives rows (kind, a, b, c, d, e): the property keys (0, 1 for nodes
 * or 2 for relationships, key, null, null, a value), sorted and distinct; then the nodes (1, id, labels, null, null,
 * properties); then the relationships (2, id, type, start id, end id, properties). relationships is a CSV pair's second
 * target, like target, else 0. */
struct plan_file_write {
    plan_ref target;
    plan_ref options;
    plan_ref names;
    plan_ref relationships;
    uint8_t graph;
    uint8_t pad[7];
};

/* One source of a CopyFrom: names, a list of name constants (labels, or the relationship type); source an expression;
 * options a MAP expression or 0. */
struct plan_copy_item {
    plan_ref names;
    plan_ref source;
    plan_ref options;
};

/* Catalog: op and its argument expressions. CHECK_GRAPH takes [target, silent], writes nothing and fails as DROP_GRAPH
 * does on a missing graph unless silent is true; it reads (GRAPH, id) of the target when that is known at compile time,
 * else (CATALOG, ANY) and (GRAPH, ANY). */
enum plan_catalog_op : uint16_t {
    PLAN_CATALOG_CREATE_INDEX = 1,
    PLAN_CATALOG_DROP_INDEX,
    PLAN_CATALOG_CREATE_CONSTRAINT,
    PLAN_CATALOG_DROP_CONSTRAINT,
    PLAN_CATALOG_CREATE_GRAPH,
    PLAN_CATALOG_DROP_GRAPH,
    PLAN_CATALOG_CLEAR_GRAPH,
    PLAN_CATALOG_GRAPHQL_SCHEMA,
    PLAN_CATALOG_SHOW,
    PLAN_CATALOG_CHECK_GRAPH,
    PLAN_CATALOG_CREATE_PROPERTY_GRAPH,
    PLAN_CATALOG_DROP_PROPERTY_GRAPH
};
/* CREATE_PROPERTY_GRAPH takes [name, PLAN_GRAPH_* how, like]: a new empty LPG graph of that name, like a name (a
 * graph that must exist) or null; DROP_PROPERTY_GRAPH takes [name, if_exists]. The default graph is never dropped. */
enum : uint8_t { PLAN_GRAPH_NEW = 0, PLAN_GRAPH_IF_NOT_EXISTS, PLAN_GRAPH_OR_REPLACE };
struct plan_catalog {
    plan_ref args;
    uint16_t op;
    uint8_t pad[6];
};
/* CREATE_INDEX and CREATE_CONSTRAINT take [name, label or type, kind, element, if_not_exists, property...], names as
 * strings, and a full-text or vector index then its OPTIONS map or null; DROP_INDEX and DROP_CONSTRAINT take [name,
 * if_exists]. kind and element are 06-model.md's descriptor codes.
 */
enum : uint8_t { PLAN_SCHEMA_VALUE = 1, PLAN_SCHEMA_FULLTEXT, PLAN_SCHEMA_VECTOR };
enum : uint8_t { PLAN_SCHEMA_UNIQUE = 1, PLAN_SCHEMA_NOT_NULL, PLAN_SCHEMA_KEY };
enum : uint8_t { PLAN_SCHEMA_NODE = 1, PLAN_SCHEMA_REL };

/* Result: the output columns (integers) and their names (name records). Without a column it returns no row, unless
 * empty_rows is 1: a SPARQL SELECT of no variable returns its solutions as rows of no column. bulk is 0, or a list
 * of one input column that holds a count of 1 or more: the row is returned that many times. */
struct plan_result {
    plan_ref columns;
    plan_ref names;
    uint64_t empty_rows;
    plan_ref bulk;
};

/* ConstructTree: fields, a list of plan_tree_field; a field with children is an object or a list of objects. condition
 * is a plan_expr (0 for none); the field is kept when it is true. item_key is a list of input column numbers, the
 * identity of one item of an object or list field: consecutive rows whose item_key columns hold the same values are
 * one item, and a row whose item_key columns are all null or unbound has none. 0 for a scalar field. */
struct plan_tree_field {
    plan_ref name;
    plan_ref value;
    plan_ref children;
    uint32_t flags; /* plan_tree_field_flag */
    uint8_t pad[4];
    plan_ref condition;
    plan_ref item_key;
};
/* PER_ROW: the key is left out of an object when its value is unbound in that row (a type-conditioned field of an
 * interface or union). NULL_ON_UNBOUND: a LIST field whose value is unbound in its parent's row is null, not []. ID: a
 * scalar read as an ID, written as a JSON string. ITEM_NON_NULL: a LIST field whose item that fails makes the whole
 * list null. */
enum plan_tree_field_flag : uint32_t {
    PLAN_TREE_FIELD_LIST = 1,
    PLAN_TREE_FIELD_NON_NULL = 2,
    PLAN_TREE_FIELD_NULL_ON_UNBOUND = 4,
    PLAN_TREE_FIELD_ID = 8,
    PLAN_TREE_FIELD_PER_ROW = 16,
    PLAN_TREE_FIELD_ITEM_NON_NULL = 32
};
struct plan_construct_tree {
    plan_ref fields;
};

/* The fixed part; children and output columns (plan_column) are arena lists, params the operator's parameter record
 * below (0 for none). Allocations are zeroed. */
struct plan_node {
    uint16_t op;
    uint8_t row_order;
    uint8_t null_target;
    uint8_t join_kind;
    uint8_t eager_reason;
    uint8_t flags;
    uint8_t pad;
    uint32_t child_count;
    uint32_t pad2;
    plan_ref children;
    plan_ref params;
    plan_ref columns;
    plan_ref physical; /* the optimizer's record; 0 before planning */
    struct plan_effects reads;
    struct plan_effects writes;
};
static_assert(sizeof(struct plan_node) == 128);

/* Estimated rows with their bounds; every value finite and in [0, 1e300]. */
struct plan_card {
    double est, lower, upper;
};

/* plan_physical.stats_used: where the estimate came from. */
enum : uint8_t { PLAN_STATS_EXACT = 1, PLAN_STATS_HIST = 2, PLAN_STATS_DEFAULT = 4 };

/* The optimizer's record of a physical node, named by plan_node.physical. access_path names a plan_access_path, order
 * an arena list of the provided sort keys, alternatives the run-time alternatives (empty in version 1), recorded (at
 * the root) the list of plan_stat_record the plan was costed with. */
struct plan_physical {
    struct plan_card card;
    double pages;
    double temp_bytes;
    uint16_t min_slabs; /* overrides of the operator's exec_op_decl; 0 keeps the declared value */
    uint16_t want_slabs;
    uint8_t stats_used;
    uint8_t pad[3];
    plan_ref access_path;
    plan_ref order;
    plan_ref alternatives;
    plan_ref recorded;
};

/* A range of a keyspace, or of an index when index is not 0; lo and hi name key bounds, predicates a list of bt_pred.
 */
struct plan_access_path {
    uint32_t keyspace;
    uint32_t pad;
    uint64_t index;
    plan_ref lo;
    plan_ref hi;
    plan_ref predicates;
};

/* A count the plan was costed with; name is the name record of a name unknown at compile time, else 0. */
struct plan_stat_record {
    uint8_t stat;
    uint8_t pad[7];
    uint64_t subject;
    uint64_t value;
    plan_ref name;
    uint64_t pad2;
};
static_assert(sizeof(struct plan_stat_record) == 40);

/* One EXPLAIN row: 96 bytes of fixed fields, then slices valid during the emit call. The estimates are zero before the
 * optimizer ran. */
struct plan_explain_row {
    uint64_t id;     /* preorder position */
    uint64_t parent; /* UINT64_MAX at the root */
    struct plan_card card;
    double pages;
    double temp_bytes;
    uint64_t grant_bytes;
    uint32_t depth;
    uint32_t stage; /* UINT32_MAX without a stage list */
    uint32_t min_slabs;
    uint16_t op;
    uint8_t stats_used;
    uint8_t eager_reason;
    uint8_t row_order, null_target, join_kind, pad;
    uint32_t reads;  /* entries in the read set */
    uint32_t writes; /* entries in the write set */
    cn_slice op_name;
    cn_slice eager_text;
    plan_ref node; /* the row's plan node, which PROFILE's counts name */
};
static_assert(offsetof(struct plan_explain_row, op_name) == 96);

cn_status plan_arena_open(struct plan_arena *, struct run_ctx *); /* takes no page until the first alloc */
void plan_arena_close(struct plan_arena *); /* frees every extent; safe zeroed or failed; never writes the error */
cn_status plan_arena_alloc(struct plan_arena *, uint32_t bytes,
                           plan_ref *out); /* 1 to PLAN_OBJECT_MAX, 8-aligned, zeroed, never across a page */
cn_status plan_arena_pin(struct plan_arena *, plan_ref,
                         void **out); /* valid until unpinned; at most PLAN_PIN_MAX at once */
void plan_arena_unpin(struct plan_arena *, plan_ref);
/* Borrow immutable pages from an unpinned arena. Release only the reader's pins, never its extents. */
void plan_arena_reader(struct plan_arena *reader, const struct plan_arena *arena, struct run_ctx *ctx);
void plan_arena_unpin_all(struct plan_arena *); /* at every turn end and after CN_ERR_NO_FRAME */

/* An arena's content for a caller that keeps a plan: what the arena knows beside its data pages, and the pages'
 * object bytes, PLAN_IMAGE_PAGE each. A new arena given the pages in order and then the image holds the same
 * objects at the same references. */
enum : uint32_t { PLAN_IMAGE_PAGE = 4096 - 32 - 8 };
struct plan_arena_image {
    uint64_t pages;
    uint64_t readonly_root;
    plan_ref sem;
    uint32_t offset;
    uint8_t readonly;
    uint8_t pad[3];
};
void plan_arena_image_get(const struct plan_arena *, struct plan_arena_image *out);
cn_status plan_arena_page_save(struct plan_arena *, uint64_t index, uint8_t *out);
cn_status plan_arena_page_load(struct plan_arena *, const uint8_t *bytes); /* appends the arena's next page */
void plan_arena_image_set(struct plan_arena *, const struct plan_arena_image *image);
cn_status plan_list_set(struct plan_arena *arena, plan_ref list, uint64_t index, plan_ref item);
cn_status plan_list_append(struct plan_arena *, plan_ref *list,
                           plan_ref item); /* chained blocks of references, any length */
cn_status plan_list_get(struct plan_arena *, plan_ref list, uint64_t index, plan_ref *out);
/* A new list of the first n items of list, n at most its count, copied a block at a time; 0 when n is 0. */
cn_status plan_list_copy(struct plan_arena *, plan_ref list, uint64_t n, plan_ref *out);
cn_status plan_node_new(struct plan_arena *, uint16_t oper, plan_ref *out);
cn_status plan_node_child_add(struct plan_arena *, plan_ref parent, plan_ref child);
cn_status plan_node_pin(struct plan_arena *, plan_ref, struct plan_node **out);
void plan_node_unpin(struct plan_arena *, plan_ref);
cn_status plan_place_eager(struct plan_arena *, plan_ref root);
cn_status plan_validate(struct plan_arena *, plan_ref root, struct base_error *err);
bool plan_readonly(struct plan_arena *, plan_ref root); /* invariant 4; never fails: computed by plan_validate */
cn_status plan_explain(struct plan_arena *, plan_ref root, plan_ref stage_list,
                       cn_status (*emit)(void *ctx, const struct plan_explain_row *), void *ctx);

/* Errors of every arena call: CN_ERR_TEMP_FULL, CN_ERR_CORRUPT_TEMP (a page of another type or arena), the I/O errors
 * and a lost temp page's status, CN_ERR_NO_FRAME (unpin all, retry from references), CN_ERR_CANCELLED. A failed call
 * leaves the arena as it was. plan_list_get: CN_ERR_ARGUMENT past the end. */

/* The plan's semantics flags, one per arena; plan_sem_get gives zeroes before the first set. */
cn_status plan_sem_set(struct plan_arena *, const struct plan_sem *sem);
cn_status plan_sem_get(struct plan_arena *, struct plan_sem *out);

/* Adds an entry to a node's read (write = false) or write set. */
cn_status plan_effect_add(struct plan_arena *, plan_ref ref, bool write, uint8_t kind, uint64_t id);
/* An effect set: its entry count, entry idx (inline ones first), whether two entries intersect (wildcards included),
 * and whether reader's read set meets writer's write set. */
cn_status plan_effect_count(struct plan_arena *, const struct plan_effects *set, uint64_t *count);
cn_status plan_effect_at(struct plan_arena *, const struct plan_effects *set, uint64_t idx, struct plan_effect *out);
bool plan_effects_meet(const struct plan_effect *lhs, const struct plan_effect *rhs);
cn_status plan_conflict(struct plan_arena *, const struct plan_node *reader, const struct plan_node *writer, bool *out);
/* The number of items of a list; 0 for list 0. */
cn_status plan_list_count(struct plan_arena *, plan_ref list, uint64_t *count);

#endif
