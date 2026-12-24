# openCypher conformance definition and test plan

## Responsibilities

- State exactly what "100% of openCypher" means for Constellation, so that it can be tested and the claim cannot drift.
- Fix the precedence between the sources, the decision for every known conflict, and a named test for every feature that no TCK case covers.
- Define the harness rules and the gates.

The behaviour of clauses, patterns, paths, expressions and temporal values follows the openCypher specification, its CIPs and its grammar. This file adds the decisions and the tests.

## Profile

- Pin: openCypher repository commit `677cbaf` (tag 2024.3): `tck/`, `grammar/openCypher.bnf`, `cip/1.adopted`, `cip/2.testable`, `cip/0.baseline/openCypher9.pdf`. Moving the pin is an architecture change with a recount.
- Precedence when sources disagree: 1 the TCK, 2 the newest adopted CIP that speaks to the point, 3 testable CIPs, 4 the grammar, 5 the Cypher 9 PDF. openCypher does not state an order. This one is Constellation's own and is printed in the conformance report.
- Features that the grammar takes from GQL without defining their meaning (quantified path patterns, path search prefixes) have the semantics of 10-operators.md and are listed as "defined by Constellation" in the report.
- Not openCypher, implemented as named Constellation extensions (D-CYPHEREXT): `FOREACH`, `CALL { }` subqueries, `COUNT { }`, `COLLECT { }`, `LOAD CSV`, index and constraint commands, `elementId()`, vector and full-text procedures.
- Index and constraint commands take Neo4j 5's syntax: `CREATE INDEX [name] [IF NOT EXISTS] FOR (n:L) ON (n.p, ...)`, the same with `()-[r:T]-()`, `CREATE CONSTRAINT [name] [IF NOT EXISTS] FOR (n:L) REQUIRE n.p IS UNIQUE` (or `(n.p, ...) IS UNIQUE`), `CREATE FULLTEXT INDEX [name] [IF NOT EXISTS] FOR (n:L) ON EACH [n.p, ...] [OPTIONS map]`, `CREATE VECTOR INDEX [name] [IF NOT EXISTS] FOR (n:L) ON n.p [OPTIONS map]` (or `ON (n.p)`, one property), both also with `()-[r:T]-()`, and `DROP INDEX name [IF EXISTS]` for an index of any kind, `DROP CONSTRAINT name [IF EXISTS]`. A constraint also takes `n.p IS NOT NULL` (one property), and `IS NODE KEY`, `IS RELATIONSHIP KEY` or `IS KEY`; a write that leaves a required property missing fails with `CN_ERR_CONSTRAINT`. `OPTIONS` takes any expression of a map, parameters included, read when the command runs: its one key `indexConfig` holds the index's settings of 18-search.md, "Declaring an index". An unnamed object is named `index_`, `fulltext_`, `vector_` or `constraint_`, the label and the property names joined by `_`. A command is a query of its own and runs only as an autocommit statement.
- `id()` is part of the profile (PDF p66–69, and the Cypher 9 CIP, which lets it return any value unique among nodes and among relationships). Its values are those of 06-model.md: the node id for a node, the exact identity integer for a relationship. Neither the grammar nor the TCK contains them (the grammar file has no `FOREACH`, `LOAD` or `MANDATORY` production). `MANDATORY MATCH` is in the PDF only and is implemented from it.
- Name: product text says "implements openCypher 9 at TCK 2024.3" and never calls the language or the product "Cypher" or "openCypher" (NOTICE). Extensions are called extensions.

In a `SET` item, the first top-level `=` separates the target from the entire value expression. Parentheses may enclose the base of a property access, as in `(n).p`. A parenthesized property or label target is a syntax error.

## Conformance claim

The claim "openCypher: all 3,897 TCK cases and the full feature list pass" may be made only when all of these hold on the same build:

1. The harness finds exactly 220 feature files, 1,615 definitions and 3,897 expanded cases. Any other count fails the run before a case executes.
2. All 3,897 pass, Graph5[2] (tagged `@ignore` upstream) among them. Any skipped case, any unexpected pass or any pass with a note counts as a failure.
3. Every test of "Behaviour without a TCK case" and of the conflict table passes.
4. 1 to 3 hold at `N` ∈ {1, 2, 3, 4, 16}, at limits 32 MiB and 4 GiB, with rewrites on and off, and with spilling forced (grant fixed at `G_MIN`).
5. The report lists the precedence, every conflict decision, the two inferred write rules, and the unexplained difference from Grafeo's count (3,927 against 3,897).

