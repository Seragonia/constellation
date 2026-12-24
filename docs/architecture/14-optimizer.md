# Optimizer and statistics

## Responsibilities

- Turn a validated logical plan into a physical plan: rewrites, join and expansion order, access paths, sort and stage hints.
- Maintain the statistics that estimates use, in bounded RAM and with a stated freshness.
- Never decide correctness: every physical operator is safe with any estimate, and every statement returns the same result with rewrites on or off and with every optional index dropped. Two plans of one statement may differ in row order only where the language leaves it open (invariant 1).

## Statistics

| Statistic | Id (`store.h`) | Subject `(a, b, c)` | Kind | Maintained |
|---|---|---|---|---|
| Nodes | `STAT_NODES` | label, 0 for all nodes | Exact | `store`, in the writing transaction |
| Relationships | `STAT_RELS` | type, 0 for all | Exact | `store` |
| Quads | `STAT_QUADS` | predicate, named graph; 0 for all | Exact | `store` |
| Values per property key | `STAT_PROP_VALUES` | key, element kind (1 node, 2 relationship) | Exact | `store` |
| Cut keys per index | `STAT_INDEX_KEYS` | index | Exact | `store` |
| Property histogram | `HIST_PROP` | key, type class, element kind | Sampled | `ANALYZE` |
| Degree | `HIST_DEGREE` | label (0 for any), type, direction (1 out, 2 in) | Exact from a full scan | `ANALYZE` |
| Relationships between labels | `HIST_TRIPLE` | source label, type, target label | Sampled, scaled | `ANALYZE` |
| Distinct subjects and objects per predicate | `HIST_PRED_DISTINCT` | predicate, 1 subject or 2 object | HyperLogLog, 1,024 registers of 5 bits (640 bytes) | `ANALYZE` |
| Clustering factor | `HIST_CLUSTER` | keyspace (`KS_NPROP` or `KS_EPROP`), property key, 0 | Sampled | `ANALYZE` |

Exact counts are `KS_STATDELTA` increments summed at the snapshot, and sampled statistics are `KS_HIST` rows. Subject ids are stored as they are, never hashed. A relabel and a concurrent relationship insert can both commit, so relationships between labels are sampled by `ANALYZE`, never kept exact. Tree shape (pages, entries and height of one tree) is read with `store_tree_shape`. Zone maps are bounds per subtree in inner pages. They skip leaves at run time and earn no cost credit (Cost model).

