# Shared plan and semantics flags

## Responsibilities

- Define the one typed logical algebra that every language compiles into, and the flags that state each rule on which languages differ.
- Define effects, so that one generic pass places Eager barriers.
- Define the physical plan that the executor executes, and the form in which `EXPLAIN` and `PROFILE` print it.

No front end produces text of another language. No executor code tests which language a plan came from: it reads flags.

## Types

`plan_type` is 16 bytes: a 32-bit mask of value tags, flags (nullable and, for SPARQL, may be unbound), and for a list the `plan_ref` of its element type (0 = `ANY`). A list's element type is thus known at any depth without a fixed limit (Quantifier1[15]: `none(x IN ['Clara'] WHERE x % 2 = 0)` is a compile-time `InvalidArgumentType`). The binder infers a type for every expression, and `ANY` is the full set. Compile-time type errors are decided on these sets (15-opencypher.md lists the phase per error).

## Logical operators

| Group | Operator | Parameters that change results |
|---|---|---|
| Sources | `Argument` (one row, or the outer row of an `Apply`), `Values`, `Scan(keyspace, range, predicate)`, `Seek(keyspace, keys)`, `ProcedureCall(signature, mode)` | `Scan` access path is physical; logically it names an element set: nodes of label expression `L`, relationships of types `T`, quads of pattern `P` in dataset `D` |
| Graph | `Expand(from, direction, types, to?, rel)`, `PathSearch(from, automaton, mode, selector, to?, bindings)` | `mode` ∈ {`WALK`, `TRAIL`, `SIMPLE`, `ACYCLIC`}; `selector` ∈ {`ALL`, `ANY k`, `ANY SHORTEST`, `ALL SHORTEST`, `SHORTEST k`, `SHORTEST k GROUP`, `REACHABLE`}; `uniq_scope` id |
| Rows | `Filter`, `Project`, `Unwind`, `Limit(skip, limit)`, `Distinct`, `Sort(keys, nulls)`, `TopK` | `cmp_mode`; `nulls` ∈ {first, last} per key and direction, always explicit |
| Combining | `Join(kind, predicate)`, `Apply(kind)`, `Union(all)`, `Minus` | a `Join`'s `kind` ∈ {inner, left, cross}, an `Apply`'s also semi and mark; `missing_rule` ∈ {`NULL_NEVER_EQUAL`, `UNBOUND_COMPATIBLE`}; the left and right keys are expressions over the pair row, the left columns then the right ones |
| Grouping | `Aggregate(keys, functions)` | `cmp_mode` for keys; per function: `distinct`; built-in or host aggregate (fixed-state or collecting, 20-c-api.md) |
| Control | `Eager`, `Repeat(body, until, emit, times)`, `SideEffect(name)`, `Barrier` | |
| Uniqueness | `UniqueRels(scope, columns)` | Placed by the binder for each `TRAIL` scope spanning several pattern parts |
| Writes | `Create`, `SetProperty`, `SetLabels`, `RemoveProperty`, `RemoveLabels`, `Delete(detach)`, `Merge(pattern, on_create, on_match)`, `UpdateQuads(delete_template, insert_template, graph)`, `Load`, `CopyFrom`, `Catalog(op)` | `row_order` ∈ {`SEQUENCE`, `ANY`}; `null_target` ∈ {`IGNORE`, `ERROR`}; `Merge` in openCypher has `null_target = ERROR`: a null property value in its pattern fails at runtime with the detail that maps to `SemanticError` `MergeReadOwnWrites` (Merge1[17], Merge5[29]); `Create` has `IGNORE` |
| Output | `Result(columns)`, `ConstructGraph(template)`, `ConstructTree(shape)`, `Explain`, `Profile` | |

A pipeline with an operator that specifies `row_order = SEQUENCE` is executed as one instance and `exec_stage_plan` adds no parallel instance.

Template instantiation, in `UpdateQuads` and `ConstructGraph`: each solution gets a fresh blank-node mapping, shared only by the references inside that one template instance. `INSERT { _:b :p ?x } WHERE { VALUES ?x { 1 2 } }` therefore creates two blank nodes, as SPARQL 1.1 Update requires. Labels written in `INSERT DATA` and in a loaded document keep the document scope of 06-model.md.

`Expand` and `PathSearch` produce no row for an input row whose `from`, or bound `to`, is null (Match7[10,21,26,27]).

A request of several operations (SPARQL Update operations separated by `;`, GraphQL mutation fields) is one plan whose root is a `Union(all)` with `PLAN_NODE_ORDERED_BRANCHES`, with one branch per operation in text order. Eager rule 5 makes each branch see the writes of earlier ones. The request is one statement of one transaction, so a failing operation leaves nothing.

Row scan, quad scan and label scan are one `Scan`, and a label scan reads `KS_LABEL` (06-model.md). A cycle of `Expand`s stays a cycle of `Expand`s in the logical plan, and the optimizer may bind a node of it with the physical `MultiwayExpand` (14-optimizer.md). Property access is an expression (`Prop(element, key)`), which the optimizer turns into a `Seek` or a joined column scan.

## Semantics flags

Each plan has a `plan_sem` block that the front end sets: the rows named in code below. The operators read those flags from it. The other rows are rules that the front end lowers into the operators it makes and their parameters.