Graph5[2] (`r:T2` on relationships, which an upstream comment says does not work in Cypher) is run and must give its expected table.

## Harness rules

- Rows compare as a bag unless the step says `in order`. `ignoring element order for lists` applies to nested lists and combines with `in order`.
- The column names are the exact query text of the projection.
- Integer and float cells are different types. Float cells compare numerically, so `-0.0` matches `0.0`. Temporal values are compared through their canonical text.
- Side effects are the eight net counters that the harness computes from graph snapshots taken before and after, never from engine counters. `+labels` and `-labels` count distinct label names in the graph. A changed property is +1 and −1. An error leaves all eight at zero.
- Errors match type, phase and detail. `any time` and detail `*` are accepted where a step uses them.
- Parameters, procedures registered from tables (with typed signatures), `Background`, named graphs (`binary-tree-1`, `binary-tree-2`) and setup steps after `And` are supported.
- Each case is run in a fresh database, in a child process, through the C API. A crash is considered a failure of the case.
- The full matrix of claim rule 4 runs before a release (D-MATRIX).

## Conflict decisions

Where the TCK speaks, it wins.

| Conflict | Decision | Test |
|---|---|---|
| `MERGE` with two `ON` actions; undirected `MERGE` | Accept (TCK) | Merge8[1], Merge5[7,11–13] |
| Comments | `//` and `/* */` | WithOrderBy4; `u_api_engine_cypher_decisions` |
| Names starting with `_` | Accept | Create4[2] |
| Reserved words as names | Reserved for variables, functions and parameters; allowed as labels, types and keys; allowed in backticks | `u_api_engine_cypher_decisions` |
| Mixing `UNION` and `UNION ALL` | `InvalidClauseComposition` | Union3[1,2] |
| Precedence | CIP2021-08-10: chained null tests, string predicates before null tests, several unary signs, label tests at level 11 | Precedence1–4; `u_api_engine_cypher_decisions` |
| Pattern predicates outside boolean positions | `UnexpectedSyntax` | Pattern1[22–24] |
| Read-only query without `RETURN` | Syntax error (PDF) | `u_api_engine_cypher_decisions` |
| Read clause directly after a write clause | Accept (grammar) | `u_api_engine_cypher_decisions` |
| `\U` escape | 6 hex digits (grammar) and 8 hex digits (PDF) both accepted when the value is a valid code point | `u_api_engine_cypher_decisions` |
| Octal | `0o` only; a leading `0` followed by digits is a decimal literal error (`InvalidNumberLiteral`) as in Literals2–3 | Literals2[11], `u_api_engine_cypher_decisions` |
| `MANDATORY MATCH`, constraint commands | `MANDATORY MATCH` per PDF: `CN_ERR_ENTITY_NOT_FOUND` if an input row has no match, and no error with no input rows; constraint commands are extensions | `u_api_engine_cypher_decisions` |
| Parameter as whole property map in `MATCH` and `MERGE` | `InvalidParameterUse`; allowed in `CREATE` | Match1[6], Merge1[16], `u_api_engine_cypher_decisions` |
| Parameter names starting with a digit | Accept | ReturnSkipLimit1[6] |
| Missing implicit `CALL` argument | `ParameterMissing` at compile time | Call1[11] |
| `toBoolean` on other types | `TypeError` for list, map, float, entity; strings in any letter case; other strings give null | TypeConversion1[5], `u_fn_convert` |
| Subquery in `MERGE` property values that reads a variable the same `MERGE` introduces | `UndefinedVariable`, as for `CREATE (a {x: a.y})` | `u_cypher_bind_merge` |
| Subquery that reads a comprehension, quantifier or `reduce` variable | Runs inline at each evaluation, with the variables it reads as `Argument` columns; the outermost comprehension is computed in a `Project` of its own that holds it, which beside an aggregate is a grouping key | `u_cypher_bind_inline` |
| Path with a selector, `shortestPath`, `allShortestPaths` or a quantified part | One `PathSearch` from its first node to its last, in `TRAIL` mode, selecting per start and end node; `*` on a group is zero or more, `+` one or more, `{m,}` and `{,n}` leave the other bound open, `{m,n}` with `m > n` matches nothing; a parenthesized part without quantifier binds single elements; a node written right next to a parenthesized part is the same node as the part's end, with no relationship between; inside a group every variable is the list of its elements in path order | `u_cypher_bind_search` |
| `shortestPath(...)` or `allShortestPaths(...)` as an expression | A sub-plan like a pattern comprehension: its one search, with a path column even without a name, collects its paths; `shortestPath` takes the head of the list, or null, and `allShortestPaths` keeps the list | `u_cypher_bind_search` |
| Test inside a searched path | A test of one element, or of one relationship and the nodes on its two sides, runs on that move of the search; a test over more elements of a group holds for every repetition, at the end, over the group's lists, so it holds when the group repeats zero times, the group's first element taking a hidden binding to count them when none is named; the first node's tests and the `WHERE` conjuncts of the `MATCH` that read a search with a selector are tests of that search too; a subquery in a test runs inline in the search; the other comma patterns are matched first, and a search goes after the searches whose variables its tests read, so its tests read them as input columns; another group's variable is its whole list; a group around the test's group is its element of that repetition, and a group nested in it, or another group under a group around both, the list of that repetition, each group telling its repetitions apart by a hidden binding of where each starts; when searches without a selector read each other, the tests of the first one that read the second filter after both, a group's test over every repetition, and searches with a selector that read each other are a semantic error; when a `MATCH` has several paths, a search binds its anonymous relationships to hidden columns, so a later search and `UniqueRels` avoid every relationship of the earlier ones, single or in groups | `u_cypher_bind_search` |
| Subquery beside an aggregate | Runs before the grouping and groups on its value; it reads only grouping keys that are variables, else `AmbiguousAggregationExpression` | `u_cypher_bind_grouping` |
| List as boolean | Rejected | Boolean1–4 |
| Boolean operands and `coalesce` | Evaluate left to right. False ends `AND`, true ends `OR`, and the first non-null value ends `coalesce`. | `u_exec_lang_return`, `u_api_engine_guards` |
| Property writes | A property holds a scalar or a homogeneous list of non-null scalars. A list of integers and floats widens to floats. Null removes the property. | `u_api_engine_property_types` |
| Numeric aggregates | `avg`, `stDev`, `stDevP` and both percentiles accept decimals and use floating-point values. | `u_fn_aggregates` |
| Durations | Unary minus negates a duration. `sum` and `avg` return durations when all non-null inputs are durations. Mixing numbers and durations is a type error. | `u_api_engine_durations` |
| NaN comparisons | `=` false and `<>` true against any non-null value; `<`, `<=`, `>`, `>=` false against a number and null against a string; ordered after numbers, before null; one group in `DISTINCT` (06-model.md) | Comparison1[8], Comparison2[5], ReturnOrderBy1[11] |
| `=` across types | false; `<` across types null | Comparison cases |
| Paths | Not comparable with lists; a loop equals its reverse | Comparison1[14] |
| `avg` over no values | null | Return6[17] |
| `avg` result type | float | Return6[8] |
| `stDev`, `stDevP` over no values | 0.0 (PDF, the only source) | `u_api_engine_cypher_decisions` |
| Percentile names | `percentileDisc`, `percentileCont`; the snake-case names are also accepted | Aggregation6; `u_api_engine_cypher_decisions` |
| Sorting entities | Allowed, by the total order | ReturnOrderBy1[11,12] |
| `SKIP 0`, `LIMIT 0` | Valid | Create6, Delete6, Remove3 |
| Standalone `CALL` combined with clauses | Allowed | Call cases |
| One instant with two zones | Equal and equivalent; sort by instant only (adopted CIP 2016 over testable CIP 2015) | `u_api_engine_cypher_decisions` |
| Date plus duration | Whole days carried out of the time part | Temporal8[1] |
| Temporal text | TCK forms: `+01:00`, zero seconds omitted, offsets with seconds, `dayOfQuarter` | Temporal cases |
| Side-effect counters | Net (TCK); the PDF's per-change counters are offered only as `PROFILE` statistics | Delete4[3], Set4[2,3] |
| Deleted entities | Identity and relationship type readable; properties and labels raise `EntityNotFound` | Return2[14–17] |
| Cypher-9 CIP removals (`<-->`, bound lists, `ON` actions, quantifiers, `reduce`, `=~`, `EXISTS {}`) | Keep all | TCK and "Behaviour without a TCK case" |
| `exists(n.prop)` | Accepted as a synonym of `n.prop IS NOT NULL` (PDF, Cypher-9 CIP) | `u_api_engine_cypher_decisions` |
| `EXISTS {}` body | Full read-only query (2015 CIP and grammar). If `OPTIONAL MATCH` leaves `m` null, `EXISTS { (m)-->() }` is false and its negation is true. | ExistentialSubquery1–3 |
| Grouping CIP examples that contradict its rule | Follow the rule and the TCK | WithOrderBy4[13,14,19,20] |
| Domain errors (`log(0)`, `sqrt(-1)`, `acos(2)`, `cot(0)`, …) | null (PDF, the only source) | `u_api_engine_cypher_decisions` |
| `left`/`right` with null length | Error (PDF) | `u_api_engine_cypher_decisions` |
| "Relevant" `WHERE` predicates during `shortestPath` | Every predicate of the following `WHERE` that refers to the path variable or to variables of its pattern takes part in the search: the result is a shortest path among those that satisfy them. Per-hop predicates become part of the automaton; any predicate over more than one element makes the search enumerate in length order (10-operators.md), and a monotone one only cuts a path where it first fails. Predicates on other variables filter afterwards | `u_exec_lang_paths`, `u_api_engine_path_edges` |