`KS_HIST` rows per subject, by the `bucket` column: 0 is the header of 120 bytes (rows sampled, rows in the snapshot, nulls, distinct estimate and the snapshot's commit number as u64, then min and max as 40-byte key prefixes); 1 to 64 the equi-depth buckets and 65 to 80 the most common values, each 56 bytes (a 40-byte key prefix, then rows at or below it and distinct values as u64; a most common value carries its count and distinct 1); a clustering factor is one bucket-0 row of 16 bytes (adjacent sampled pairs of rows read from base leaves, then those on one leaf, u64 LE; rows from the delta name no leaf and are skipped, and a key with no pair gets no row); 81 the sketch or the degree histogram (mean, max, 32 buckets on a log scale, and the 16 highest-degree node ids in rows 82 to 97). A key prefix is the first 40 bytes of `val_key` in the mode the statistic is built for (`CMP_CYPHER` for LPG properties, term order for RDF). A row key is 39 bytes, big-endian: keyspace, graph, statistic, the three subject ids, bucket. Integer, float and decimal values share one type class, so one `HIST_PROP` subject covers every number of a key. Unused fields are zero. A literal or bound above 1,000 bytes is compared by its 40-byte key prefix only.

- `CALL db.analyze()` runs in the calling statement, on its grant and in its transaction, as the `Analyze` operator (min 6 slabs: one sorter), which opt registers with `exec_op_register`. For each statistic it streams the snapshot's rows through `store_iter`: it keeps a row when the SipHash-1-3 of its key under the library's fixed key is below `2^64 × 1,000,000 / count`, `count` being the exact count of that subject, so a subject under 1,000,000 rows keeps every row; it sorts the kept rows with the external sorter and writes the buckets. Degrees come from one merge of `KS_NODE` with `KS_OUT` and one with `KS_IN` in node order, grouped by label set, then rolled up to labels through a sorter keyed by `(label, type, direction)`. Triples come from the sampled relationships, whose target label sets are read by a batched `Seek` in target order. All rows of the graph's earlier `KS_HIST` are deleted and the new ones written in the same transaction, so a failure, a cancel or `CN_ERR_TEMP_FULL` fails the statement and leaves the old statistics. The operator declares the write `(CATALOG, 0)`, so the statement is never read-only. Two concurrent analyses of one graph conflict on `KS_HIST` keys and the second gets `CN_ERR_CONFLICT`. Nothing runs `ANALYZE` by itself; exact counts need none and are always current.
- Statistics have no cache of their own. Exact counts are read with `store_stat_estimate` at the statement's snapshot. `KS_HIST` rows are read through `store_iter`, and `buf` caches their pages like any other.
- Without `KS_HIST` rows, estimates use the exact counts (always present), an equality selectivity of `1 / sqrt(rows)`, a range selectivity of 1/3, `IS NULL` from `STAT_PROP_VALUES` against `STAT_NODES` or `STAT_RELS`, mean degree `STAT_RELS(t) / STAT_NODES(0)`, max degree `STAT_RELS(t)`, and clustering 1. The plan node records that the estimate came from defaults (`stats_used`).
- A failed statistics read (I/O, corrupt page) fails the statement with phase compile. It is never taken for missing statistics.

## Cardinality rules

- Scan of a label expression or type set: exact count. Filter: histogram, most-common values, then independence between different properties.
- Label expressions: `:A` is `STAT_NODES(A)`, `:A|B` is `min(n_A + n_B, n_all)`, `:A&B` is `n_A × n_B / n_all` with upper bound `min(n_A, n_B)`, and `!A` is `n_all − n_A`.
- Expand from `r` rows over type `t` from label `s`: the estimate is `r × mean degree(s, t)`. The upper bound is `r × max degree(s, t)`, and also `STAT_RELS(t)` when the input's `from` column is proven unique (Distinct elimination). A second estimate uses the degree histogram's tail to flag skew (max degree above 1,000 times the mean), so that the planner splits hubs.
- `MultiwayExpand` binding a node of label `L` from ranges of degrees `d_1 ≤ … ≤ d_k`: the estimate is `r × d_1 × Π_{j>1} (d_j / n_L)` and the upper bound is `r × d_1`.
- An equality or range with a parameter uses the defaults of Statistics, never a value.
- `ExpandInto`: at most one row per input row and parallel-relationship factor.
- Join on a key: `|L| × |R| / max(distinct_L, distinct_R)`. Left join: at least `|L|`. Mark: exactly `|L|`. Semi: at most `|L|`.
- Variable-length path with `TRAIL` enumeration: the sum over lengths of `r × degree^k` up to the pattern bound or until the estimate exceeds the relationship count. Reachability: at most the node count per start.
- Aggregate: the distinct estimate of the key, capped by input rows.
- Every estimate carries a lower and an upper bound. One choice among candidates, `opt_pick`: take the smallest estimated cost `c`; if the winner's upper-bound cost exceeds `100 × c`, take instead, among the candidates whose estimated cost is at most `2 × c`, the one with the smallest upper-bound cost. Ties at each step go to the smaller ordinal.

## Cost model

Cost is one number in microseconds of device and CPU time, built from four counters that are estimated per operator:

`cost = pages_random × t_rand / qd_eff + bytes_seq / rate_seq + rows × t_row + temp_bytes × (1 / rate_write + passes / rate_seq)`

- `t_rand`, `rate_seq` and `rate_write` are fixed constants (Settings), typical of an NVMe drive: 100 µs, 3 GiB/s, 2 GiB/s. The device is not measured. `qd_eff` is the queue depth the operator can really use: a fixed 32 for batched lookups and prefetch, never `os_io_queue_depth()`, which is `N` on synchronous backends and would make the plan depend on `N`; 1 for a dependent chain.
- `pages_random` for `k` lookups is `m + (1 − c) × (k − m)`, where `m = min(k, leaves(range))`, `leaves(range) = rows(range) × pages / entries` of the tree from `store_tree_shape`, and `c` is the keyspace's clustering factor (`HIST_CLUSTER`, the fraction of adjacent sampled keys that share a leaf; 1 without `ANALYZE`). So `c = 1` gives `m` and `c = 0` one page per key. A `Seek` of an index costs, for each input row, a descent (one page, at most the pages of the index in all, and 16 rows read in order) and the property reads of its residual `Filter`, counted this way over the key's `KS_NPROP` or `KS_EPROP` range of `STAT_PROP_VALUES` rows.
- Fence misses: a lookup costs one extra dependent read when the tree's inner pages, `pages / fanout` with the tree's average fanout, exceed `pool frames / statements_max`.
- Memory is part of cost at a fixed reference: `temp_bytes` and `passes` are computed for each operator at its own `want_slabs` (`exec_op_decl_get`). The plan never depends on the grant that the statement receives, on `N` or on other statements. `exec_stage_plan` alone adapts a plan to the grant, and it does not change the plan's output.
- Every product in the cost and cardinality formulas is clamped to `[0, 10^300]`, so no infinity or NaN appears.
- A `Scan` with a zone-map predicate is costed as the full range. Zone maps still skip at run time.
- `t_row` is 50 ns per row for streaming operators and 200 ns for sorting ones.

## Rewrites

A rewrite is skipped when what it needs is not proven. Predicate pushdown, `Limit`, `Seek`, the optional `Expand`, late property reads and distinct elimination run in this order, each over the whole plan, for at most 8 passes; the plan after the eighth pass is the result even when a ninth would change it. The others run once after the ordering. With `OPT_REWRITES_OFF` no rewrite runs, the order is the binder's, every cycle node is bound by `Expand` and `ExpandInto`, and no access path other than the logical one is chosen.

| Rewrite | Needs |
|---|---|
| Predicate pushdown into `Scan`, `Expand` and `PathSearch` | Rewrite legality; the predicate is deterministic, cannot raise a runtime error (every function in it has error rule none and its operand types are proven) or is moved only to a point where it is evaluated on a subset of the rows the original evaluated, and (for paths) is monotone along the path; the conjuncts of a `Filter` are taken one by one, and those that stay keep the order they were written in, since one may guard the next; a pushed predicate over more than one element of a path also marks the `PathSearch` as one where history matters (10-operators.md), so it cuts failing paths and never merges passing ones |
| `OPTIONAL MATCH` predicate placement | The predicate stays inside the `Apply` or the left join's condition |
| `OPTIONAL MATCH` of one relationship as an optional `Expand` (`opt_optional`) | A left `Apply` that is not mandatory, in a plan whose missing value is null, whose `Argument` passes the whole outer row, and whose inner side is a `Project` of exactly the added columns over `Filter`s without sub-plans over one `Expand` of the `Argument`. The `Expand` moves over the outer side, optional, with the `Filter`s' predicates joined by `AND` as its condition (`plan_expand.where`, 12-plan.md); every predicate above the lowest `Filter` must be unable to fail, since a `Filter` drops a row on null where an `AND` goes on to its next term. The outer chunk is then never spooled |
| Filter through a projection of columns | Translate aliases to input column numbers before selecting a scan or seek. Preserve the projection above the filter. |
| `Limit` moved below an operator | The operator emits exactly one row per input row in input order (`Project`), and nothing below writes; a `Limit` over a `Sort` becomes `TopK`. Every other operator (`Filter`, `Expand`, `Unwind`, joins) keeps the `Limit` above it. Below a constant `Limit` the pages of the streaming chain are costed as the share of its rows the `Limit` takes, down to the first `Eager`, write or blocking operator, whose input runs to its end |
| Join to `Expand` or `ExpandInto` | Join key is a relationship end and the relationship set is an adjacency range |
| Property read above a top-k or an aggregation (`opt_late`) | A `Project` over a `TopK`, or over a `Limit` over a `Sort`, over an appending `Project`: a returned property of a node or relationship column that no sort key and no other expression reads is read for the rows that are left. The nodes of a `Scan` keep their reads, which are columns of the scan. A `Project` over an `Aggregate`: a property that is a group key beside its own element is the same in the whole group, so it is read once per group and leaves the key. In both, the lower operator computes null in its place, so no column changes its number. Nothing in the plan writes |
| Distinct elimination | Input proven unique on the keys: a node id from a `Scan`, a `rel_id` of one graph with its endpoints, the group keys of an `Aggregate` or `Distinct` below, or a superset of such keys; never a constraint, which a statement may break until it ends. Applied (`opt_distinct`) to a `Distinct` on whole rows over a `Project` that returns the node of a childless `Scan`, or every key of an `Aggregate` that is no constant, with only `Filter`s between |
| Test of the end of a path (`opt_end_predicate`) | The path predicate reads neither the path nor its bindings, cannot fail and is not volatile. The search then tests each end once, before it rebuilds its paths (`plan_path_search.end_predicate`) |
| Path search for distinct ends (`opt_distinct`) | A `Distinct` on whole rows, or an aggregation whose items are all `DISTINCT` without an order, with only `Filter`s and one `Project` above a `PathSearch` of all paths. Nothing reads its path or its bindings, no expression is volatile, it has no path predicate and starts from at most one hop. It then gives each end once per start, with a shortest path (`PLAN_SELECT_ANY_SHORTEST`): a shortest walk repeats no relationship, so the mode keeps its ends. A minimum of one hop becomes a first step into the loop. A search in both directions qualifies only from zero hops: otherwise its start is an end by a cycle alone, and the shortest walk back takes one relationship twice |
| Equality or `IN` turned into a join key, a `Seek`, a semi-join or a hashed list | For the operand types the binder inferred, the mode's equality is exactly key equivalence minus null (`val_mode_eq_is_key`, 06-model.md). Otherwise the key operation runs only as a candidate generator: it widens to every key the mode's equality accepts (integer, decimal and float forms of one number in `CMP_GREMLIN` and `CMP_SPARQL_VALUE`) and keeps the original predicate as a residual `Filter` through `val_equal`. A `Join` key whose operands may be lists or maps keeps no residual `Filter` outside `CMP_GREMLIN`, since there equal values have equal keys and the `Join` tests each pair whose left key is a list, a map or a NaN with `val_equal` (10-operators.md). A key that is null, unbound or NaN never matches. A `Seek` keeps the original predicate as a residual `Filter` in every mode, because index keys longer than 400 bytes are cut with a hash and a key match only finds candidates; it names the catalog id of the index, or of a single-property uniqueness or key constraint, in the statement's graph. A label or key the plan holds by name is looked up at the snapshot, as for counts. `p IN list` takes a `Seek` when the list is a constant, a parameter or a list of keys, sought per distinct item and costed as one equality; `id(n) IN list` and `elementId(n) = value` take a `Seek` on `KS_NODE` the same way, the element id's node part as the key |
| Constant folding | Phase rule of 13-parser-binder.md |
| Drop input columns carried through a sort | An appending projection feeds a plain sort or top-K followed by a replacing projection. Both operators read only appended columns. Shift their column references by the removed width and keep the result schema. |

One description, `opt_access`, holds what an index answers of the conjuncts on an element: a value for each property of the index (a composite index or key only when all its properties are equalled), an item of a list, one or two ends of a range, or a prefix. `opt_access_pick` chooses it for the `Seek` rewrite and for the ordering alike:

- The index is one of the element's single label or type. An equality on every property wins, a uniqueness or key constraint before an index, then a list, two ends, a prefix, one end.
- A key reads constants, parameters and columns of the `Seek`'s input, never the sought element, and draws no value (`rand()`). When its evaluation fails for an input row, the `Seek` over an index reads the whole label or type for that row, so the `Filter` above raises the error on the first element it tests, and nothing is raised where no element is left. The key of an `id(n)` `Seek` cannot fail.
- A range holds the values of one type group, ends included and cut as the index cuts them; the `Filter` decides on the ends, the values of other types, and NaN. It is asked for only under the comparison modes of openCypher and Gremlin, which order a type group as its keys. An index omits elements without the property, whose comparison is null.
- A key that is null, NaN, or of a type no index holds finds nothing.
- Without input rows the `Seek` is compared with the `Scan` through `opt_pick`; per input row, its cost for all of them with one `Scan` joined to them. A statement that writes takes the index for its input rows whatever the counts, since the estimate does not hold the elements that its earlier rows made.

Never done: combining durations, reordering float additions, reordering non-associative operators, inlining a projected value into two places, moving an expression across an `Eager`, and assuming from its name that a key is unique.

Inside an `Apply`'s inner sub-plan, every `Sort`, `Distinct` and `Aggregate` keeps the outer-row id as its leading key, and no rewrite drops it. After its choices, opt marks the inner sub-plan as one outer row per chunk when it now holds a `Join`, `TopK`, `Limit`, `Skip`, algorithm call or nested `Apply` (12-plan.md).

## Rewrite legality

Each rule matches operators of named kinds and checks its own conditions; no check is shared by all of them. No rule moves anything across a node with a write set (`opt_writes`). Only the scan properties of a `DETACH DELETE` pass an `Eager`.

A predicate cannot fail when it holds only constants, parameters, columns, properties, comparisons, `AND`, `OR`, `XOR`, `NOT`, `IS NULL`, `IN`, lists and label tests (`opt_expr_scan`). Arithmetic can fail. A call can fail unless the function registry gives it the error rule `FUNC_ERR_NEVER`, and it is volatile (`rand()`, a clock read at each call, a host function without the deterministic flag) unless the registry says it is fixed for the statement; a function the registry does not hold is both. A call of `date` on a constant `YYYY-MM-DD` string that is a valid date becomes a constant first.

| Rule | What keeps the rows, their values and the errors the same |
|---|---|
| `Filter` into a `Scan` (`opt_pushdown`) | The `Filter` is right above a `Scan` without a child, reads only its column, cannot fail and is not volatile: the same nodes are tested |
| `Filter` below a `Project` (`opt_project_filter`) | Over plain columns the `Project` gives one row per row, so the same rows are tested, also by a predicate that can fail. Over a named path the predicate cannot fail, is not volatile and reads no path |
| `Limit` below a `Project` (`opt_limit`) | One row per row in the same order, and nothing below the `Project` writes |
| `Limit` over a `Sort` as `TopK` (`opt_limit`) | The `Limit` skips no row |
| `id(n) = value` as a `Seek` (`opt_seek_id`) | A key names at most one node; labels and the `Scan`'s predicate stay in the `Filter` above. On its way down the test passes only a `Scan` with a child, a required `Expand` or an `ExpandInto` that does not write, and it cannot fail |
| Conditions on properties as a `Seek` (`opt_seek`) | The index only finds candidates: the whole predicate stays above. The read of the index is declared, so the second `plan_place_eager` separates it from a write |
| `OPTIONAL MATCH` as an optional `Expand` (`opt_optional`) | The inner side has only the shape given in Rewrites and none of its nodes writes; each predicate above the lowest `Filter` cannot fail |
| Property read above a top-k or an aggregation (`opt_late`) | Nothing in the plan writes, so the property is the same later. No sort key and no other expression reads it; above an `Aggregate` its element is a key too, so the whole group has one value |
| Distinct elimination (`opt_distinct`) | The rows below cannot repeat |
| Test of the end of a path (`opt_end_predicate`) | The predicate reads the end and the input row alone, so it passes all the paths to an end or none, whatever the selector |
| Path search for distinct ends (`opt_distinct`) | Nothing above reads the path or its bindings, no expression is volatile, and a repeated end changes nothing |
| Property reads in the `Scan` (`opt_scan_props`) | Between the `Scan` and the read there is only the chain given in Join and expansion order. A write, an `Eager` or a second input ends the chain and leaves the read where it is, so `x.name` after `SET x.name` gives the new value. A `DETACH DELETE` of one target over an `Eager` over the `Scan` is the exception: the `Scan` reads before the delete |
| `HashJoin` (`opt_hash_join`) | Nothing below the `Join` writes, so its right side may run first; it is not in an `Apply`'s inner side, where row order counts |
| `Filter` as the predicate of a `HashJoin` (`opt_join_filter`) | Right above an inner `HashJoin`: the same pairs are tested |
| Label test in an `Expand` (`opt_far_label`) | Only `UniqueRels` between, which drops rows and nothing else; a label test cannot fail |
| Grouping by hashing (`opt_hash_group`) | Not in an `Apply`'s inner side, where row order counts; each item keeps a fixed state that merges, or chooses one of its values |
| Dropped and reordered columns (`opt_cols_order`) | Every operator above is remapped, and a column is dropped only when none of them reads it |
| Counted matches (`opt_count_rows`) | Each item counts rows, no node on the way writes, and a count taken from the store's statistics needs a statement that writes nothing |

Ordering keeps the conditions of a read segment and changes when they are tested. One that reads one column, cannot fail and is not volatile is tested as soon as that column is bound. Every other one is tested once all its columns are bound and the edges between bound nodes are checked, which can be before a later expansion drops the row: a condition that can fail may then raise its error on a row the written order never tests.

## Eager

The compile calls `plan_place_eager` on the bound logical plan before `opt_open`, so every rewrite sees the barriers; opt moves nothing across an `Eager` and removes none. Opt calls `plan_place_eager` again on the physical plan before `opt_step` reports done, so a physical read set that the logical node did not declare (a `Seek` on `KS_KEY` reads `(INDEX, id)`) gets its barrier. Before that pass, every write of `(PROP_KEY, k)` also names `(INDEX, id)` for each index or uniqueness constraint on `k`, and `(PROP_KEY, ANY)` names `(INDEX, ANY)`, so the `Seek` and the write meet. `Eager` is costed as a temp stream written and read once.

## Join and expansion order

- The query graph has pattern nodes as vertices and relationships, joins and predicates as edges. An equality edge joins two relations only under the key rule of Rewrites (`val_mode_eq_is_key`). Cross products are considered only when the graph is disconnected. Ordering runs inside read segments only: a maximal subtree of `Scan`, `Seek`, `Expand`, `ExpandInto`, `PathSearch`, inner and cross `Join`, `Filter`, `UniqueRels` and `Project` with no write, no `Eager`, no `Limit`, no `Apply` boundary and no left, semi or mark join edge. An `OPTIONAL MATCH` keeps its left side; its own pattern is a segment ordered from the bound variables. A node `Scan` with a child, the cross product the front end writes for `MATCH (a), (b)`, joins the segment as its input and a `Scan` of its node, so an equality between the two sides becomes a key. Every condition on the joined node alone is tested below the `Join`, over its `Scan` or `Seek`, so only the nodes that pass are paired; one that can fail is a hint there and is tested again above, since the other side may have no row. A path to a target the logical plan bound first waits until the ordering binds that target.
- Ordering is greedy operator ordering: start from the cheapest start point, then repeatedly add the connected relation, expansion or join that gives the lowest cost so far. It needs memory linear in the number of relations, held in the paged arena, so a pattern of any size is planned. Each step looks only at the edges of the relations bound since the last step and keeps those not yet applied, so a chain of `n` hops is planned in time linear in `n`. There is no exhaustive search over connected subgraphs.
- The start points are chosen by cost: a `Seek` on a declared key, an index or an id; the `KS_LABEL` range of a label or the `KS_RTYPE` range of a relationship type (06-model.md); a `Scan` with zone-map skipping; a full `Scan`. No index is assumed to exist: with every optional index dropped the same statement plans a scan and returns the same rows. Once rows are bound, a node whose conditions read their columns can be sought once per row, as in `UNWIND $keys AS k MATCH (n:L {p: k})`; an index access that reads no column is made once and joined.
- A relationship index starts a pattern too (`opt_apply_rel`): for a directed relationship of one type between two different nodes that nothing binds, the `Seek` gives each relationship once and a `Project` adds its two ends, on which the labels and conditions stay to be tested. An undirected relationship matches twice, except a self-loop, and keeps the expansion.
- Cycles: when the next pattern node is joined by relationships to two or more already bound pattern nodes, and each relationship has a fixed length and names exactly one type and one direction, the optimizer binds the node with `MultiwayExpand` (10-operators.md) instead of `Expand` followed by `ExpandInto`. It orders the cycle's nodes greedily by the smallest estimated intersection. When more than 4 such relationships bind the node, `MultiwayExpand` takes the 4 with the smallest estimated degree (ties by edge ordinal), and `ExpandInto` above it checks the rest. An undirected, untyped, multi-type or variable-length relationship in the cycle keeps the binary plan for that node. With rewrites off (`x_opt_rewrites_off_equal`), the binary plan runs, and it is `MultiwayExpand`'s oracle.
- Expansion direction is chosen by estimated pages: from the side with fewer rows and the smaller adjacency ranges. For patterns with both ends bound, the optimizer compares `Expand` plus filter with `ExpandInto` from the smaller-degree side.
- Property reads are materialized at the highest point that their legality allows (Rewrite legality), after the filters that do not need them. They are batched: one `Seek` per property per batch.
- If a node `Scan` without a child feeds a chain without writes of `Filter`s, `Limit`s, `Sort`s, `TopK`s, optional `Expand`s without a uniqueness list and `Project`s, up to a `Project` without its input, an `Aggregate`, an `AggFanout` or a `Result`, the optimizer (`opt_scan_props`, in the finishing pass) pulls up to `EXEC_SCAN_PROPS_MAX` reads of the node's properties into the Scan's `props` and rewrites them as columns, the Scan's own predicate included; a property whose name does not resolve (`opt_name_resolves`) and a property past that limit keep their run-time reads. Each conjunct in the Scan's predicate or the `Filter`s right above it, when nothing in that `Filter` can fail, that compares one of these columns to a constant or parameter (`=`, `<`, `<=`, `>`, `>=`, either side) becomes a `prop_bounds` entry. The comparisons inside nested conjunctions count too. A `date` call on a constant that is no valid date stays a call, so an empty input raises no error.
- After ordering a segment, opt places each `UniqueRels` at the lowest operator where every relationship of its scope is bound, and gives each `PathSearch` the list of its scope's relationships bound below it.
- A `Project` that appends a named path from a `PathSearch` start, relationship list and end lets a deterministic, error-free `Filter` on the original columns move below the `Project`. The segment can then test the start before walking. A test of the path itself stays above the `Project`.
- A conjunct that can raise an error for some value of a row runs above every other operator of the ordered pattern, over the rows that all of them kept, in the order it was written. While a step is still to be taken it also runs early, as a hint (`plan_filter.hint`, 12-plan.md): a row on which a hint fails passes. An operand that reads no column fails for every row or for none, so its comparison runs where its columns are bound. An equality with a side that can fail is a join key only when the join has no other: its rows without a pair compute it too. A `Filter` that draws a value (`rand()`) is not part of an ordered pattern. The function registry gives each call's error rule and determinism; a function of an element, on a column of that element's type, cannot fail.
- When binding a column, the optimizer applies deterministic single-column filters that cannot raise an error before testing edges with both endpoints bound. This restricts the target set before `PathSearch` starts. For a scanned endpoint, the optimizer puts such comparisons on the scan side of the join or expansion. A projection drops the packed property columns before the node enters the graph operator.
- A `PathSearch` joins the order once its start and every input column its predicates read are bound. Its target (unless bound), path and bindings take the next new columns in that order, with `PLAN_PATH_BIND_ONE` kept on a binding. Its transitions' row predicates and its path predicate are remapped to the new columns; `PLAN_PATH_COL_REL`, `PLAN_PATH_COL_FROM` and `PLAN_PATH_COL_TO` stay as they are. A `PathSearch` with a graph expression or a dataset stays outside segments, like such a `Scan`. A transition with direction 0 takes no relationship, so a path with only such moves is estimated at one row per input row.
- Every choice (start point, next relation, expansion direction, access path, `MultiwayExpand` or binary) goes through `opt_pick` (Cardinality rules), which takes the legal candidates in ordinal order.
- Order requirements (`ORDER BY`, row order that a later clause observes) are attached to plan nodes as required properties; the cheapest plan that provides them wins, with an explicit `Sort` where none does. The optimizer puts the `AggFanout` and combining `Sort` of 12-plan.md below every `Aggregate` that has a key or a `DISTINCT` item, when it copies the logical plan, except where each group is one input row: a key is the column an `Unwind` of `range()` adds over an `Argument` without columns, so the `Aggregate` streams over that input with no temp. A collecting item without `DISTINCT` keeps its group's input order through the fanout (12-plan.md), so an `ORDER BY` before the aggregation shows in `collect()` under a group key. With rewrites on, the finishing pass turns an inner `Join` with keys into a `HashJoin` (`opt_hash_join`, 10-operators.md) when its rows may come in any order and its right side may run first: the missing rule is not unbound-compatible, the `Join` is not in an `Apply`'s inner side, nothing below it writes, both inputs have a column and the pair has fewer than 511, which keeps room for the count column. Per row the hash join does less than two sorts and a merge at every input size and its minimum fits a stage, so no estimate decides it; the right input is the table whatever the two sizes are. Every other `Join` with keys gets a `Sort` on its keys over each input in the finishing pass, with rewrites on or off. With rewrites on, the finishing pass groups by hashing where the group order is free (`opt_hash_group`): an `Aggregate` over a combining `Sort` over an `AggFanout` with 1 to 16 keys whose items all keep a fixed state (`exec_agg_fixed`: a merge, no `DISTINCT`) or choose one of their values (`exec_agg_chooses`: `min` and `max`, with or without `DISTINCT`, at most 8 of them) and take at most 8 arguments becomes the `Aggregate` over one `HashAggregate`, and a `Distinct` on its whole row of 1 to 16 columns a `HashDistinct` (10-operators.md). Per row a hash group does strictly less work than the fanout and the sort at every input size and has the same minimum, so no estimate decides it. Inside an `Apply`'s inner side the sort-based operators stay, since they lead with the outer-row id and keep its order. The same pass moves a label test into the expansion that binds its node (`opt_far_label`): a `Filter` conjunct `n:L` with one label, on the node an `Expand` below binds, with only `UniqueRels` between and the `Expand` neither optional nor into a bound node, becomes the `Expand`'s far label, with `PLAN_PARAM_FAR_CACHE` when nothing in the plan writes; a `Filter` left without a conjunct is removed. A label test of a node cannot fail and `UniqueRels` only drops rows, so the test may run below it. It runs after the ordering, which reads label conditions from `Filter`s and makes the `Expand`s.
- A `Filter` right above an inner `HashJoin` that has no predicate becomes the join's predicate (`opt_join_filter`, when the join is made). The test runs on the same pairs, on the open row, so a pair that fails is never copied out.
- Adjacency arrays (`opt_adjacency`, in the finishing pass) are available for read-only expansions with at least one estimated input row per 16 relationships. A far-property test reduces the threshold by a factor of four. With a far label, the operator can choose arrays even below that estimate, because a type's edges can concentrate on very few nodes. An eligible directed expansion directly over an ordered node scan merges source batches with relationship blocks. For random access, the first operator to memoize source ranges waits until observed work reaches a sixteenth of the scan cost, or a sixty-fourth for a far-property test. Each input row costs 16 relationships read in order. A page waited for costs 4,096.
- Counted matches (`opt_count_rows`, after the finishing pass, outside an `Apply`): an `Aggregate` without keys whose items all count the rows of the `Expand` right below it (a count without argument, a count of the `Expand`'s node or relationship column, or a language's count of every row; no `DISTINCT`, order or filter), with at most one `UniqueRels` between whose columns are the `Expand`'s relationship and up to 16 input columns typed as one relationship, takes row counts in place of rows: the `Expand` gets `PLAN_PARAM_COUNT` and one integer column, the `UniqueRels` becomes its `unique` list, and each item becomes `row count sum` of that column. The built-in sum of the integer literal 1 also counts rows. A directed read-only adjacency expansion without a uniqueness operator can count optional matches and conditions recognized as endpoint comparisons. For optional matches, counts of the new node or relationship use the non-null total. To-bound expansions keep their rows. The new `Expand` is a node of its own and the `Aggregate` changes in one write. With keys that read only the columns the `Expand` starts from, over a `HashAggregate` right above the `Expand` whose condition is empty, the `Expand` gives each input row once with its number of matches (`PLAN_COUNT_PER_ROW`), no row for none unless it is optional, and the `HashAggregate` sums them. The same pass turns such a count over a node `Scan` of every node or of one label, without child, predicate or property columns, in a statement that writes nothing, into `plan_scan.count`: the `Scan` gives the store's exact node count for the label and the items sum it. For a directed expansion from all nodes without endpoint tests, a counted relationship `Scan` reads `STAT_RELS` for the graph or one type at the statement snapshot. Two mandatory adjacency expansions of one directed type from a node scan can use `PLAN_PARAM_COUNT_PAIR` when the only uniqueness test compares their relationships and the middle node has no filter or all three nodes require the same single label. A count of every row over an inner `HashJoin` sets `plan_join.count`: the join keeps its pair columns, gets one integer column after them, and the items sum that column. Between the `Aggregate` and a `Scan` or a `HashJoin` whose rows it counts, a `Project` whose items are all plain columns is passed over and leaves the plan with the rows: the ordering puts one above a join whose sides it swapped, and a count that reads no column does not see it. Over an `Expand` the rule passes a column-only `Project` only when the count reads no column.

- In read-only statements, `MultiwayExpand` and `ExpandInto` use observed work even when the estimate is small. A `MultiwayExpand` starts using adjacency arrays at input row `1 + floor(relationships / 256)`. A single label on its output node can be tested at the intersection.
- Outside an inner `Apply`, a single unfiltered, unordered `count(DISTINCT value)` without group keys under the default comparison rules projects the argument, runs `HashDistinct` and counts non-null values. The last aggregate gives zero on empty input. For a mandatory directed adjacency expansion directly over a node scan, projecting just the start node allows a count of the matching sources. The scan visits each source once. The count pass visits the lower filters first, so this rule can see the final endpoint comparison.

## Physical choices at run time

- Stage cuts and degree of parallelism: 10-operators.md.
- Access paths are fixed at planning. A `Seek` performs one bounded batch of point lookups (at most one batch of keys, sorted by storage order), and a `Scan` reads one bounded key range. Neither switches to the other at run time.
- A running statement is never planned again. Because every operator spills, a bad estimate costs time, not correctness.

## Determinism

- The physical plan is a function of the bound logical plan, its `plan_sem`, the constants and flags in `opt_env`, and the exact counts and `KS_HIST` rows read at the snapshot. It depends on nothing else: not on the grant, `N`, the SipHash key of the open, pointer values, timing or parameter values.
- Every choice among candidates breaks ties by a stable ordinal: the pattern-element ordinal from the binder, then the operator kind, then the edge ordinal. No list that a rewrite or the ordering walks follows a hash table, and the scope index of 13-parser-binder.md is never walked.
- Costs are doubles, computed in one fixed order for each operator in files compiled with `-ffp-contract=off`, and clamped to `[0, 10^300]` after every multiplication, so neither infinity nor NaN appears.
- `ANALYZE` samples by SipHash-1-3 under a fixed key compiled into the library, so the same snapshot gives the same `KS_HIST` bytes after any reopen and at any `N`.
- Two plans of one statement give the same result only up to the freedom that the language gives (invariant 1). Two runs of the same plan give the same result at every grant and `N` (see 10-operators.md, invariant 1).

## Plan cache

- Each prepared statement keeps its last plan (13-parser-binder.md). An index created or dropped changes the catalog version, so the next execution compiles again and a kept plan never names a dropped index.
- A kept plan holds the bound logical plan and the physical plan, a new tree beside the logical one in the same arena. An execution loads both into its own arena and runs `opt_fresh_step` over them. When the plan is stale, the statement is compiled again from its text and the new plan replaces the kept one.
- A physical root carries the list of exact counts that its estimates used: `(stat, subject, value at compile)`, one per start point and per expanded type and target label, plus the name record of each unknown name it met. The plan is stale when one count `b` read now and its recorded `a` satisfy `max(a + 1, b + 1) > 4 × min(a + 1, b + 1)`, or when an unknown name now has an id at the snapshot (`store_name_find`).
- A front end leaves every label, type and property key in the plan by its name. opt looks up a label's or type's name at the snapshot when it counts it. It records the count under the id when the dictionary has the name, and under the name record only when it does not.
- An `ANALYZE` never makes a plan stale.
- Parameters never enter estimates: an equality with a parameter has selectivity `1 / distinct`, and a range with a parameter has the range default. A kept plan is valid for every value of the same type vector, and the first value seen never shapes it.
- Literals do enter estimates through histograms and most common values. The literal and parameterized forms of one statement therefore bind to the same logical plan and may get different physical plans.

## Advice

The optimizer takes no advice: there is no advice callback, no reserved field in `opt_env`, no advice keyspace and no advice setting (D-EXT). Every choice goes through one function, `opt_pick`, which takes the legal candidates in ordinal order and returns one by its rule.

## Settings

The optimizer has no setting that a database user can change. The api passes these constants (`run_costs` in `src/api/api_stmt.c`) and flags in `opt_env`:

| Field | Value |
|---|---|
| `opt_costs.t_rand_us` | 100 |
| `opt_costs.seq_bytes_per_us` | 3 GiB/s |
| `opt_costs.write_bytes_per_us` | 2 GiB/s |
| `opt_costs.t_row_stream_us` | 0.05 |
| `opt_costs.t_row_sort_us` | 0.2 |
| `flags` | 0; only the oracle tests set `OPT_REWRITES_OFF` |

## Interface

```c
/* opt.h — layer 12. Compile task, except the Analyze operator, which runs in a statement. */
enum : uint32_t {
    OPT_REWRITES_OFF = 1u << 0, /* binder order, binary cycle plans, logical access paths: the oracle plan */
    OPT_PASS_MAX = 8,
    OPT_MULTIWAY_RANGES = 4,
    OPT_STALE_FACTOR = 4,
    OPT_SAMPLE_ROWS = 1000000,
    OPT_HIST_BUCKETS = 64,
    OPT_HIST_MCV = 16,
    OPT_HIST_ROW_BYTES = 56,
};

/* Sampled statistics in KS_HIST; exact counts are the STAT_* of store.h. */
enum : uint8_t {
    HIST_PROP = 1,          /* key, type class, element kind */
    HIST_DEGREE = 2,        /* label (0 any), type, direction */
    HIST_TRIPLE = 3,        /* source label, type, target label */
    HIST_PRED_DISTINCT = 4, /* predicate, 1 subject or 2 object */
    HIST_CLUSTER = 5,       /* keyspace, key */
};

/* Device and row constants; all positive and finite. */
struct opt_costs {
    double t_rand_us;           /* 100 */
    double seq_bytes_per_us;    /* 3 GiB/s */
    double write_bytes_per_us;  /* 2 GiB/s */
    double t_row_stream_us;     /* 0.05 */
    double t_row_sort_us;       /* 0.2 */
};

struct opt_env {
    struct txn *txn;                /* snapshot for counts, KS_HIST and the catalog */
    struct run_ctx *run;            /* the compile task's: KS_HIST iterators take their slab from its account */
    uint64_t graph;
    const struct opt_costs *costs;
    uint32_t flags;                 /* OPT_REWRITES_OFF */
    uint32_t pad;
    const struct exec_funcs *funcs; /* the statement's registry, or null: no rewrite then reads a call's function */
};

struct opt { alignas(8) uint8_t state[512]; }; /* zeroed is closed */

/* The logical plan must have passed plan_validate and plan_place_eager; it stays unchanged. */
cn_status opt_open(struct opt *o, struct plan_arena *arena, plan_ref logical_root, const struct opt_env *env);
/* One compile turn: at most 256 plan nodes or candidates; returns holding no pin and no open iterator. */
cn_status opt_step(struct opt *o, bool *done);
plan_ref  opt_result(const struct opt *o); /* physical root once done, else 0 */
void      opt_close(struct opt *o);        /* safe zeroed or failed; frees no arena page; never writes the error */

/* A kept plan: rechecks the counts a physical plan recorded. *pos starts at 0 and is UINT64_MAX when done;
   *stale becomes true when one count moved past OPT_STALE_FACTOR or an unknown name now resolves. One turn per call. */
cn_status opt_fresh_step(struct plan_arena *arena, plan_ref physical_root, struct txn *txn, uint64_t graph, uint64_t *pos,
                         bool *stale);

/* Registers the Analyze operator (PLAN_OP_ANALYZE) with exec_op_register; api, before workers start. */
cn_status opt_register(void);
```

Errors of `opt_step` and `opt_fresh_step`: the arena errors of 12-plan.md, the storage errors of `store_stat_estimate` and `store_iter_*`, `CN_ERR_CANCELLED`. A failed step leaves nothing pinned; the caller closes `opt` and the statement fails with phase compile. `opt_close` frees nothing in the arena: the arena belongs to the compile. `CN_WAIT` never comes out of `opt_step`. An `opt_fresh_step` that fails is neither fresh nor stale: it returns the error and the kept plan stays. A step reads statistics with at most 4 arena pages pinned, so `store_iter` and `buf` keep the rest of the task's 12 frames.

## Data structures

| Structure | Size |
|---|---|
| `plan_card` (12-plan.md) | 24 bytes: estimate, lower, upper (doubles) |
| `KS_HIST` histogram row | 56 bytes (`OPT_HIST_ROW_BYTES`): 40-byte bound key prefix, 8-byte rows at or below the bound, 8-byte distinct estimate; one validator for writer and reader; pads and unused fields zero |
| Recorded count | 40 bytes in the arena: stat, pad, subject, value at compile, or a name record for an unknown name |
| `struct opt` | 512 bytes |

## Invariants

1. With rewrites off, optional indexes dropped and statistics deleted, every statement returns the same result as with all three present, up to the freedom that the language gives: row order where none is defined, which rows a `LIMIT` or `SKIP` without a total order keeps, the element order of `collect()` and first-occurrence `DISTINCT` over unordered input, and the outcome of a `SEQUENCE` write over unordered input. The oracle compares bags. For a `LIMIT` without a total order, it checks the row count and that every row belongs to the unlimited result. The conformance cases, whose expected tables leave no such freedom, compare exactly.
2. The optimizer's memory is bounded by the compile window. It produces a plan for any query size, by one search method.
3. Estimates influence cost only. No row limit, memory size or early stop is derived from an estimate.
4. Each physical operator records its estimate, both bounds and the statistics used. `EXPLAIN` shows the estimate.
5. The physical plan depends on no input that Determinism does not name.
6. Every physical operator's read and write sets are those of the logical operators it implements, plus the `INDEX` reads of the index it uses.

## Memory and spill

Working lists are in the compile window and the paged arena. `ANALYZE` uses the statement's grant and the external sorter.

## Failure modes

| Failure | Result |
|---|---|
| Statistics missing or stale | Fallback rules above |
| `KS_HIST` or `KS_STATDELTA` read fails (I/O, corrupt page) | The statement fails with that error, phase compile; never a silent default |
| Cancelled while optimizing | `CN_ERR_CANCELLED`, phase compile, checked at every turn |
| `CN_ERR_NO_FRAME` while pinning | Internal: unpin all, restart the step from references |
| Arena page lost or another arena's | The arena's error; the compile fails |
| `ANALYZE` fails, is cancelled or meets `CN_ERR_TEMP_FULL` | The statement fails and rolls back; the old statistics stay |

## Tests

- `u_opt_cycle_multiway`: `EXPLAIN` of a typed triangle and a typed 4-clique shows `MultiwayExpand` for each node bound from two or more ranges. A triangle with an untyped, undirected, multi-type or variable-length edge, and any pattern with rewrites off, shows `Expand` and `ExpandInto` for that node.
- `u_opt_cycle_wide`: for a node bound from 6 typed ranges, the 4 smallest go in `MultiwayExpand` and 2 are checked by `ExpandInto`, with ties broken by edge ordinal.
- `u_opt_uniquerels_reorder`: after a 3-relationship pattern is ordered from its last element, `UniqueRels` sits where the last relationship is bound, and a `PathSearch` gets the relationships bound below it.
- `u_op_path_start` in `unit_api_engine` checks that the starting node's property is filtered before a named path is walked, and that tests of the path itself see the constructed path.
- `u_opt_path_bindings`: a path ordered after a reorder fills its target, path and two bindings (one with `PLAN_PATH_BIND_ONE`) in new columns. A predicate over the end alone sets `end_predicate`; one over the path or a binding does not. Its row and path predicates read the new columns, with the move's own target kept. A path of direction-0 moves keeps its input's row count.
- `u_opt_optional_expand`: a left `Apply` over `Project`, `Filter`, `Expand` and `Argument` compiles to one optional `Expand` with a condition and no `Apply`, `Argument` or `Filter`. The `Apply` stays with rewrites off, when it is mandatory, and when the `Project` is not the added columns in order.
- `u_opt_hash_group`: an `Aggregate` with a key and `count`, `min` or `min` with `DISTINCT` compiles to `Aggregate` over `HashAggregate`, and a whole-row `Distinct` to `HashDistinct`. The sort-based operators stay with rewrites off, for a `DISTINCT` `count`, for `collect`, and inside an `Apply`'s inner side.
- `u_opt_join_filter`: an equality join with one more condition compiles to a `HashJoin` with a predicate and no `Filter` above. With rewrites off, the `Filter` stays.
- `u_opt_adjacency` checks the flag on read-only two-hop matches and closing edges, including both `ExpandInto` operators above a `MultiwayExpand`. A write disables the flag.
- `u_opt_far_label`: a label `Filter` on an `Expand`'s far node compiles into the `Expand`'s far label with the cache flag and no `Filter`. With rewrites off the `Filter` stays, and with a second conjunct one `Filter` stays.
- `u_opt_count_rows`: a count over an `Expand` compiles into a counted `Expand` with one column and a `row count sum` item, also for a count of the far node and for two counts. A `UniqueRels` between them becomes the `unique` list. A count of an input column, another aggregate, a group key or rewrites off keep the rows.
- `u_opt_count_scan`: a count over a labelled or an unlabelled `Scan` compiles into a counted `Scan` with one column. Another aggregate, a group key, a predicate, an `AND` of labels, a write in the statement or rewrites off keep the scan.
- `u_opt_count_join`: a count of every row over an equality join, with and without a second condition, compiles into a counted `HashJoin` with one integer column after the pair's. A count of a column, another aggregate, a group key or rewrites off keep the pairs.
- `u_opt_count_join_swapped`: the ordering makes the smaller side of an equality join the left one and adds a `Project` for the column order. The count still compiles into a counted `HashJoin`, and no `Project` stays between it and the `Aggregate`.
- `u_opt_apply_chunk_mark`: a `Join` created inside an `Apply` marks one outer row per chunk, and an inner `Sort` keeps the outer-row id first.
- `u_opt_aggregate_input`: an `Aggregate` with a key, or with a `DISTINCT` or ordered item, gets an `AggFanout` and a combining `Sort` on every column before `STATE` below it, both with columns and a physical record. One with neither keeps its input.
- `u_opt_fanout_constant_args`: the combining `Sort` keys on the value column only when an item is `DISTINCT` or ordered, and on the ordinal otherwise.
- `u_opt_eager_stable`: a write of a property that a full-text index covers, or of every key, names that index once in its write effects. A second `plan_place_eager` on the physical plan adds an `Eager` only for the `KS_KEY` case (a `Seek` on an index read that crosses a `SET` of the indexed property, declared as `(PROP_KEY, k)` or `(PROP_KEY, ANY)`). A `SET` of a key that no index covers adds none.
- `u_opt_pushdown_error`: a condition on the first node that divides stands above the `Expand`, with only a hint below it; a comparison of a property stands below.
- `u_api_answers_guarded_error`: `MATCH (a)-->(b) WHERE 1 / a.x > 0` on a node with `x = 0` and no relationship returns no error, and the same over a scan, a second hop, a path, a join, an optional match and `EXISTS`.
- `u_api_answers_guarded_zone`: a division guarded by a condition that zone maps decide does not run on the leaves they rule out.
- `u_api_answers_id_list`: an `IN` list that names one node by number, by text, by float and twice gives the node once.
- `u_opt_limit_sort`: `Limit` with ties over `Sort` remains, without ties it becomes `TopK`.
- `u_opt_sort_elim_nulls`: `ORDER BY n.x` with an index on `x` and nodes without `x` keeps a `Sort`.
- `u_opt_plan_deterministic`: one statement compiled 101 times gives the same physical plan each time.
- `u_opt_pick_order`: candidates presented in every permutation give one choice, and the 100x and 2x branches are each reached alone.
- `u_opt_cost_finite`: a `*1..60` path at degree 1,000 and a 60-relation cross product give finite costs and a plan.
- `u_opt_pass_cap`: a plan that needs a ninth pass gives the same result plan every time.
- `u_opt_fresh_counts`: a plan compiled on an empty label is stale after 1,000 nodes; one compiled at 1,000 is fresh at 3,000 and stale at 5,000; `ANALYZE` alone never makes it stale; with a read fault it returns the error and is neither fresh nor stale.
- `u_opt_turn_bound`: each `opt_step` handles at most 256 nodes or candidates and returns holding no pin.
- `u_opt_no_frame_restart`: a step that meets `CN_ERR_NO_FRAME` restarts and gives the same plan.
- `f_opt_sweep`: a fault at each fallible call of the optimization of a 12-relation cyclic pattern with an index, a `SET` and an `OPTIONAL MATCH`, on `os_sim`; arena extents, frames and slabs return to their start; the next compile succeeds and gives the same plan as a clean run. The same plan compiled at each temp limit of 1 to 256 extents fails with `CN_ERR_TEMP_FULL` or gives the clean plan.
- `u_opt_ids_past_2_32`: labels, types, keys and indexes above 2^32 that differ below only in the high bits give different estimates.
- `u_opt_compile_cancel`: cancel during ordering of a 1,000-relation pattern returns `CN_ERR_CANCELLED` within one turn, with the arena intact for close.
- `u_opt_hist_row`: a `KS_HIST` bucket row encodes and decodes to the same fields, and a row of any other length is refused.
- `u_opt_hist_selectivity`: with `KS_HIST` rows for a property, equality, range and missing-value filters take their selectivity from the buckets and most common values, and the estimate is marked as from a histogram. A failed read of those rows fails the compile.
- `u_stats_analyze_store`: `ANALYZE` through exec on the real store writes the exact `HIST_TRIPLE` count of each `(source label, type, target label)`, the `HIST_DEGREE` headers and the `HIST_PROP` header. A second run deletes and puts the same keys in one statement and leaves the same rows, apart from the commit number.
- `u_opt_cluster_pages`: 1,000 lookups into 100 leaves cost 100 pages at `c = 1`, 550 at `c = 0.5` and 1,000 at `c = 0`; a key without a `HIST_CLUSTER` row reads `c = 1`, a row of 40 pairs with 10 shared reads 0.25, and a row of the wrong length or with more shared pairs than pairs is corrupt.
- `u_opt_card_rules`: label expressions `:A`, `:A|B`, `:A&B`, `!A` and an unknown name, equality, range and `IS NULL` filters, and `Expand` in each direction, optional and to a bound node, give the estimates and bounds of Cardinality rules from exact counts alone.
- `u_exec_lang_id_seek` (tests/unit/exec_lang): `id(n) = value` with a constant or a parameter reads the node with a `Seek` on `KS_NODE` and no `Scan`: under a `Filter` right above the node's `Scan` (once per input row when the `Scan` has a child), after the conjunct moved below the cross products and expansions that only pass the node on, and as a start of the join ordering, which costs it as one point read; the `Filter` stays, with the `Scan`'s labels, a float equal to the id finds it, and a value that is no id gives no row.
- `u_opt_equi_join`: `a.k = b.k AND a < b` over a node `Scan` with a child gives an inner `HashJoin` keyed on the property, with its right key over the pair row, the rest as a `Filter`, and no `Sort`. With rewrites off, the nested `Scan`s stay.
- `u_exec_lang_equi_join` (tests/unit/exec_lang): `MATCH (a:A), (b:A) WHERE a.age = b.age ...` runs as a `HashJoin` and no cross product. 30 pairs with 30.0, a node without `age` pairs with nothing, and an expression of one side (`a.age + 5`) is a key. A `toFloat` NaN pairs with nothing, `[null]` does not pair with `[null]`, and a map with a null value pairs with nothing.
- `u_opt_eq_key_modes`: Gremlin `has('x', 1)` served by a `Seek` also returns a stored `1.0`. An openCypher equality on a 500-byte string served by a `Seek` keeps its residual `Filter`, and the `Seek` names the index's catalog id and the statement's graph. SPARQL `FILTER(?a = ?b)` planned as a key join pairs `1` with `1.0e0`. An openCypher join never pairs NaN with NaN.
- `u_api_seeks_equal`, `u_api_seeks_range`, `u_api_seeks_tuple`, `u_api_seeks_writes` (tests/unit/api_engine): each statement gives its hand-written rows on a database with the index and on one without, and takes the `Seek` where it is there. Equality, list, range and prefix over null, a missing property, 1 and 1.0, NaN, mixed types, keys cut in the index and repeated list items; keys of an input row; composite indexes and keys; elements made or changed by earlier rows, earlier statements of the transaction, and a rollback.
- `u_api_seeks_failing_key`: a key, a list item, a range end and a prefix whose evaluation fails for some input rows, over nodes and relationships: the error where an element is left to compare, also one without the property, no error where other conditions removed them all, and `MERGE` on a computed key takes the `Seek`.
- `u_exec_lang_cross_conditions` (tests/unit/exec_lang): `MATCH (a:P), (b:P)` with conditions on each node, comparisons, lists, prefixes, null tests and arithmetic: no `Join` has a bare `Scan` on its right side; a division by zero on the joined node fails when there is a pair and not when the other side is empty.
- `u_api_seeks_rel`: a relationship index in both directions, with uniqueness, an undirected pattern, a self-loop, input rows, and changes in a transaction.
- `u_opt_rel_start`: a pattern of two relationships with an equality on an indexed property of the second starts with a `Seek` on that relationship in either direction, and with a `Scan` when the second is undirected.
- `u_exec_lang_distinct_ends`, `u_exec_lang_distinct_rows`, `u_exec_lang_late_reads`, `u_exec_lang_grouped_counts` (tests/unit/exec_lang), `u_api_grouped_counts`: the rows of each rewrite and the shape of its plan, and statements next to it that must keep theirs.
- `u_opt_seek_named_in`: a label and a key held by name in the plan resolve at the snapshot and get a `Seek` on their index; `p IN` a list of parameters and `p IN $list` get a `Seek` marked `PLAN_NODE_SEEK_EACH`; a name the dictionary lacks keeps the `Scan`.
- `x_opt_rewrites_off_equal`, `x_opt_no_index_equal`, `x_opt_no_stats_equal` (`tests/unit/api_oracle/optimizer.c`): seeded random graphs and statements, reads and writes, give the same bag of rows with the rewrites on and off, with the indexes and once they are dropped, and before and after `CALL db.analyze()` (invariant 1). The statements have the shapes the rules rewrite: index seeks by a constant or by a row, sorts with a limit, distinct rows and end nodes, and counts by node. `CN_ORACLE_SEED` and `CN_ORACLE_ROUNDS` make longer runs.
- `u_opt_left_join_card`: left join, mark and semi bounds (ladybug#1409 shape).
- `u_opt_big_pattern`: a 27-hop pattern and a 60-relation star are planned at a 32 MiB limit with the compile window of 2 slabs, in turns of at most 256 plan nodes, with at most 8 arena pins (kuzu#5883 shape).
- `u_opt_limit_filter`: `MATCH (n) WHERE n.flag RETURN n LIMIT 1` where the scan's first row fails the predicate and its second passes returns the second row; the plan keeps `Limit` above `Filter`, and the same for `Expand` and `UNWIND`.
- `u_opt_limit_no_blocking`: `OPTIONAL MATCH … LIMIT 46` on the ladybug#1699 shape reads a bounded number of pages.
- `u_opt_no_assumed_unique`: a property named `id` without a constraint is not treated as unique (ladybug#1364 shape), and a uniqueness constraint does not remove a `DISTINCT`.
- `u_opt_apply_outer_row`: an `Apply` whose inner side is an aggregate over a sort, filter, unwind and argument compiles to that chain. Each inner node carries the outer row's id first and is one column wider.
- `u_opt_cols_most_read`: a wide projection puts the columns read most often first: 550 three times, 599 twice, 3 once, then the rest in column order.
- `u_opt_multiway_named`: a triangle over relationships named `KNOWS` compiles to one `MultiwayExpand` whose range holds the id the name resolved to; a name the dictionary lacks gives no range and an `ExpandInto`.
- `u_opt_sort_input`: a sort under a write and a projection carries its key and only the columns that are read above it.
- `x_opt_relations`: relations between two wordings of one query: a filter and its complement and its null part make up the unfiltered rows, a filter in `WHERE` or after `WITH`, `*1..3` against the union of the fixed lengths, a literal against a parameter, and a pattern written from either end. A relation that is wrong on purpose has to be reported.

## Lessons applied

14 (no assumed index), 28 (memory in cost, compile budget, greedy ordering).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X16 join methods | 10-operators.md | `HashJoin` for inner joins with keys, sort-merge for the others |
| X27 exhaustive join search (dynamic programming over connected subgraphs within a memo budget, greedy beyond it) | Add it only if a benchmark query is more than 2x slower than its best order and the search fixes it | Greedy ordering |
| X28 device calibration at creation | Add it only if the fixed constants pick a worse access path than measured constants would on two different test drives | Fixed constants |
| X14 `t_row` constants | Replace them by measured ones | The constants above |
| X9 zone-map value: skip rate on property columns in load order and random order | Keep kinds 1–3 on a column class only where they skip at least 10% of leaves on a benchmark filter | All kinds on |
| X15 intersection threshold on paged adjacency | Value where gallop first beats merge by 10% in wall time on the test drive | 32 |
| X25-sampling: histogram error on the analytical benchmark data | Raise the sample only if the q-error of a benchmark filter exceeds 4 | 1,000,000 rows |
| X25-refresh: automatic `ANALYZE` when an exact count moved by more than 20% | Add it only if stale histograms pick a plan more than 2x slower on a benchmark query after a load, and the refresh costs less than 5% of load time | `CALL db.analyze()` only |
| X30 `Seek` to range `Scan` switch when a batch touches more than one leaf in four of a range | Add it only if it cuts a benchmark query's time by 10% and `x_opt_rewrites_off_equal` still passes with the switch forced both ways | Fixed access path |