| Rule | Values | openCypher | GQL | Gremlin | SPARQL | GraphQL |
|---|---|---|---|---|---|---|
| `cmp_mode` | 06-model.md modes | `CMP_CYPHER` | `CMP_CYPHER` | `CMP_GREMLIN` | term or value mode per operator | by scalar type |
| `result_kind` | bag, set, tree | bag | bag | bag with bulk counts | bag; set for `CONSTRUCT` and path endpoints | tree |
| Path mode by default | | `TRAIL` per `MATCH` | explicit; `TRAIL` when none is written | `WALK` | `REACHABLE` for `*`, `+` and `?` | none |
| `missing` | null, unbound, absent | null | null | null or no traverser | unbound | null with propagation |
| Value of a wrong type | error at compile, error at runtime, null, false, error value | per operator table of 15-opencypher.md | GQLSTATUS | false for comparisons | error value | field error |
| Null order | first, last | last ascending | last ascending | Gremlin total order | SPARQL order | by extension argument |
| `int_overflow` | error, promote | error | error | promote to big integer | promote to an `xsd:integer` RDF literal | error |
| `div_zero` | error, null, special | error for integers; IEEE for floats | error for integers; IEEE for floats | error | error value | error |
| Clock | statement, transaction, realtime | per function | per function | realtime | statement (`NOW()`) | statement |
| Write visibility | clause, statement | clause (Eager) | clause | step with barriers | request: `WHERE` once into a rewindable spool, then a delete pass, then an insert pass | field order |
| Error scope | statement, field | statement | statement | statement | request | field with null propagation |
| Union columns | by name must match, pad unbound | must match | must match | — | pad with unbound | — |
| Merge | row-by-row sees own writes | yes | — | `mergeV`/`mergeE` options | — | — |
| Aggregate over no row | per function | `sum`→0, `avg`→null, `min`/`max`→null, `count`→0, `collect`→`[]`, `stDev`/`stDevP`→0.0, `percentileDisc`/`percentileCont`→null | as openCypher | per step | `COUNT`→0, `SUM`,`AVG`→0, `GROUP_CONCAT`→`""`; `MIN`,`MAX`,`SAMPLE`→error value (the variable stays unbound) | — |

Runtime checks raise an engine detail code (`enum exec_detail`, exec.h), never a language name. Its values are appended and never reused, and the host reads it with `cn_error_detail`. Each front end supplies a static table of `struct lang_error_map` sorted by detail, from detail code to error code and language detail, which the API applies to the statement's error. ReturnSkipLimit1's `SyntaxError` at runtime for a negative `LIMIT` parameter thus needs no operator to know the language.

The GQL column takes openCypher's semantics where openGQL's public material does not settle a flag. Each such reading is listed in 16-languages.md.

The values of the `plan_sem` fields, and of a `PathSearch`'s mode and selector (`src/plan/plan.h`).

```c
enum plan_missing : uint8_t { PLAN_MISSING_NULL = 1, PLAN_MISSING_UNBOUND, PLAN_MISSING_NO_ROW };
enum plan_result_kind : uint8_t { PLAN_RESULT_BAG = 1, PLAN_RESULT_BAG_BULK, PLAN_RESULT_SET, PLAN_RESULT_TREE };
enum plan_path_mode : uint8_t { PLAN_PATH_NONE = 0, PLAN_PATH_WALK, PLAN_PATH_TRAIL, PLAN_PATH_SIMPLE, PLAN_PATH_ACYCLIC };
enum plan_path_selector : uint8_t {
    PLAN_SELECT_ALL = 1, PLAN_SELECT_ANY_K, PLAN_SELECT_ANY_SHORTEST, PLAN_SELECT_ALL_SHORTEST, PLAN_SELECT_SHORTEST_K,
    PLAN_SELECT_SHORTEST_K_GROUP, PLAN_SELECT_REACHABLE
};
enum plan_int_overflow : uint8_t { PLAN_OVERFLOW_ERROR = 1, PLAN_OVERFLOW_PROMOTE };
/* Integer division by zero, then float division by zero. */
enum plan_div_zero : uint8_t { PLAN_DIV_ERROR_IEEE = 1, PLAN_DIV_ERROR, PLAN_DIV_ERROR_VALUE };
```

## Effects and Eager

Every operator is declared with `plan_effects`. These are the sets of things read and written, each being a set of `(kind, id)` where kinds are `LABEL`, `TYPE`, `PROP_KEY`, `NODE_EXISTENCE`, `REL_EXISTENCE`, `GRAPH`, `CATALOG`, `INDEX`, `FILE` (a file that a statement writes) and `ANY`. A procedure that has no read-only flag is declared to write `ANY`. A procedure that reads (`FUNC_FX_READS`) reads `ANY`: a search of 18-search.md, for example, names its index only at run time. The optimizer adds `(INDEX, id)` to a write of a property that index `id` covers, and `(INDEX, ANY)` to a write whose key is known only at run time, which serves the Eager pass alone. It also adds the id of each full-text and vector index of the graph that the write can change (by the property, by the label, or by the creation or deletion of its kind of element); these are the indexes that exec registers with `store_index_register`. Each `Eager` flushes the statement's pending index maintenance with `store_index_flush` (18-search.md), so the reads after it see the writes before it; the flush can return `CN_WAIT`.

One pass over the logical plan, `plan_place_eager`:

1. For each write operator `W` and each operator `R` that runs after `W` in the same statement and whose read set intersects `W`'s write set: `W` must finish for all rows before `R` reads. Insert `Eager` directly after `W` unless one already separates them.
2. For each write operator `W` whose own expressions read what `W` writes, or what a write in the same clause writes, the plan computes those expressions for all rows first (`Project`, then `Eager`, then `W`). The exception is where the language says that the operator sees its own earlier writes (`Merge`, and Cypher `SET` items, which use `row_order = SEQUENCE` and read through).
3. For each read operator `R` before a write `W` in the same pipeline such that `R` could see what `W` wrote for earlier rows (the Halloween problem): insert `Eager` between them. The inner sub-plan of an `Apply` runs interleaved with the chunks of its outer side, so this rule covers the two sides together: when a write of the inner sub-plan can affect a read of the outer side, the `Apply`'s outer input gets an `Eager`. An `Eager` or a blocking operator separates the write from what is above it only up to the edge of its sub-plan, `Repeat` body or `Union` branch, since the next outer row, round or branch writes again; the walk starts afresh there. The one-row `Aggregate` over a `FOREACH` body or a unit subquery is such an operator.
4. A `Limit`, `Filter` or `Aggregate` above a write never truncates the write: the write is below an `Eager` that consumes all its input.
5. `Union` branches run in order when any branch writes, and a later branch sees the writes of earlier ones.
6. Writes whose key sets are statically disjoint from every later read need no barrier. Unknown effects conflict with everything.

`EXPLAIN` prints the reason for each `Eager`.

## Physical plan

The physical plan is a tree of the operators of 10-operators.md with chosen access paths, sort orders, join sides, estimated rows, bytes and pages, and declared minimums. Stage cuts are not part of it: `exec_stage_plan` derives them from the plan and a grant. A plan never holds parameter values. Plan nodes live in the paged compile arena and refer to each other by 64-bit arena references. Inside the inner sub-plan of an `Apply`, every `Sort`, `Distinct` and `Aggregate` has the outer-row id as its leading key (and grouping column), so the inner output stays in outer-row order and `Apply` merges it chunk by chunk (10-operators.md); a rewrite that drops that key is invalid. When such an inner `Aggregate` is grouped only by outer-row id, `Apply` emits its row over no input for each outer row with no inner row (10-operators.md), so decorrelation never loses an outer row or turns a count of 0 into null. An inner sub-plan holding any operator without that contract (`Limit`, `Skip`, `TopK`, `Join`, an algorithm call, a nested `Apply`) is marked one outer row per chunk, so its counts reset at each parent. Every operator that needs ordered input (`Join`, `Minus`, an `Aggregate` with a collecting or distinct aggregate or with unordered input) receives it from an explicit `Sort` or from an input that provides the order; `exec` never sorts inside another operator.

## EXPLAIN and PROFILE