## Two inferred write rules

No source settles these. The expected results are Constellation's, not the TCK's (D-DELETE-CHECK and D-SET-ORDER in decisions.md), and `u_api_engine_cypher_decisions` tells them from the other reading.

- Leftover relationships of a deleted node are checked at the end of the statement: a node deleted in one clause and its relationship in a later one succeeds, and so does `MATCH (n)-[r]-() DELETE n, r` over two relationships; a node with a relationship left fails at runtime and rolls back (Delete1[7]).
- `SET` applies the rows in the input sequence order, and items from left to right, and each reads every earlier write of the statement: `SET n.a = 1, n.b = n.a + 1` gives `b = 2`, and rows that read each other's targets give the result of applying them in that order. Row order between clauses is undefined by the language; Constellation's is the deterministic batch sequence order.

## Behaviour without a TCK case

| Covers | Tests |
|---|---|
| Quantified groups and variable-length paths, group variables as lists, nested groups with `WHERE` | `u_exec_lang_path_quantifiers`, `u_exec_lang_nested_groups`, `u_cypher_bind_path_quantifiers` |
| `ALL`, `ANY k`, `ALL SHORTEST`, `ANY SHORTEST`, `SHORTEST k`, `SHORTEST k GROUPS` | `u_exec_lang_paths`, `u_cypher_bind_search`, `u_path_selectors` |
| `shortestPath()`, `allShortestPaths()`: bounds, parallel relationships, self-loops, equal ends, a `WHERE` on the path | `u_exec_lang_paths`, `u_api_engine_path_edges` |
| `(n:L WHERE …)`, `[r WHERE …]`; label expressions with `&`, `!` and `%`; `MERGE` of a relationship with both ends unbound; `MANDATORY MATCH` | `u_api_engine_cypher_decisions` |
| `OFFSET`, `UNION DISTINCT`, `RETURN ALL`, `count(ALL x)`; octal and hexadecimal literals, `\U` escapes | `u_api_engine_cypher_decisions` |
| `SET n[key]`, `REMOVE n[key]` | `u_cypher_bind_writes`, `u_api_engine_neo4j_forms` |
| `reduce()`, map projection, CASE | `u_exec_lang_lists`, `u_api_engine_reduce_append`, `u_cypher_parse` |
| `stDev`, `stDevP`, percentiles, also over no values | `u_fn_aggregates`, `u_api_engine_cypher_decisions` |
| Mathematical functions and their domain errors | `u_fn_math`, `u_api_engine_cypher_decisions` |
| String functions | `u_fn_strings`, `u_fn_case` |
| `id()`, `keys()`, `properties()`, `timestamp()` | `u_fn_graph`, `u_api_engine_statements` |
| `=~` over the syntax of `java.util.regex` | `x_lang_regex`, `u_fn_regex_syntax`, `u_fn_regex_lookaround`, `u_fn_regex_captures` |
| `toBoolean`, `toInteger`, `toString` of other types | `u_fn_convert`, `u_api_engine_cypher_decisions` |
| Temporal construction, truncation, fields and arithmetic; durations | `u_fn_temporal_construct`, `u_fn_temporal_parse`, `u_fn_temporal_truncate`, `u_fn_temporal_fields`, `u_fn_temporal_arith`, `u_fn_duration` |
| A property read before its node is deleted; `UNION` branches that see earlier writes | `u_api_engine_cypher_decisions` |
| Functions, aggregates and table functions of the host | `u_api_engine_host_function`, `u_api_engine_host_table_function`, `u_api_register` |

## Feature to interface

| Profile feature | Interface |
|---|---|
| TCK procedure steps ("there exists a procedure … with table") | `cn_register_table_procedure` (20-c-api.md) |
| User-defined scalar functions | `cn_register_function` |
| User-defined aggregates | `cn_register_aggregate`, fixed-state or collecting |
| Procedures that return rows computed by the host | `cn_register_table_function` |
| Procedures that write (CIP2015-06-24) | Built-in procedures only (`db.*`, `algo.*`, `fts.*`, `vector.*`); host procedures cannot write. The side-effect flag and the "writes finish before the first row" rule are tested on the built-in ones |
| Parameters of every type, including lists of maps and large values | `cn_bind_*`, `cn_value_writer` (11-values-api.md) |
| Result values of every type, deleted entities in rows, paths | Batch accessors, `cn_value_reader` |
| Error type, phase and detail | `cn_error_code`, `cn_error_phase`, `cn_error_language_code` |
| Net side effects | Computed by the harness from before and after queries; the engine's own counters are in `cn_result_summary` and are not used |
| `=~` | The regular-expression matcher of `exec` (13-parser-binder.md) |
| Named time zones | The embedded zone table (06-model.md) |
| `id()`, `elementId()` | 06-model.md |
| `EXPLAIN`, `PROFILE` | `cn_prepare` flags (12-plan.md) |