- `EXPLAIN` runs nothing and has no side effect. It outputs one row per operator of the optimized plan the execution would run, a kept plan included, with the columns id, parent, operator, rows, pages, temp_bytes (the three estimates), min_slabs (0 when the operator's declared value stands), eager (the reason for an `Eager`), stage, grant_bytes and detail.
- The stage numbers are a dry run of `exec_stage_plan` for one grant: the statement option `CN_STMT_EXPLAIN_GRANT_BYTES` if set, else the grant that admission would give at that moment (01-memory.md), at least the 19-slab minimum. grant_bytes shows it in the first row and is null in the others. The same statement run with that grant has that stage list. The stage list never changes the rows.
- `PROFILE` runs the statement to its end, writes included, and drops its rows as they come. It returns the first eight `EXPLAIN` columns, then rows_in, rows_out, turns, cpu_ns (the time inside the operator's calls, read from the monotonic clock around each call, one pair of reads per batch), io_wait_ns, temp_written, temp_read, stage and detail.
- Both exist for every language as a statement prefix handled by the API (`cn_prepare` flag `CN_EXPLAIN` or `CN_PROFILE`) and, for openCypher, as a leading keyword. Both return an ordinary result (columns) and a stable text rendering in the CLI.
- detail is how a procedure says it will run, filled by the ones flagged `FUNC_EXPLAINS` (`exec_proc_explain` calls them with the arguments known before the run): `vector.search_approx` names the approximate index and its nprobe, or the exact scan of a plain index; it is null for other operators. Every operator that ran has its counts, matched to its row by its plan node: one of a sub-plan frame (the inner side of an `Apply`, the right input of a `HashJoin`) has them summed over the frame's runs, and its stage is the one within its frame; an operator that never ran and an `Eager` cut have nulls. io_wait_ns is the part of cpu_ns the operator's turns spent waiting for I/O (`sch_turn_waits` read around each call). A statement that is not profiled reads no clock for its operators (`exec_ctx.profile`). temp_written and temp_read are what the statement's temp byte counters (`base_obs`, charged by buf and tmp to the statement whose turn moved the bytes) gained during the operator's calls.

## Interface

```c
/* plan.h — layer 10. Compile and statement tasks; nodes and every other compile object live in the paged arena. */
typedef uint64_t plan_ref;          /* arena page index × PS + offset in the page (at least FMT_PAGE_HDR_BYTES); 0 = none */
enum : uint32_t { PLAN_PIN_MAX = 8, PLAN_OBJECT_MAX = 4056 };
struct plan_arena { alignas(8) uint8_t state[256]; };                    /* zeroed is closed */
cn_status plan_arena_open(struct plan_arena *, struct run_ctx *);        /* takes no page until the first alloc */
void      plan_arena_close(struct plan_arena *);                         /* frees every extent; safe zeroed or failed; never writes the error */
cn_status plan_arena_alloc(struct plan_arena *, uint32_t bytes, plan_ref *out); /* 1 to PLAN_OBJECT_MAX, 8-aligned, zeroed, never across a page */
cn_status plan_arena_pin(struct plan_arena *, plan_ref, void **out);     /* valid until unpinned; at most PLAN_PIN_MAX at once */
void      plan_arena_unpin(struct plan_arena *, plan_ref);
cn_status plan_arena_read(struct plan_arena *, plan_ref, void *out, uint32_t bytes);           /* copies of an object, in or out */
cn_status plan_arena_write(struct plan_arena *, plan_ref, const void *src, uint32_t bytes);
cn_status plan_arena_new(struct plan_arena *, const void *src, uint32_t bytes, plan_ref *out); /* alloc and write */
void      plan_arena_unpin_all(struct plan_arena *);                     /* at every turn end and after CN_ERR_NO_FRAME */
cn_status plan_list_append(struct plan_arena *, plan_ref *list, plan_ref item); /* chained blocks of references, any length */
cn_status plan_list_get(struct plan_arena *, plan_ref list, uint64_t index, plan_ref *out);
cn_status plan_node_new(struct plan_arena *, uint16_t op, plan_ref *out);
cn_status plan_node_child_add(struct plan_arena *, plan_ref parent, plan_ref child);
cn_status plan_node_pin(struct plan_arena *, plan_ref, struct plan_node **out);
void      plan_node_unpin(struct plan_arena *, plan_ref);
cn_status plan_place_eager(struct plan_arena *, plan_ref root);
cn_status plan_validate(struct plan_arena *, plan_ref root, struct base_error *e);
bool      plan_readonly(struct plan_arena *, plan_ref root);             /* invariant 4; never fails: computed by plan_validate */
cn_status plan_explain(struct plan_arena *, plan_ref root, plan_ref stage_list,
                       cn_status (*emit)(void *ctx, const struct plan_explain_row *), void *ctx);
```

Each node names its operator's one parameter record in `params`. The records, the expression nodes, the name and column records and every enum are in `src/plan/plan.h`, which is the reference for their fields. A reader of a plan relies on these rules:

- An expression is a tree of 48-byte `plan_expr` nodes that exec compiles into a postfix program. `arg` and `aux` depend on the kind: a constant's value reference and length, a parameter or column index, the function registry id of a `CALL` (from `bind_func_lookup`), a property or label id, or `PLAN_ID_ANY` with the name record when the name is unknown at compile time. `op` holds the comparison (`plan_cmp_op`), arithmetic (`plan_arith_op`), quantifier, comprehension or subquery form. A `MAP`'s children are `PROP` nodes, each with the key id in `arg` and the value as its one child.
- A child reference of 0 is an absent child. It is allowed for a slice's bounds, a comprehension's filter and a list comprehension's mapping. Every walk over expressions passes it by, and a copy keeps it at its position.
- A `SUBQUERY` expression inside a comprehension, quantifier or `reduce` runs inline. `arg` is its sub-plan's child position in the `Project` that holds the expression. `aux` is the number of input columns that its `Argument` receives, followed by one column per child of the expression (the values of the comprehension variables it reads). The sub-plan runs again at each evaluation. A `SUBQUERY` in a `PathSearch`'s `row_predicate` or `predicate` also runs inline, held by that `PathSearch`: `aux` is the input width, and its children are the move's elements (`PLAN_PATH_COL_*`) or the output row's columns. So a `Project` or a `PathSearch` takes one input and then any number of inline sub-plans, and every other operator keeps its fixed number of inputs.
- A constant too large for the arena, such as a SPARQL literal of 10,000 digits, carries `PLAN_EXPR_CONST_LOB` in its flags. `arg` is then the arena object that holds the `lob_loc` itself (the object that a name record with `is_lob` 1 points to in `bytes`, not a name record) of a temp large value counted in the statement's `exec_lobs`. The value is `FMT_TAG_LOB_REF` at that location, whose inner tag gives its type. exec loads it like any temp large value.
- The low 8 bits of `plan_expr.flags` belong to the plan (`PLAN_CASE_UNBOUND_ON_MISS`, `PLAN_EXPR_CONST_LOB`). The top 8 bits, `PLAN_EXPR_FLAGS_FRONTEND`, hold a front end's own lowering markers, which validate, the optimizer and exec all ignore.
- A name record (`plan_name`, 24 bytes) holds a name's length and its bytes object. With `is_lob` 1 (names above 1,000 bytes), the object holds the `lob_loc` of a temp large value counted in the statement's `exec_lobs`. An output column (`plan_column`, 32 bytes) holds its type, group, kind and name record.
- Output columns: `lang_columns` (`src/lang/lang_columns.c`) gives every node of a lowered plan its `columns`, once, in `lang_compile` after the Eager pass; a front end sets none. A row is the input's columns, then the columns the operator adds, at the numbers its record names; the added columns are one group, numbered by the input's width. A column the record names inside the input is bound there and keeps its type. `Scan`, `Expand`, `Create` and `Merge` add node columns typed `NODE` and relationship columns typed `RELATIONSHIP`; a quad `Scan` adds s, p, o and g as values; `PathSearch` adds its end node, its path and one value column per binding, and over quads its end is a term and its path a list; every other added column takes any value. `Project` gives its input (with `keep_input`) then a column per item, and `Aggregate` its keys then a column per function; an item or key that only reads an input column is that column. `Join` and `Apply` give the left columns then the right ones, the left alone for semi, and the left with `mark_col` for mark. `Union` gives a column per entry of its map, named by the first child that has it, or the first child's row without a map; a `Union` with a start per child (`plan_set_op.keys`) maps each child only from its start on, and its row is as wide as the furthest map reaches; `Minus` gives the left row. `Result` gives its chosen columns under their names, `Values` `n_cols` columns, `Load` its input then the document, `ConstructGraph` s, p and o, `ConstructTree` and `Explain` one column, `Catalog` none; the other operators pass their input's row. `Merge` numbers its columns after the outer row, which its output leaves out: the match row, then what the pattern creates past it, then the mark. An `Argument` has the columns its caller passes: an `Apply`'s arguments, a `Repeat` body's input row, and for an inline sub-plan the first `aux` columns of its holder's input then a value per child of its `SUBQUERY`; with no caller it has none. Every column is nullable, and may be unbound when `missing` is `UNBOUND`. A column numbered past columns that nothing fills leaves those in the row as values that stay null. An operator only the optimizer or io makes is `CN_ERR_INTERNAL`. `plan_validate` refuses a plan in which some node has columns and another has none, unless that one may add no column (`Argument`, `Values`, `Project`, `Aggregate`, `Union`, `Result`, `Catalog`, `ProcedureCall`) or stands over an empty row; a plan built by hand with no columns at all validates. An `Eager` takes its input's columns when it is placed. The optimizer keeps columns on every node it makes, reorders them and adds the outer-row id.
- `Expand`'s record `plan_expand` may carry `where`, a predicate over the output row that a relationship must pass to count as a match; only the optimizer sets it (14-optimizer.md), a front end leaves it 0. `far_label`, also the optimizer's, is one `LABEL` the far node must have; `PLAN_PARAM_FAR_CACHE` says the statement writes nothing, so the label may be read once into a bitmap. `PLAN_PARAM_ADJACENCY`, also the optimizer's, on an `Expand` or an `ExpandInto`, lets the operator read its relationships from the statement's adjacency set for its side and types, filled on demand per source (10-operators.md); `adj_after`, set with the flag, is what the operator's ranges may cost, in relationships read in order, before memoizing source ranges. `PLAN_PARAM_COUNT` and `unique`, also the optimizer's alone, make the `Expand` give partial counts (10-operators.md). Column zero counts rows. An optional expansion also counts non-null matches in column one. `count_of` says what is counted: all matches, each scan source with a match once (`PLAN_COUNT_SOURCES`), or the matches of each input row, which the output row then holds before its count (`PLAN_COUNT_PER_ROW`). `PLAN_PARAM_COUNT_PAIR` counts two consecutive expansions of the same directed type from a node scan. The operator collects start ids in a bitmap and emits the count at finish. `PLAN_PARAM_PAIR_SAME_LABEL` requires the same single label on all three nodes. `far_key` identifies the property checked in `where` when `far_tag` selects a boolean neighbour test or string equality between endpoints.
- `MultiwayExpand` takes `plan_multiway_expand`: `ranges` is a list of `plan_expand` whose `to_col` is the node's, and an `ExpandInto` with `PLAN_PARAM_TO_BOUND` above it binds each range's relationship column afterwards. `adj_min_rows` is the first input row that can use shared adjacency arrays. Zero keeps range cursors throughout. A read-only intersection can carry `far_label`, a label required on the output node. `PathSearch`'s `bound_rels` lists the relationship columns of its uniqueness scope that are bound below it; a column may hold one relationship or a list of them (an earlier search's group or path). Over quads `PathSearch` carries a graph like `Scan`: `graph_expr`, an expression over the input row, keeps the walk to quads whose `g` equals it; when it is 0, `dataset` lists the graph names of `FROM`, `FROM NAMED` or `USING`; both 0 is the default graph. Its read set holds `(GRAPH, id)` of each graph it may walk, or `(GRAPH, ANY)` when that set is known only at run time, so Eager rules 1 and 3 order it against writes to those graphs.
- Over quads, `path_col` holds a list that alternates as an LPG path does: the start term, then for each quad taken the list `[s, p, o, g]` as stored, so a step walked backwards keeps the stored order, then the term reached. In the default graph `g` is null.
- A `PathSearch` automaton move (`plan_path_transition`) takes one relationship, or none when its `direction` is 0, so node tests and node bindings sit on moves of their own. `rel_binding` is 1 + the index in `bindings` that takes the relationship, 0 for none; `node_bindings` lists 1 + the indices that take the node after the move. Each entry of `bindings` is an output column holding the list of what its moves took, in path order, or with `PLAN_PATH_BIND_ONE` only the last of them, or with `PLAN_PATH_BIND_POS` the positions of the steps that took them (the number of steps before each), which the search leaves out of the key of a match. `row_predicate` reads only the input row and this move's own elements, at `PLAN_PATH_COL_REL`, `PLAN_PATH_COL_FROM` (the node before it in path order) and `PLAN_PATH_COL_TO` (a move without relationship has a null relationship and the same node on both sides); a group variable inside it is its current element. Anything that reads across moves, such as a whole group list, a sum over a group, a path function or a `shortestPath` `WHERE` over the path, goes to `plan_path_search.predicate`, which is tested on each path that reaches an accepting state, over the output row, and only the paths it keeps count for the selector.
- `Seek` (`plan_seek`) carries `graph` like `Scan`. Its keys are the leading key columns in keyspace order: `KS_NODE` node; `KS_OUT` src, type, dst, rel_id; `KS_IN` dst, type, src, rel_id; `KS_LABEL` label, node; `KS_RTYPE` type, src, rel_id. Each key is an integer or an element value whose id is taken; fewer keys than columns seek a prefix range; `index` is 0 or the catalog id of a `CAT_INDEX` or a `CAT_CONSTRAINT`, which share one id sequence: exec finds the kind with `store_catalog_get` and probes that entry's `key_index` range, so a uniqueness constraint's own keys serve a seek, and the keys are then the indexed values. A `Seek` with a child runs once per input row.
- A `Filter` marked `hint` is one the optimizer runs early: the same condition stands again above, so the hint may only drop rows on which it is false or null, and a row on which it raises an error passes.
- A node `Scan` without a child may carry `props`, a list of at most `EXEC_SCAN_PROPS_MAX` (511: beside its node, the columns a batch holds without an overflow column) property key ids that the optimizer sets: the Scan adds one column per key after its node, holding that node's value or null. Its `prop_bounds` lists `plan_scan_bound` objects, each a comparison of one of those properties with a constant or a parameter that the Scan's predicate or a `Filter` right above it requires, so the property's cursor may pass over base leaves whose zone maps prove no value there compares true. `early_bounds` counts the leading bounds that together express the entire scan predicate. Only these may reject individual rows before the scan builds them. A bound with operator zero denotes `STARTS WITH`. For a direct aggregate or replacing projection, `unused` counts leading columns from the node column that the consumer never reads. A read-only scan omits them only when no residual predicate needs the row.
- `CASE` (`op` `plan_case`) has two forms. In the searched form, the children are when/then pairs and an optional last else. In the simple form, the tested value comes first and each when is compared to it with `val_equal`. With no else and no match, the result is null, or unbound when the expression's flags hold `PLAN_CASE_UNBOUND_ON_MISS`. A GraphQL type-conditioned field and `__typename` on an interface or union use that flag so that `ConstructTree` can leave the key out.
- In `ConstructTree`, a field flagged `PLAN_TREE_FIELD_PER_ROW` is left out of its object in a row where its value is unbound, as a type-conditioned field of a GraphQL interface or union needs. `condition` is an expression evaluated once when the operator opens, and the field is kept when it is true.
- `plan_tree_field.item_key` lists the input columns that tell the items of an object or list field apart: consecutive rows whose item-key columns hold the same values, for the field and for every object around it, are one item, and a row whose item-key columns are all null or unbound has none. The `ID` flag writes a scalar as a JSON string.
- A `LIST` field flagged `PLAN_TREE_FIELD_NULL_ON_UNBOUND` is null, not `[]`, in a row where its value is unbound. GraphQL introspection needs this for `__Type.fields` and its siblings on kinds that lack them.
- `plan_sem.value_keyed` is 1 when the plan's shape depends on the parameter values, as a GraphQL plan's shape depends on which input keys are present. A kept plan (13-parser-binder.md) is then reused only for values with the same hash.
- `PLAN_NODE_SEEK_EACH` marks a `Seek` whose one key is a list (`IN`). It seeks each distinct non-null item, so a repeated item gives its rows once. A key that is not a list fails with `CN_ERR_TYPE`.
- `Catalog` with `PLAN_CATALOG_CREATE_INDEX` or `PLAN_CATALOG_CREATE_CONSTRAINT` takes `[name, label or type, kind, element, if_not_exists, property...]`, names as strings, 1 to 8 properties, `kind` and `element` the descriptor codes of 06-model.md; a full-text or vector index (`PLAN_SCHEMA_FULLTEXT`, `PLAN_SCHEMA_VECTOR`, one property) takes its `OPTIONS` map, or null, after the properties; `PLAN_CATALOG_DROP_INDEX` and `PLAN_CATALOG_DROP_CONSTRAINT` take `[name, if_exists]`. Their write set is `(CATALOG, ANY)`.
- `Catalog` with `PLAN_CATALOG_CHECK_GRAPH` takes the arguments `[target, silent]`, as SPARQL `ADD`, `MOVE` and `COPY` need: it writes nothing and fails with `DROP GRAPH`'s missing-graph error unless `silent` is true. Its read set is `(GRAPH, id)` of the target when that is known at compile time, else `(CATALOG, ANY)` and `(GRAPH, ANY)`.
- `Catalog` with `PLAN_CATALOG_CREATE_PROPERTY_GRAPH` takes `[name, how, like]`, `how` a `PLAN_GRAPH_*` code and `like` the name of a graph that must exist, or null: it makes a new empty graph of that name, as GQL's `CREATE GRAPH` needs. `PLAN_CATALOG_DROP_PROPERTY_GRAPH` takes `[name, if_exists]`. The default graph is never dropped.
- When the input of an `Aggregate` is not ordered on its keys, `AggFanout` takes the same `plan_aggregate` and feeds a `Sort` with `PLAN_NODE_SORT_COMBINE` whose `combine` names that record, keyed on every column but the last. The `Sort`'s keys are the columns before `STATE`, in column order. `AggFanout`'s columns are the group keys, then `ORDINAL` (the item's index in `functions`, or the item count in a fixed row), `ORDER` (the input row's sequence number as 8 big-endian bytes, so the values of a group stay in input order; empty in a fixed row and for a `DISTINCT` item), `VALUE` (the argument, a list for several, a temp large value when it passes 1,000 bytes; null in a fixed row), `IDENTITY` (the input row's sequence number; 0 in a fixed row) and `STATE` (the fixed items' packed states: bytes, possibly empty, or a temp large value above 1,000 bytes; null in a collecting row; in a `HashAggregate`'s row the packed states are followed by the value of each item that chooses one of its values, `min` and `max`, which the `Aggregate` steps once). An item is fixed when it has no `DISTINCT`, its function has a merge, and its state fits beside the fixed items before it in `EXEC_FANOUT_STATE_MAX` (4,080 bytes, the combining record's payload less its head and side reference); any other item is collected. Each input row gives one fixed row and one row per collected item. Rows with equal keys are then only the fixed rows of one group, which the `Sort` combines with each item's merge, and the `Aggregate` above reads each group's rows in ordinal order. The value is a sort key only when some item is `DISTINCT`; otherwise its key slot repeats the ordinal, so an item's arguments need no order.
- `ProcedureCall` and the operators a procedure runs as (`Analyze`, `Algorithm`) take `plan_procedure_call`: the registry id, the argument expressions in signature order (an algorithm's labels, types, sources, options, weight, seed and direction among them), the output column of each yielded output, the side effect, and `graph`, the statement's bound graph. The binder builds an operator procedure's node with `bind_procedure_node`, which also copies the operator's declared effects onto the node, since exec reads effects from nodes only.
- `plan_merge.pattern` is a list of `plan_create_item`: a path merge creates each of its elements when child 0 matches no row, and a single-element merge is a one-item list. With `PLAN_MERGE_MARK` in `flags`, `Merge` also writes a boolean to `created_col`, true on a row it created and false on a matched row, so ON actions that need a subquery or a computed subject run as writes after it on the rows their action names.
- The write records (`plan_writes`, `plan_delete`, `plan_merge`) carry `graph`, the statement's bound graph, where every created node and relationship goes.
- A `plan_write_item` property write names its key by `key`, by `name` with `key = PLAN_ID_ANY`, or by `key_expr` with `key = PLAN_ID_ANY`: an expression evaluated per row whose string value is the key (`SET n[k] = v`).
- An equality the optimizer turns into a key range keeps a `val_equal` recheck above the access path, since key order and value equality differ across types.
- A physical node's `min_slabs` overrides the declared value when not 0.
- `plan_sem_set` and `plan_sem_get` keep one `plan_sem` per arena. `plan_effect_count` and `plan_effect_at` expose the effect sets to the optimizer.

At most 6 pages stay fixed after their last unpin, until `plan_arena_unpin_all` or until the arena needs their pin slot, so the objects that a statement reads for every row cost one fix per turn. A fix belongs to the worker that made it, so every turn ends with `plan_arena_unpin_all`. `plan_arena_image_get`, `plan_arena_page_save`, `plan_arena_page_load` and `plan_arena_image_set` copy an arena's data pages (`PLAN_IMAGE_PAGE` object bytes each) and the few fields beside them out and into a new arena, which then holds the same objects at the same references. A prepared statement keeps its plan with them (13-parser-binder.md).

Errors of every arena call: `CN_ERR_TEMP_FULL`, `CN_ERR_CORRUPT_TEMP` (a page whose type or arena id differs), the I/O errors and a lost temp page's status, `CN_ERR_NO_FRAME` (the caller calls `plan_arena_unpin_all` and retries from references), and `CN_ERR_CANCELLED`. A failed call leaves the arena as it was, and no error is sticky.

## Data structures

| Structure | Size |
|---|---|
| `plan_node` | 128 bytes fixed part + child and parameter lists as arena references |
| `plan_sem` | 22 bytes |
| `plan_expr` | 48 bytes + children as an arena list |
| Arena list | a 56-byte head holding the count and the first 4 references, then blocks of 507 references as a radix tree |
| `plan_explain_row` | fixed fields plus slices into the arena, valid during the `emit` call |
| `plan_effects` | 2 × (inline 2 entries of 16 bytes `{kind u8, 7 bytes pad, id u64}`, overflow list in the arena) |
| Plan arena page | `PS` bytes, temp-file backed, at most 8 pinned at once |

## Invariants

1. Every operator of a validated plan has a type for each output column, and its effects.
2. No rewrite changes a flag or an effect set except by proving the new plan equivalent under the same flags. Each rewrite lists the properties it needs and is skipped when one is missing.
3. The same logical plan with the same flags gives the same result, whichever front end made it.
4. A plan is read-only when every operator's write set is empty, or when its root is `Explain`. `plan_readonly` reports this. The API uses it to choose a read-only transaction for autocommit and to enforce restricted connections.
5. No rewrite moves an expression that reads `(kind, id)` across an operator that writes it (List12[1,2]).

## Memory and spill

Plan nodes are in the paged compile arena (13-parser-binder.md). `plan_place_eager` and `plan_validate` walk the tree with an explicit stack in the arena.

## Failure modes

A construct that a front end cannot express in the algebra is a compile error that names the construct (`CN_ERR_UNSUPPORTED`), never a silent approximation.

## Tests

- `u_plan_eager_cases`: hand-built logical plans, one per named case: Create3[3,4], Merge1[14], Merge5[20,21], List12[1,2], grafeo#808's two `CREATE` clauses, a `SET` that reads what it writes, `DELETE` then `MERGE`, `UNION` with a writing branch, a write under `LIMIT 0`; their compiled forms run again in `c_cypher_tck`.
- `u_api_engine_explain` (tests/unit/api_engine): the `CN_EXPLAIN` flag and a leading `explain` give the same rows, an id equality shows a `Seek`, a kept plan explains as its first run did, and `EXPLAIN CREATE` creates nothing.
- `u_api_engine_profile` (tests/unit/api_engine): `PROFILE` of a read gives the `EXPLAIN` rows with the same id, parent and operator and the true row counts of the `Result` and the bottom operator, none of the statement's rows, the same by flag and by leading word; `PROFILE CREATE` applies its write; a `Sort` past its grant shows the temp bytes it wrote and read on its own row; a statement that fails at run time fails the same way under `PROFILE`.
- `u_api_engine_profile_join` (tests/unit/api_engine): under `PROFILE`, a `HashJoin`, its left input and its right input, run in a sub-plan frame, carry counts that agree from row to row. A `UNION ALL` carries the rows it produced on `Union` and `Result`.
- `u_plan_readonly_proof`: for every logical operator, a hand-built plan holding it is read-only exactly when its write set is empty; with `Explain` at the root every plan is read-only; a plan in which one node has output columns and another lacks them is refused, unless that node may add none or stands over an empty row, and a placed `Eager` has its input's columns; a procedure without the read-only flag, a file export and a transaction-control statement are not.
- `u_exec_lang_match`: openCypher statements compiled by lang, planned by opt and run by exec over the store test double return their rows. They cover scans, expands, filters, projections, aggregates, a sort with a limit, `OPTIONAL MATCH` whose relationship column holds null, `EXISTS`, and a sub-plan that a `Project` runs inline.
- `u_exec_lang_paths`: the same for `PathSearch`, with a fixed and a ranged variable-length pattern, a path variable, `shortestPath`, a search between two fixed parts, `SHORTEST 2 GROUPS`, a relationship list, a lower bound of zero, a quantified group, `+`, `nodes` and `relationships` of a path, and `allShortestPaths`.
- `u_exec_lang_empty_row`, `u_exec_lang_create`, `u_exec_lang_where`, `u_exec_lang_return`, `u_exec_lang_aggregate`, `u_exec_lang_count_rows`, `u_exec_lang_count_scan`, `u_exec_lang_count_join`, `u_exec_lang_with`, `u_exec_lang_lists`, `u_exec_lang_subquery`, `u_exec_lang_set`, `u_exec_lang_delete`, `u_exec_lang_merge`, `u_exec_lang_cycle`: the same, each statement with its exact rows, for these groups. Statements without a source, `CREATE`, `WHERE` and label expressions. `RETURN` expressions with `DISTINCT`, `ORDER BY`, `SKIP`, `LIMIT` and `CASE`. Aggregates with and without keys. `WITH`, `UNWIND`, `OPTIONAL MATCH` and parameters. Lists, maps, comprehensions, quantifiers and `reduce`. `EXISTS`, `COUNT`, `COLLECT` and `CALL` subqueries. `SET` and `REMOVE`, and `DELETE` and `DETACH DELETE` with the error for a node that keeps relationships. `MERGE` with `ON CREATE` and `ON MATCH` inside and after the Merge. Searches over a cycle of four relationships.
- `u_plan_effect_ids_past_2_32`: a property key, label, type and index have ids above 2^32 that differ from ids below it only in the high bits. A write of one and a read of the other need no `Eager`, while a read and a write of the same id get one.
- `u_plan_ref_past_4g`: hand-built nodes allocated past arena byte 2^32 and past 2^33 pin, link and validate, and a reference that differs only in bit 32 reaches another node.
- `u_plan_arena_close_reads`: closing an arena of one extent fixes one directory page once, not once per slot of the page.
- `u_plan_arena_bounds`: objects of 1 and 4,056 bytes, a ninth pin traps, a list of 10^6 references.
- `f_plan_arena_temp_full`: the same build with the temp limit at each extent count below its peak fails with `CN_ERR_TEMP_FULL` and leaks nothing; at the peak it succeeds.
- `f_plan_arena_sweep`: a fault at each fallible call of alloc, pin, list append and directory growth on `os_sim`; extents, frames and slabs return to their start; the next call works.
- `u_plan_apply_halloween`: `MATCH (n) CALL { CREATE (:N) }` on 3 nodes at a chunk of one row creates 3; the same write under an `Aggregate` and under an `Eager`, with a `Limit` or a read above the `Apply`.

## Lessons applied

23 (one typed algebra, never text translation), 25, 27, 28.

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X25-eager: static key-set analysis precision on the TCK and SNB update queries | Add finer effect kinds only if they remove an `Eager` from a benchmark statement and the TCK still passes at every `N` | Kinds listed above |