A profile feature without a row needs only the parser, the binder and the operators.

## Builtin functions

| Functions | File |
|---|---|
| `size`, `length`, `head`, `last`, `tail`, `reverse`, `range`, `keys` of a map | `exec_fn_core.c` |
| `toString`, `toInteger`, `toFloat`, `toBoolean` | `exec_fn_core.c` |
| `substring`, `left`, `right`, `trim`, `ltrim`, `rtrim`, `btrim`, `replace`, `split`, `STARTS WITH`, `ENDS WITH`, `CONTAINS` | `exec_fn_core.c` |
| `trim([BOTH \| LEADING \| TRAILING] [chars] FROM s)`, `normalize(s [, NFC \| NFD \| NFKC \| NFKD])` | `exec_fn_core.c` |
| `isEmpty`, `isNaN`, `nullIf`, `valueType`, `toStringOrNull`, `toIntegerOrNull`, `toFloatOrNull`, `toBooleanOrNull`, `toStringList`, `toIntegerList`, `toFloatList`, `toBooleanList`, `char_length`, `character_length`, `sinh`, `cosh`, `tanh`, `coth`, `randomUUID`, `timestamp` | `exec_fn_core.c`, `exec_fn_sparql.c`, `exec_fn_time.c` |
| `toUpper`, `toLower`, `upper`, `lower` | `exec_fn_core.c` |
| `abs`, `sqrt`, `exp`, `log`, `log10`, the trigonometric functions, `degrees`, `radians`, `haversin`, `floor`, `ceil`, `round` with precision and mode, `sign`, `e`, `pi`, `rand` | `exec_func.c`, `exec_fn_core.c` |
| `vector(list [, type])` with type `'f64'` (the default), `'f32'`, `'f16'` or `'i8'`, for the vector procedures of 18-search.md | `exec_fn_core.c` |
| `id`, `elementId`, `startNode`, `endNode`, `nodes`, `relationships`, the internal path call | `exec_fn_core.c` |
| `labels`, `type`, `properties`, `keys` of an element | `exec_fn_element.c` |
| `count`, `sum`, `avg`, `min`, `max`, `collect`, `stDev`, `stDevP`, `percentileDisc`, `percentileCont` and the snake-case names | `exec_agg_core.c` |
| `=~` | `exec_fn_core.c`, `exec_regex_parse.c`, `exec_regex_vm.c` |
| Map projection `{.*}` | `cy_scope.c`, `exec_fn_element.c` |
| `date`, `localtime`, `time`, `localdatetime`, `datetime` from maps, text, temporals and the clocks, `truncate`, `fromepoch`, `fromepochmillis`, `duration`, `duration.between`, `inMonths`, `inDays`, `inSeconds`, the accessors and the arithmetic helpers | `exec_fn_time.c`; `transaction()` reads the statement clock |

The functions `trim`, `lTrim` and `rTrim` use the Unicode White_Space property. The search string and replacement in `replace` are literal. An empty search string inserts the replacement before, between and after the characters.

`trim`, `ltrim`, `rtrim` and `btrim` with a second argument remove the characters of that string instead of white space. `normalize` uses the Unicode 17.0.0 decomposition, canonical class and composition tables of `base`, generated by `tools/ucd_gen.py`.

## Neo4j forms

- `x IS [NOT] :: T` and `x :: T` test a value's type: the scalar types, `LIST<T>`, `ANY<A | B>`, `A | B`, `PROPERTY VALUE`, `NOTHING`, `NULL` and `NOT NULL`. `valueType(x)` names the type in the same grammar.
- `n:A|B` and the other label expressions are predicates in any expression. `SET n[key] = v` and `REMOVE n[key]` name the property by an expression.
- `CALL (a, b) { … }`, `CALL (*) { … }` and `CALL () { … }` import the named variables, all of them or none. A named variable must be bound. `OPTIONAL CALL` keeps the outer row with nulls when the subquery returns nothing.
- `CALL { … } IN TRANSACTIONS` is refused with `CN_ERR_UNSUPPORTED`: a statement commits once, at its end.

## Architecture requirements and where they are met

| Requirement | Met in |
|---|---|
| Spillable barriers between clauses; projected values materialized before a later `SET` | 12-plan.md effects; `Eager` in 10-operators.md |
| `MERGE` row by row seeing its own writes | `row_order = SEQUENCE`; visibility rule 1 of 07-mvcc.md |
| End-of-statement `DELETE` check with a spilled deleted-node list | 07-mvcc.md |
| Deleted entities stay in rows | References by identity (10-operators.md) |
| Writes always finish; failed statement leaves nothing | 07-mvcc.md statement atomicity |
| Row order where observed; sequence numbers | 10-operators.md batch sequence numbers |
| Clock fixed per statement | Statement context (06-model.md) |
| Error phases independent of the plan; fixed check order | 13-parser-binder.md |
| One equivalence for `DISTINCT`, grouping, sorting | Normalized keys (04-format.md), `CMP_CYPHER` |
| Dynamic property types | `VAR` vectors and per-block typed vectors |
| `rand()`, `SKIP`, `LIMIT` evaluated once | 10-operators.md |
| Uniqueness per `MATCH`, own scope in predicates and `EXISTS` | `UniqueRels` scopes |
| Bound relationship list followed in order | `PathSearch` rule |
| Full temporal values and zone table | 06-model.md |
| No recursion or fixed limits in parser and values | 13-parser-binder.md |
| Procedure signatures with side-effect flag | Function registry; the four registration kinds of 20-c-api.md; a reading procedure reads every label and property key, so the statement's earlier writes finish before it |

## Interface

The conformance adapter is test code (24-testing.md): `tests/harness/adapters/tck.py` runs each case in a child process and calls the C API through `ctypes`. It reads the feature files of the openCypher repository unmodified.

## Data structures

None in the engine.

## Invariants

1. The expected result of a conformance test never comes from Constellation.
2. A case passes at every configuration of claim rule 4 or it does not pass.

## Memory and spill

Not applicable: the adapter runs outside the engine process. Claim rule 4 forces every case through the minimum grant.

## Failure modes

A count mismatch fails the run before any case is executed.

## Tests

- `c_cypher_tck`: the 3,897 TCK cases.
- `x_cypher_harness_selftest`: the adapter against a tiny in-memory reference that implements the README's comparison rules, including the side-effect counters and openCypher#277's property case.
- `u_cypher_tables`, `u_cypher_quote_name`: the keyword, punctuation and error tables keep their order, and names are quoted with backticks.
- `u_cypher_parse`, `u_cypher_parse_deep`: tree shapes and refusals of the parser, and 20,000-deep nesting parsed in bounded turns.
- `c_cypher_tck_parse`: all TCK statements are parsed or refused as expected by the scenario.
- `c_cypher_tck_bind`: all TCK statements compile to a plan, fail with the error that the scenario expects, or stop at a function or procedure that the registry does not hold.
- `u_cypher_bind_shapes`, `u_cypher_bind_deep`: the plan shape of each clause family, and 20,000-deep expressions and subqueries bound without recursion.
- `u_cypher_bind_graph`, `u_cypher_bind_operator`: every scan, expand, path search, write and procedure call names the session graph, and `CALL db.analyze()` lowers to an Analyze node with write effects; a procedure that reads the graph waits behind an `Eager` for a `CREATE` before it.
- `u_cypher_bind_merge`: a subquery in MERGE's property values runs before the MERGE on the row before it, in the column after that row's, and one that reads a variable the MERGE introduces fails with `UndefinedVariable`; ON actions with a subquery or a computed subject run as writes after the Merge, whose created mark selects each action's rows. A Merge's rows leave the row before it out, so when that row has columns the Merge runs under an `Apply` over an `Argument` that puts them back in front for those writes, and a `Project` above the writes takes them out again.
- `u_cypher_bind_shapes` also holds the rule for an aggregation inside a sub-plan: with no grouping key its `Aggregate` has no key and runs under an `Apply` over an `Argument`, so each outer row gets one row, also over no input; with a key it groups on the outer row's columns too.
- `u_cypher_bind_grouping`: a subquery beside an aggregate runs on the rows before the Aggregate and adds a grouping key that the item reads. Reading a variable other than a grouping key fails with `AmbiguousAggregationExpression`. A subquery in ORDER BY after DISTINCT or an aggregation that reads a variable the projection dropped fails with `UndefinedVariable`.
- `u_cypher_bind_inline`: a subquery, pattern predicate or pattern comprehension that reads a comprehension, quantifier or `reduce` variable runs inline in the `Project` that computes its comprehension. It receives the row and then each variable it reads once, and these stay in front of what a `WITH` inside it keeps. Beside an aggregate, it reads only grouping keys and its comprehension becomes a grouping key. After DISTINCT or an aggregation, it reads only projected variables.
- `u_cypher_bind_start_filters`: a `WHERE` conjunct that reads only a search's start node, or its end node when that node is bound before the `MATCH`, becomes a `Filter` below the search (over the start `Scan`, or on the input). A conjunct that reads both ends or an unbound end stays above. Quantifier tests stay on the moves.
- `u_exec_lang_nested_groups` checks sibling group lists per repetition and a correlated `EXISTS` inside a nested group under `ANY SHORTEST`.
- `u_exec_lang_path_quantifiers`: quantified and variable-length paths end to end, with start and bound-end conditions on ids, parameters and properties.
- `u_cypher_copy_parse`: the accepted forms of `COPY … FROM` (node items with labels, relationship items, list sources, `OPTIONS`, several items) lower to `Result` over `CopyFrom` with the items and options in its record; `copy`, `options` and `from` stay usable as identifiers.
- `u_cypher_copy_errors`: an unknown key, a key of the other item kind, a value of the wrong type, a relationship item with two names and `COPY` beside another clause are each `CN_ERR_SEMANTIC` naming the key.
- `u_cypher_bind_search`: `shortestPath`, `SHORTEST k GROUPS` and `ANY k` map to their selectors; a single repeated relationship uses a loop with hop bounds checked during traversal; a group's `WHERE` over one relationship and its two ends tests that move, and one over two relationships tests every repetition at the end; the `WHERE` parts on a selected pattern join its search and the others filter after it; a subquery in a group's `WHERE` is a sub-plan of the search, read per move or per repetition; a test reading another comma pattern or another search reads its input column, and the plan has no `Filter`; a `MATCH WHERE` subquery and the first node's test of a selected pattern are in its search; a group test naming none of its elements holds at zero repetitions, an unnamed group counting through a hidden binding; a later search avoids the earlier one's single and group relationships, named or anonymous; searches without selectors that read each other filter after both, group tests included, a node next to a group is accepted and two adjacent nodes are a syntax error; `shortestPath` as a value is the head of its collected paths and `allShortestPaths` the list; selected searches whose tests read each other are refused with their code; a test reading a group nested in its own or around it, and a group test of an optional group that holds only another group, are search tests over two position bindings; a later relationship of the pattern is not bound below the search; a quantified `MERGE`, a group variable outside its group, a property of a group variable and a relationship repeated into a `shortestPath` are refused with their codes.
- `u_cypher_bind_writes`: `SET n[k] = v` writes the property its key expression names per row, `SET (expr).k = v` writes to the element `expr` gives, projected into a column, a subquery in CREATE's property values runs before the Create with the created columns after its own, and a key that is not a string or a subject that is not an element fails with `InvalidArgumentType`.
- `u_api_engine_neo4j_forms`: the Neo4j forms of this document end to end, in openCypher and GQL, with their errors.
- `u_fn_neo4j_checks`: the Neo4j functions above, their null and type cases, and `normalize` on 40 combining marks.
- `u_api_engine_deep_statements`, `u_api_deep_text`: a 1,000-hop pattern and a 1,000-deep list run; 100,000-deep text and 10,000 nested subqueries in each language end with a result or an error. Under `b_api_engine` the pattern and the list end within 2 s, and each deep text case within its bound of 1 to 10 s.
- `u_cypher_bind_path_quantifiers`: `all` and `none` predicates over the nodes or relationships of a variable-length path move onto the path search; `any`, `single`, a predicate that reads the start node, and a fixed-length path stay as they are.
- `u_api_engine_cypher_decisions`: what the conflict decisions and the two inferred write rules of this document decide, one statement or refusal each.
- `u_api_engine_path_edges`: a relationship list of one hop, a length past 2^32, a self-loop, and `shortestPath` with equal ends, a lower bound of zero and a `WHERE` on its length.
- `u_api_engine_reduce_append`: `reduce` that appends to a list 100,000 times runs in linear time, and reads the list it has built.
- `u_api_engine_in_parameters`: `IN` with a parameter list of 200 and of 100,000 items, as a value and as an index seek.
- `u_api_engine_index_agrees`: equality, range and `IN` predicates over integers, floats, NaN, signed zeros and lists count the same with an index and without.
- `u_api_engine_unique_merge`: a `MERGE` of a unique value, single or composite, that another open transaction has created is a conflict, and finds the node once that transaction has committed.
- `u_api_answers_far_label`: a plan that starts from the rarer label still tests the label it reaches by expansion.
- `u_api_answers_created_names`: a `MATCH` after a write sees the relationship type and the label that the same statement has just created.
- `u_api_answers_varlen_props`: the property map of a variable-length relationship holds for each hop under `*`, `*1..`, `*2..3`, `*0..`, `*0..1`, `*0` and an empty range.
- `u_api_answers_write_per_row`: a write in a `FOREACH` body or a subquery runs once for each of 5,000 rows read before it, also under a `LIMIT 1`; the same for a Gremlin `addV`.
- `u_api_engine_guards`: a conjunct, a disjunct or a `coalesce` argument that an earlier one decides is not evaluated, so `x <> 0 AND 10 / x > 1` never divides by zero, over one row and over 3,000.
- `u_api_engine_durations`: `sum`, `avg` and unary minus of durations, and the type error of a mix with a number.
- `u_api_engine_property_types`: a node, relationship, path, map, list in a list, or list with a null or mixed types is refused as a property value with `CN_ERR_TYPE` in `CREATE`, `MERGE` and every form of `SET`; a list of integers and floats is stored as floats.

## Lessons applied

24 (pin the suite, a skip is a failure), 25, 26, 27, 40 (naming).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X25-tck at 32 MiB, `N = 1` | Any case that fails only under the limit names a component whose spill path is broken; no threshold | — |
| X25-neo4j comparison of the two inferred rules and the domain-error functions | None: a difference is recorded | D-DELETE-CHECK and D-SET-ORDER |
| X25-count: reproduce Grafeo's 3,927 | If their expansion counts outline rows differently, document it; if it reveals cases that the count misses, the pin's count is corrected | 3,897 |
