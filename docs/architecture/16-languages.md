# GQL, Gremlin, GraphQL and SPARQL

## Responsibilities

- Fix, per language, the pinned version, what is in scope, what is refused by name, the tests, and the exact sentence that Constellation may use to describe its support.
- Show that the storage format and the algebra already hold what each language needs, so adding a front end never changes the file format.

Each front end is a parser, binder rules, function entries and a conformance adapter. None has its own planner, executor or storage.

## Claim rules

1. A claim names the pinned version, the suite and its count, or the feature list, and every exclusion. The wording is fixed below and changes only with this file.
2. A construct is either fully supported or rejected with `CN_ERR_UNSUPPORTED` naming it. Nothing is parsed and ignored.
3. A case excluded because it needs a network or a JVM is counted and listed, and never reported as passing.
4. The documentation lists every row under "Refused by name" below. D-LANGV1, D-GREMLINSCOPE, D-GRAPHQLSCOPE and D-SPARQLSCOPE give the reasons.

## GQL

| Item | Decision |
|---|---|
| Version | ISO/IEC 39075:2024 (GQL), as public material gives it: the openGQL grammar `GQL.g4` with its samples (Apache-2.0) and the openGQL TCK (`downloads/opengql-tck-d5f9e882`). The ISO text is not used. Where that material leaves a meaning open, the front end takes the meaning of 15-opencypher.md or 10-operators.md; each such reading is listed below |
| Algorithms and search | Called through `CALL … YIELD` as in openCypher: the roster of 17-algorithms.md, `fts.*` and `vector.*` |
| In scope | Programs: `SESSION SET GRAPH`, `SESSION RESET`, `SESSION CLOSE`, `START TRANSACTION [READ ONLY \| READ WRITE]`, `COMMIT`, `ROLLBACK`, `AT /`, a closing `;`. Catalog: `CREATE [OR REPLACE] [PROPERTY] GRAPH [IF NOT EXISTS] name (ANY \| LIKE name)`, `DROP [PROPERTY] GRAPH [IF EXISTS] name`, several in one program. `USE` a graph name, `CURRENT_GRAPH` or `HOME_GRAPH`. Queries: `MATCH` and `OPTIONAL MATCH` with match modes (`DIFFERENT EDGES`, `REPEATABLE ELEMENTS`), path modes (`WALK`, `TRAIL`, `SIMPLE`, `ACYCLIC`), selectors (`ALL`, `ANY [k]`, `ALL SHORTEST`, `ANY SHORTEST`, `SHORTEST k`, `SHORTEST [k] GROUP`), `PATH`/`PATHS`, quantifiers `{m,n}`, `+`, `*`, `?`, full and abbreviated edges in both directions, label expressions with `&`, `\|`, `!`, `%` and `IS`; `FILTER`, `LET`, `FOR`, `ORDER BY`, `OFFSET`/`SKIP`, `LIMIT`, `RETURN [DISTINCT]` with `GROUP BY`, `NEXT`, `FINISH`; `UNION`, `EXCEPT` and `INTERSECT`, each `ALL` or `DISTINCT`; `INSERT`, `SET`, `REMOVE`, `[DETACH \| NODETACH] DELETE`, `CALL`; `EXISTS` with a pattern or a query in braces or parentheses; `IS [NOT] TRUE \| FALSE \| UNKNOWN`; temporal literals (`DATE '…'`); `\|\|`; `--` and `//` comments; GQL's function names (`char_length`, `cardinality`, `upper`, `lower`, `path_length`, `element_id`, `collect_list`, `stddev_samp` and the others of `cy_gql.c`); GQLSTATUS for every error |
| Refused by feature id | `OTHERWISE` (GQ02), `FOR … WITH ORDINALITY` (GQ11), `FOR … WITH OFFSET` (GQ24), undirected `~` edges (GH02), schemas other than `/` (GC01), closed graph types and graph type statements (GG02), inline graph types (GG03), `AS COPY OF` (GG05), session parameters (GS03 to GS08), `SESSION SET TIME ZONE` (GS15). A graph named by an expression or a parameter, and catalog and data statements in one program, are refused by name. Each refusal is `CN_ERR_UNSUPPORTED` with GQLSTATUS 0A000 |
| Already in the engine | Path modes and selectors (`PathSearch`), group variables as lists, the null order flag, `CMP_CYPHER` comparisons; named graphs are catalog entries with an instance of their own |
| Differences from openCypher | `--` starts a comment, so `-->` is not an edge (GQL writes `->`); `\|\|` concatenates; `?` is zero or one; `WALK` holds only under `REPEATABLE ELEMENTS`; `INSERT` replaces `CREATE` and `FINISH` ends a query that returns nothing |
| Tests | `c_gql_tck`: the openGQL TCK, one ctest per feature file named `c_gql_tck_<folder>_<file>`, 205 expanded cases in 13 feature files, with the exact GQLSTATUS of each expected error. `Debug.feature` is not counted: it repeats a case of `schemas/Create1.feature` without its feature id. Results: 165 pass, 38 are refused by a feature id their scenario carries, 1 is marked `@Todo` by the TCK, 1 is taken by a reading. `x_gql_features`, `c_gql_grammar_cov`, `c_gql_samples` (every program of the openGQL samples compiles or is refused with 0A000), `u_gql_shapes`, `u_gql_refusals`, `u_gql_forms`, `u_api_engine_gql_graphs`, `u_api_engine_gql_transactions`, and `-l gql` in `x_cli_options` |
| Claim | "GQL: the statements and features listed in 16-languages.md, written from the openGQL grammar and checked against the openGQL TCK." No conformance to ISO/IEC 39075 is claimed |

Legal: the parser is hand-written. No parser is generated from `GQL.g4` or from ISO's BNF. The production names of the grammar table follow `GQL.g4` (Apache-2.0), whose rule text is not copied.

### GQL readings

- `||` is openCypher's `+`: it joins strings and lists, and adds numbers.
- `IS TRUE`, `IS FALSE` and `IS UNKNOWN` test a boolean, with null being unknown. `NEXT` passes the columns that its `YIELD` names, or all of them.
- `IS [NOT] TRUE | FALSE | UNKNOWN` binds tighter than `NOT`, `AND` and `OR`: `true OR false IS FALSE` is `true OR (false IS FALSE)`. `IS [NOT] TYPED t` and `IS [NOT] :: t` test a value's type as openCypher's type predicate does.
- A string literal writes its quote doubled (`'it''s'`). `\U` takes six hexadecimal digits and `\u` four. Integer literals take `0x` and `0o` in lower case only.
- `TIMESTAMP()` is openCypher's `timestamp()`: milliseconds since the epoch, as an integer. `TRIM`, `NORMALIZE`, and `CHAR_LENGTH` have the same forms as in openCypher.
- `LET x = e` is a projection that keeps every column, and `FILTER` is a `WHERE`. Neither takes an aggregate.
- `FOR x IN list` is `UNWIND`; `GROUP BY` after `RETURN` names the items that group, with or without an aggregate beside them. Outside an aggregate's arguments, the other items read only the grouping ones; any other variable there is an error.
- A graph name that is quoted is written using backticks, like an openCypher name.
- `EXCEPT` and `INTERSECT` count each row per branch. `DISTINCT` keeps a row once. `EXCEPT ALL` keeps it as many times as the first branch holds more of it, and `INTERSECT ALL` as many times as the branch with fewer holds. One composite query uses one kind of conjunction.
- With no path mode, a match is `TRAIL`. Under `REPEATABLE ELEMENTS` it is `WALK`, and `WALK` with an unbounded quantifier needs a selector other than `ALL`.
- `INSERT` of a variable already bound, with labels or properties, is refused as openCypher's `CREATE` is (42000). The TCK case `Aggregation3 [1]` expects new nodes there.
- A TCK setup that creates a pattern (`CREATE (…)`) runs through the openCypher front end; "the empty-person graph" is the empty default graph.
- `CREATE GRAPH g LIKE h` makes an empty open graph. `HOME_GRAPH` is the default graph; `CURRENT_GRAPH` is the session graph.
- `SESSION SET GRAPH` holds for the connection's later statements; `SESSION RESET` and `SESSION CLOSE` put back the default graph, and `SESSION CLOSE` rolls back an open transaction.
- `START TRANSACTION` with a transaction open is 25G01; a write in a `READ ONLY` transaction is 25G03; `COMMIT` or `ROLLBACK` with no transaction open ends the one its program began; a commit that rolled back is 40000, and one whose outcome is unknown is 40003 with the token in the error.
- GQLSTATUS: a statement that does not compile is 42000; a refused feature 0A000; data exceptions 22003 (out of range), 22012 (division by zero), 22G02 (negative count), 22G03 (wrong type), 22008 (date out of range), 22000 (other); G1001 for a delete that leaves edges; G2000 for a constraint; 40000 for a conflict; 40003 for a commit with an unknown outcome; XX000 for an internal error. Success is the openCypher result: GQL's 00000 and 02000 are not reported.

## Gremlin

| Item | Decision |
|---|---|
| Version | Apache TinkerPop 3.8.3, `gremlin-lang` text grammar. The feature files, `Gremlin.g4` and the toy graphs are in `downloads/apache-tinkerpop-3.8.3-src` |
| Algorithms and search | Called through `call()`. A `VertexProgram` step is refused by name |
| In scope | Traversals as text with parameters (a query list runs in order and returns the last traversal's rows): all steps of the grammar, predicates, `repeat`/`emit`/`until`/`times`, side effects, `sack`, `match`, `mergeV`/`mergeE`, `path`, `subgraph` (a list of relationships with their end nodes), `profile`, `call(name, params)` running the procedure `name` of the `CALL` namespace once per traverser (parameters from a map literal and `with()`, by name for a procedure that names its arguments, else in the order written; each output row is a traverser holding the one output, or a map of the outputs), multi-properties and meta-properties, user-supplied ids (an element's id is its `@id` when it has one, else the id the store gave it; a canonical decimal string names the same long id, as TinkerGraph's LONG id manager reads it). OLTP only. List literals and list parameters supply individual IDs to `V`, `E` and `hasId`. A literal `barrier` size must be positive. An `inject` step directly inside `repeat` is a validation error. |
| Refused by name | Lambdas and Groovy scripts (no code execution from text), bytecode and the JVM API, Gremlin Server and drivers, `io()` to locations the host has not granted, the `GraphComputer` steps `pageRank()`, `peerPressure()`, `connectedComponent()` and `shortestPath()` |
| Engine support | Traverser = row with bulk count (int64, overflow-checked), loop counters, path, sack, tags; only columns a later step uses are kept. `Repeat`, `SideEffect`, `Barrier` operators. `CMP_GREMLIN`. Properties as values (tag `0x1B`), `KS_PMETA`, `KS_USERID`. Strategies that only optimize are optimizer rewrites; strategies that change meaning (`ReadOnly`, `Subgraph`, `Partition`) are explicit plan filters set through traversal source options. The API returns one row per unit of bulk: `Result` repeats a row whose bulk is `b` exactly `b` times, streaming, with no buffer; `count`, `sum` and `groupCount` read the bulk. Gremlin integers of every width are int64, `float` and `double` are float64, `BigInteger` and `BigDecimal` are decimals; `asNumber` checks the target width's range and keeps the value in the wider type |
| Order-sensitive steps | `aggregate`, `store`, `cap`, `sideEffect`, `sample`, local `limit` run in batch sequence order. `union`, `choose` and `branch` children run over all traversers together, as in TinkerPop: when a child counts, reduces, orders, dedups, collects or limits at its top level, every traverser's row goes into one list that each child unrolls, the children as an ordered `Union(all)`, output child by child, and no traverser runs no child; otherwise the children run per traverser in an `Apply`, which gives the same rows in the order 'per incoming traverser, branch by branch'. `local`, `coalesce` and `optional` run per traverser. `repeat` with `emit` emits in the order the 3.8.3 reference documentation fixes |
| Traversal values | `group`, `groupCount`, `index` and `tree` preserve the types of their keys. A map with only string keys uses `0x08` and a map with any other key uses `0x1E`. A path of objects uses `0x1F`. The traversal keeps the step labels for `from`, `to` and `select`. Repeated bindings of a label are available in path order across loop iterations |
| Null properties | A stored null satisfies `has(key)` and `has(key, null)`, and is a value of `by(key)`; a missing property is none. With `g.with("gremlin.tinkergraph.allowNullPropertyValues", false)`, assigning null removes the property |
| Tests | All 2,095 scenarios of the 3.8.3 feature files through the Gherkin adapter. Every scenario excluded by tag is listed with its tag and counted as not passing. The Gremlin error table holds TinkerPop's message text per detail, and the adapter matches messages with the step's own rule (containing, starting with, ending with); numbers compare by family, as the gremlin-python feature runner does |
| Claim | "Gremlin text traversals (TinkerPop 3.8.3 grammar): N of 2,095 feature scenarios pass; excluded: list". Never "TinkerPop-enabled" or "TinkerPop support": that requires the Java API and `gremlin-test` |

## GraphQL

| Item | Decision |
|---|---|
| Version | GraphQL specification, September 2026 edition |
| Algorithms and search | None: listed as an unsupported feature |
| In scope | The whole query language: operations and selection by name, variables with input coercion, fragments, aliases, field merging, `@skip`, `@include`, interfaces, unions, enums, custom scalars, validation rules, introspection, error paths, null propagation. Schema from SDL sent as a GraphQL statement: a document of type-system definitions only is a catalog write (`Catalog(op)`) that stores the SDL under the `KS_CATALOG` kind `GRAPHQL_SCHEMA` of the default LPG graph and bumps the catalog version (an SDL above the inline limit reaches the op as a temp large value, which the op copies into a database large value); a document that mixes type-system and executable definitions is refused. Or generated from a declared graph schema. The operation of a document with several is chosen with `cn_stmt_set_text(stmt, CN_STMT_GRAPHQL_OPERATION, …)`; several operations and no name fail at execute with phase compile, and two operations of one name, or an anonymous operation beside another, are refused. Numbers and strings follow the GraphQL lexical grammar: an integer part has no leading zero, a number neither starts nor ends with `.`, and `\'` is no escape |
| Mapping (Constellation extension, not part of GraphQL) | Directives `@node(label)`, `@relationship(type, direction)`, `@property(name)`, `@id`. Per node type with label `T`: a list field named `T` with its first letter lower-cased (`Person` gives `person`, with the optional arguments `where`, `orderBy`, `first` and `after` below) and a by-id field named that name plus `ById` (`personById(id: ID!)`); two labels that give the same field name are a schema error naming both. So are a type, field, enum value, interface or union member given twice, a type with the name of a built-in or generated one, a field named `and`, `or`, `not` or `_cursor`, a name that starts with `__`, an unknown directive or directive argument, and a type that leaves out an interface its interface implements. Each item of a list field may select `_cursor: String`, an opaque base64 of its `orderBy` key values and its element id; `after: String` resumes strictly after that item in the same order. Mutations per node type `T`: `create<T>(input: T_Input!)`, `update<T>(where, set: T_Input!)` and `delete<T>(where)`, each returning the affected nodes; relationships are written through `connect` and `disconnect` fields of the input. Introspection (`__schema`, `__type`, `__typename`) is answered from the stored schema and the types the mapping generates for it: `T_Where`, `T_OrderBy`, `T_Input`, `T_Link` (`connect`, `disconnect`), `T_ListFilter` (`some`, `none`, `every`), a filter type per scalar and enum and one for a list of them (`StringFilter`, `StringListFilter`), and `SortDirection`; a type without scalar fields has no `T_OrderBy`, a type that is no node type has no `T_Input`, and the filter of a list of lists is left out; a list of `__Type` that a kind of type does not have (`fields`, `interfaces`, `possibleTypes`, `enumValues`, `inputFields`) is null on it. `@oneOf` on an input type gives `isOneOf`. `@deprecated(reason)` on a field or enum value gives `isDeprecated` and `deprecationReason` (the reason defaults to `No longer supported`), `includeDeprecated: false` leaves deprecated fields and enum values out, and `@specifiedBy(url)` on a scalar gives its `specifiedByURL`. Fields of interface and union type return the nodes of their implementing or member types. Names follow the engine's name limit (a name record, large values above 1,000 bytes). Arguments `where` (`and`, `or`, `not`, `eq`, `ne`, `lt`, `lte`, `gt`, `gte`, `in`, `isNull`, `contains`, `startsWith`, `endsWith`, `some`, `every`, `none`; a list field has `eq`, `ne` and `isNull`, Boolean the same, `ID` also `in`, and only String has `contains`, `startsWith` and `endsWith`), `orderBy`, `first`, `after` (cursor = full sort key plus element id). An empty filter object or list keeps every node, as an item of `or` and under `every` too; `every` holds when no related node fails its filter, and a comparison with null fails it. A null `where`, `orderBy`, `first` or `after` of a list field is as one not given. Mutations: create, update, delete, connect, disconnect; fields of one mutation run in order inside one transaction (documented host option: one transaction per request, default on) |
| Fragments | Each selection set collects a named fragment once per row type and inherited condition. An unconditional spread covers later conditional spreads on that type. An element of an interface or union is of its first member type whose label it has, the one of `__typename`; a response key selected under overlapping type conditions becomes one field per node type, each with the selections that hold for it. A cycle through a child field is a validation error |
| Refused by name | Subscriptions (there is no host stream), schemas inferred from data without a declared schema |
| Engine support | One `Apply` per nested field as a batched join keeping parent order; `ConstructTree` builds the response in a temp event stream and releases a subtree only when no later error can null it; `Int` is 32-bit, so int64 values use the custom scalar `Long` (string form) and are never truncated. `@skip` and `@include` whose argument is a variable become a condition of their `ConstructTree` field, evaluated once when the operator opens; a literal argument is resolved at bind. The result has one row and one column named `response`, a string of JSON text `{"data":...}`, with `,"errors":[...]` after `data` when a field failed; fields are in query order, and a large response is built in temp storage. A non-null field that is null or unbound, a null item of a list whose items are non-null (`[T!]`), a non-finite float, or a value JSON cannot hold records an error with its path and nulls its nearest nullable parent; an error that reaches the root makes `data` null. One response key selected on two member types of an abstract field must return the same type, or the query fails with the specification's conflict message. A failed function call is still a statement error. A variable of input object type (a `where`, a filter, `orderBy`, `input`, `set` or a link) is coerced at compile from the execute's parameter values and lowered as if written inline, to any depth: an unknown field is an error, one object where a list is expected is a list of it, and each scalar leaf stays a parameter read. Such a plan sets `plan_sem.value_keyed`, and a prepare without values compiles at the first execute. Variables are bound by name with `cn_bind_value`; one the execute leaves unbound takes its default and is lowered as that value written inline, and without a default the argument or object field it is the value of is as one not written. In the filter of a mutation (`where`, `connect` and `disconnect`) such a condition is an error that names the variable, because leaving it out would write more nodes; a `where` that is empty or not given keeps every node. A non-null variable without a value is an error, and a null is refused where a non-null value is wanted. A string bound to an `ID` variable is the element id it spells. Literals and scalar variables are coerced as the specification says, with its messages: an `Int` outside 32 bits, a value that is no member of its enum (a variable of enum, `Int` or list type is checked against its value, which keys the plan on it), a string where a number is wanted and the like are refused, and one value where a list is wanted is a list of one, at each level of a list of lists; the items of a list variable are checked at every level. An update writes only the fields its input holds, so an omitted field stays and an explicit null clears it. Parse, validation and variable-coercion errors are statement errors with phase compile and no row; field errors are entries of `errors`. Mutation fields are branches of one ordered `Union(all)` (12-plan.md), so later fields see earlier writes and the request is one transaction |
| Tests | `u_graphql_parse_errors`, `u_graphql_lower_errors`: one valid and one invalid case per rule of the specification's validation and execution sections, expected results by hand; `u_graphql_schema_model`, `u_exec_lang_graphql_select` for the extension |
| Claim | "GraphQL (September 2026) query execution over a declared mapping; mapping directives are a Constellation extension" |

## SPARQL and RDF

| Item | Decision |
|---|---|
| Version | SPARQL 1.1 Query and Update (W3C Recommendation, 2013) over RDF 1.1. SPARQL 1.2 and RDF 1.2 syntax are refused with a named error; the value format reserves their term kinds |
| Algorithms and search | None: listed as an unsupported feature |
| In scope | `SELECT`, `ASK`, `CONSTRUCT`, `DESCRIBE` (defined as the concise bounded description over blank nodes, spillable); all graph patterns, `OPTIONAL`, `UNION`, `MINUS`, `FILTER`, `BIND`, `VALUES`, subqueries, aggregates, property paths with real reachability and no depth limit, `GRAPH`, `FROM`/`FROM NAMED` (a dataset clause replaces the store's dataset: `FROM` alone gives no named graph and `FROM NAMED` alone an empty default graph; a graph named twice is read once; the number of graphs named has no limit); Update: `INSERT DATA`, `DELETE DATA`, `DELETE`/`INSERT … WHERE` with `WITH` and `USING`, `LOAD` (host-granted files only), `CLEAR`, `CREATE`, `DROP`, `COPY`, `MOVE`, `ADD`; a request is one transaction; result formats JSON, XML, CSV, TSV; graph formats of 19-import-export.md. A `VALUES` header names each variable once. The `?` and `$` spellings name the same variable. |
| Refused by name | `SERVICE` without `SILENT`, at compile time with `CN_ERR_UNSUPPORTED` "network access is disabled"; `SERVICE SILENT` is one empty solution; the HTTP protocol and graph store protocol; entailment regimes other than simple entailment |
| Engine support | Bound flags per column and `missing = unbound`; `Join` with `UNBOUND_COMPATIBLE`: fully bound rows merge, and every pair with an unbound join variable on either side is produced once by a spooled nested loop (10-operators.md), which is also the test oracle; `Minus` as a spooled nested loop evaluated once per pair; left join with the filter on the merged row; a filter directly in an `EXISTS` group reads the outer variables too, and an outer variable read in a `BIND`, in a nested group or in a filter beside another `EXISTS`, or used in an `EXISTS` inside the group while the group itself does not bind it, is refused at compile time with `CN_ERR_UNSUPPORTED`, by name; error values (`FILTER` drops, `BIND` leaves unbound, aggregates per the specification); `CMP_SPARQL_TERM` and `CMP_SPARQL_VALUE`; `xsd:integer` as int64 when it fits and otherwise as an `xsd:integer` RDF literal with its canonical digits, `xsd:decimal` through the decimal type and its 64-bit scale; a literal keeps its lexical form and datatype: a number token or literal whose form is not canonical (`01`, `"5"^^xsd:int`, `"1"^^xsd:boolean`) is an RDF literal, which comparisons, arithmetic and casts read by its value while `sameTerm`, `DISTINCT` and grouping keep it a term of its own, as joins on a shared variable do, and `1.0` and `1.00` are one value but two terms; arithmetic and numeric functions follow XPath type promotion: the result datatype is computed from the operand datatypes (integer, decimal, float, double, derived integer types as `xsd:integer`), `xsd:float` results are rounded to single precision, and overflow of int64 continues exactly as an `xsd:integer` literal; aggregates over no rows give `COUNT` 0, `SUM` and `AVG` 0, `GROUP_CONCAT` `""`, and an error for `MIN`, `MAX` and `SAMPLE`; the operations of one update request are branches of one ordered `Union(all)`, run in text order in one transaction, so a failing operation leaves nothing; language tags are stored lower-cased (06-model.md); unknown datatypes kept as exact terms; named-graph semantics as frozen in 06-model.md (`CREATE`, `CLEAR`, `DROP`, implicit creation, explicit empty graphs), with quad inserts and graph operations conflicting on the graph's `KS_GRAPHS` entry (07-mvcc.md) |
| Tests | W3C `rdf-tests` at commit `c68f2340`, unmodified, discovered from the top-level manifests by the harness's own manifest reader (not the engine's Turtle parser). The harness reports the number of reachable tests. Blank-node matching with a work limit and an explicit failure when the limit is hit |
| Plan forms | Expressions are parsed by the generated SPARQL grammar, not `lang_expr_parse`: `EXISTS` and `NOT EXISTS` hold group graph patterns and aggregates take `DISTINCT` and `SEPARATOR`, which the shared expression parser does not read, and one parser keeps every error offset and the grammar coverage test on one table. A quad pattern is a `Scan` with four columns, subject, predicate, object and graph. Inside `GRAPH ?g` the graph column has a hidden name, which becomes `?g` once the group is done, so the group never sees `?g` bound (18.6); a `GRAPH` group that reads no quad is joined with the graph names, so it holds only for graphs of the dataset. Inside `GRAPH ?g`, so are a `UNION` branch and what comes before an `OPTIONAL`, a `MINUS` or an `EXISTS` if they read no quad, and a subquery runs in an `Apply` over the graph names, once per graph. The merging `Project` drops the columns no variable names. `LOAD` options are a `MAP` of `PROP(PLAN_ID_ANY, name)` expressions, since their names are not store keys at compile time and a map of named values needs no new record. Graph operations are `Catalog` nodes whose arguments are `[target, silent]`: the target an expression (an IRI, or the `DEFAULT`, `NAMED` or `ALL` token) and `silent` a boolean constant, one form for `CREATE`, `DROP`, `CLEAR` and the source check of `ADD`, `COPY` and `MOVE`, which exec evaluates. IRIs, strings, language tags, prefixed names and numbers have any length: their text is read in pieces, an IRI is resolved against `BASE` piece by piece (RFC 3986 5.2), and a constant above 4,000 bytes is a temp large value the statement holds, as in the other front ends |
| Claim | None: every syntax test passes, but `c_sparql_w3c_eval` runs 539 query evaluation tests and 4 of them fail, each listed by name with what the run shows in `tests/harness/adapters/w3c_eval_known.txt`. |

## Cross-model functions

Reading the other model from a query is explicit: `rdf.quads(dataset, s, p, o, g)` as a procedure in the LPG languages and `lpg:` functions in SPARQL are extension functions over the shared operators. No automatic mapping exists between LPG nodes and RDF resources (D-TWOMODELS).

## Format and algebra needs

| Need | Where it is met | Test |
|---|---|---|
| SPARQL unbound compatibility and `MINUS` | Bound bitmaps, `missing_rule`, `Minus` | `u_exec_lang_sparql_minus`, `u_exec_lang_sparql_optional` (12-plan.md) |
| RDF exact terms, named graphs, empty graphs, set semantics | 06-model.md | `u_model_quads` |
| Gremlin property identity, multi-properties without meta-properties, meta-properties, user ids, bulk | `KS_PMETA` with `meta_prop = 0` for the value itself, `KS_USERID`, tag `0x1B` | `u_model_gremlin_meta` |
| Foreign keys | Foreign-key rows of the conflict table | `u_model_foreign_key`, `x_txn_pairs` |
| SPARQL graph operations against concurrent inserts | `KS_GRAPHS` generation key | `x_txn_pairs`, `u_model_quads` |
| SPARQL joins with unbound variables | Disjoint merge and nested-loop paths | `u_op_sparql_join_pairs` |
| GraphQL response tree and null propagation | `ConstructTree` over a temp event stream | `u_exec_construct_tree_ops` (10-operators.md) |
| GQL path modes, selectors, group variables | `PathSearch` parameters | `u_path_modes` |
| Exact numerics and null ordering | Decimal type, the null placement of each sort key | `u_val_decimal` |

## Interface

Each language is one value of `cn_lang` (13-parser-binder.md) and one directory `src/lang/<name>/` with the parser, the binder, the language's names for registry functions and operators, its type rules and its error table. Every function and operator implementation lives in exec. Each front end exports one `struct lang_frontend` (13-parser-binder.md) and has one adapter in the test harness. `src/lang/frontends.c` lists the front ends.

`src/lang/opencypher/opencypher.h`.

```c
/* openCypher front end: clauses, patterns, the operator table, the TCK error table. */
#ifndef CN_LANG_OPENCYPHER_H
#define CN_LANG_OPENCYPHER_H
#include "lang.h"
extern const struct lang_frontend lang_opencypher_frontend;   /* lang CN_LANG_OPENCYPHER, name "opencypher" */
#endif
```

`src/lang/gql/gql.h`.

```c
/* GQL front end: programs, sessions, transactions and the catalog around the openCypher parser's GQL mode. */
#ifndef CN_LANG_GQL_H
#define CN_LANG_GQL_H
#include "lang.h"
extern const struct lang_frontend lang_gql_frontend;          /* lang CN_LANG_GQL, name "gql" */
#endif
```

`src/lang/gremlin/gremlin.h`.

```c
/* Gremlin front end: text traversals of the 3.8.3 grammar; message-text error table. */
#ifndef CN_LANG_GREMLIN_H
#define CN_LANG_GREMLIN_H
#include "lang.h"
extern const struct lang_frontend lang_gremlin_frontend;      /* lang CN_LANG_GREMLIN, name "gremlin" */
#endif
```

`src/lang/sparql/sparql.h`.

```c
/* SPARQL 1.1 front end: queries, updates, property paths, the term scanner mode, XPath numeric typing. */
#ifndef CN_LANG_SPARQL_H
#define CN_LANG_SPARQL_H
#include "lang.h"
extern const struct lang_frontend lang_sparql_frontend;       /* lang CN_LANG_SPARQL, name "sparql" */
#endif
```

`src/lang/graphql/graphql.h`.

```c
/* GraphQL front end: executable documents over the stored schema, SDL documents as schema writes. */
#ifndef CN_LANG_GRAPHQL_H
#define CN_LANG_GRAPHQL_H
#include "lang.h"
#include "val.h"
extern const struct lang_frontend lang_graphql_frontend;      /* lang CN_LANG_GRAPHQL, name "graphql" */
/* KS_CATALOG descriptor of the stored schema: the SDL as a value (inline or large). One validator for both. */
[[nodiscard]] cn_status lang_graphql_schema_encode(const struct base_src *sdl, struct val_sink *out);
[[nodiscard]] bool      lang_graphql_schema_decode(base_cursor *in, val_ref *sdl);
#endif
```

## Data structures

Per language: a static keyword table, an operator table and function registry entries (13-parser-binder.md). No language adds a run-time structure of its own. Traverser columns, bound bitmaps and response-tree events are batch columns and temp streams of 10-operators.md.

## Invariants

1. No front end contains execution or storage code.
2. Every refusal is a named `CN_ERR_UNSUPPORTED` with the language feature id.
3. The harness produces a language's conformance numbers from unmodified upstream files, or from the feature list, and never from memory.

## Memory and spill

Front ends use the compile arena. Language-specific state at run time (traverser columns, response trees, solution modifiers) is ordinary operator state with the disk paths of 10-operators.md.

## Failure modes

`cn_prepare` with a language id that names no front end fails with `CN_ERR_ARGUMENT`.

## Tests

The Gremlin adapter reports scenarios with documented exclusions as skipped. A feature file fails if any executed scenario fails or the adapter encounters an error.

`c_gql_tck`, `x_gql_features`, `c_gql_samples`, `u_gql_shapes`, `u_gql_refusals`, `u_gql_forms`, `u_api_int_edges_all_langs`, `c_gremlin_features`, `u_graphql_parse_errors`, `u_graphql_lower_errors`, `u_graphql_schema_model`, `u_exec_lang_graphql_select`, `c_sparql_w3c_syntax`, `c_sparql_w3c_eval`, `u_io_ttl_w3c`, `u_io_rdfxml_w3c`, and, defined in other files, the fuzzer of every language's parser `z_lang_parsers` and the matrix `x_op_any_n_any_ram`.

- A `by()` that gives null has a value; one that gives nothing (an element without the property, a traversal with no result) has none, and then `project()` leaves its key out, `group('x')`, `groupCount('x')` and `aggregate()` let the traverser pass without a record, and the other steps drop the traverser. A map gives null for a key it lacks. The sub-plan of a `by()` traversal gives unbound for no result, which never leaves the step: `u_exec_lang_gremlin_null_by`.
- `dedup()` keeps the order of an `order()` before it while the row still has the sorted values. `shuffle` gives it no order to keep.
- A Gremlin or GraphQL `Scan` or `Expand` declares the elements that it reads, so a later write of the same statement waits until the read is complete (12-plan.md).
- In a projected `where()` comparison, `by()` uses the first binding of a repeated path label. This reading follows `Paths.feature` (`g_V_shortestpath`). An explicit `select(last, label)` still takes the newest binding.
- A vertex with several labels has the label made of them joined with `::`, and one with none has the empty label. An edge's label is its type. Equal traversers are merged only in a `repeat()` body of element steps whose rows go on to a step that reads the bulk or to the end of the statement, where `Result` gives each row once per unit of bulk. Everywhere else bulk is 1. A label test (`hasLabel`, `has(T.label, …)` with a value, `eq`, `neq`, `within` or `without`) is membership in the vertex's labels. `has(key, P)` passes only elements that have the property. Token keys of `elementMap` and `valueMap` are written `~id`, `~label`, `~IN` and `~OUT`.
- `c_sparql_grammar_cov`, `c_gremlin_grammar_cov`, `c_graphql_grammar_cov`, `c_gql_grammar_cov`: one input accepted and one input rejected, per production of each front end.
- `u_sparql_escape_prepass`: `\u` in names and IRIs. Error offsets are given in the original bytes.
- `u_sparql_lang_case`: `"a"@en` and `"a"@EN` are one term.
- `u_sparql_silent_scope`: `LOAD SILENT` of a missing file succeeds, and `SERVICE SILENT` is one empty solution. Under `SILENT`, a read that fails after the open (`CN_ERR_IO`), a cancel and a full temp area still fail and load nothing.
- `c_sparql_w3c_syntax`: every W3C SPARQL 1.0 and 1.1 syntax test, listed from the unmodified manifests. Positive ones compile as their kind, and negative ones are refused at compile time.
- `c_sparql_w3c_lower`: every query and update of the W3C evaluation tests compiles to a valid plan, or stops at a function that the registry does not hold.
- `c_sparql_w3c_eval`: every W3C query evaluation test outside the network ones runs through the C API over a fresh in-memory database loaded with its data. Its result matches the expected one as a multiset (in order under `ORDER BY`), with blank nodes matched by a consistent renaming. The test fails on a case that fails outside `w3c_eval_known.txt` and on a listed case that passes.
- `x_sparql_grammar_regen`: the generated SPARQL grammar tables match the grammar file.
- `u_sparql_long_names`: variables, prefixes and blank node labels above 1,000 bytes compile as short ones do.
- `u_gremlin_long_names`: labels, property keys, step labels, map keys and parameter names of 100,000 bytes lower to plans that validate, and a parameter's name record keeps its length.
- `u_sparql_lower_shapes`: each query form, pattern, path, modifier and update operation lowers to its operators.
- `u_sparql_update_request`: the operations of one update request are the ordered branches of one `Union`, in text order.
- `u_sparql_refusals`: `SERVICE` without `SILENT`, SPARQL 1.2 syntax, `LIMIT` beyond int64, a `BIND` to a variable already in scope and a blank node label in two groups are refused by name.
- `u_sparql_graph_scope`: a closure under `GRAPH ?g`, `GRAPH <g>`, `FROM`, `FROM NAMED` and `WITH` walks only its graph. An `OPTIONAL` whose filter holds `EXISTS` is a left `Apply`. `ADD`, `COPY` and `MOVE` check their source graph first, and that check writes nothing.
- `u_sparql_temp_linear`: four times as many triple patterns in one basic graph pattern, or operations in one update request, take at most four and a half times the compile temp.
- `u_sparql_iri_base`: `IRI()` and `URI()` get the `BASE` IRI as a second constant argument when the query declares one, and only one argument otherwise. A `BASE` resolves against the one before it, as the examples of RFC 3986 5.4 show.
- `u_sparql_bound_graph`: the `Scan`, `PathSearch` and `UpdateQuads` of a statement carry the statement's bound graph.
- `u_sparql_bnode_template`: each blank-node label of a template, and each distinct constant of `BNODE(str)`, is one `Project` column computed by `BNODE()` and read wherever the label appears; a non-constant argument and a blank node in `DELETE` are refused.
- `u_gremlin_bound_graph`: every scan, expand and write of a traversal carries the statement's bound graph.
- `u_gremlin_has_semantics`: `has(key, P)` also requires the property, label tests are membership in the vertex's labels, and `choose(test, a, b)` hands back the branch value.
- `u_gremlin_branch_columns`: in the plans of `and`, `or`, `coalesce`, `optional`, `choose` with options and a second `V()`, no `Expand` below an `Apply` writes a column of that `Apply`'s argument list, and a `Join`'s right `Scan` writes its own column 0.
- `u_gremlin_math_long`: a `math()` expression of 100,000 bytes that names a 100,000-byte step label, and one of 20 variables, lower to valid plans.
- `u_gremlin_repeat_times`: `times()` written before `repeat()` tests the bound before each pass, so `times(0).repeat(x)` passes its input through. Written after it, the bound is tested after each pass.
- `u_gremlin_param_names`: `hasLabel(a).out(b).has('k', c)` with no values defers the compile and learns three parameters. With `a` bound to `'person'` the plan is keyed on the value, and with a literal `'person'` it is not. An integer among the `hasLabel` labels fails with `CN_ERR_TYPE`, and `values(a)` fails with `CN_ERR_SYNTAX`.
- `u_gremlin_big_literals`: BigInteger and BigDecimal literals in decimal, hex and octal, with exponents and `_` separators, and one of 60 digits, lower to plans. A hex BigInteger beyond the int64 range is refused.
- `u_graphql_bound_graph`: every `Scan`, `Expand`, write and `Delete` of a query, a nested field, a filtered field and each mutation form carries the default graph's instance.
- `u_gremlin_bulk_rows`: `Result` gives one row per unit of bulk, across batches, and streams a bulk near 2^63.
- `u_gremlin_union_order`: `union` output comes per incoming traverser, branch by branch. Every step of the Gremlin section lowers to a plan that passes validation, with the expected operator shape.
- `u_gremlin_error_messages`: error messages matched by each step's rule.
- `u_gremlin_compile_errors`: TinkerPop's construction-time errors (`repeat()` modulators, `inject()` in `repeat()`, one `by()`, Pick tokens, numeric `asNumber()` tokens, `ReadOnlyStrategy`, `EdgeLabelVerificationStrategy`) are raised at compile time with TinkerPop's text. A sign or range cut off by the end of the text is a syntax error.
- `u_gremlin_feature_syntax`: of the 2,084 feature scenarios that have a traversal, each one's traversal passes the check phase, or fails with the expected text when that error is a construction-time one.
- `u_gremlin_feature_lower`: each feature scenario without a compile-time error lowers to a plan over the executor's function registry. One whose expected error is raised at run time may fail with that message, and any other failure fails the test.
- `u_exec_lang_gremlin_list_param` passes a list of vertex ids to `V` and `hasId`.
- `u_exec_lang_gremlin_strategy` checks the vertex and edge filters of `SubgraphStrategy` and the read and write partitions of `PartitionStrategy`.
- `u_exec_lang_gremlin_add` creates elements with labels and properties computed by traversals and keeps one copy of a value under set cardinality.
- `u_exec_lang_gremlin_user_ids` finds elements by numeric and string ids and refuses duplicate ids.
- `u_gremlin_refusals`: `GraphComputer` steps, `io()` and `tx()` are refused by name, and a `call()` of an unknown procedure is `CN_ERR_SEMANTIC`. The refusal of a step whose registry function is not registered names that function.
- `u_gremlin_frontend_compile`: the core driver finds the Gremlin front end and compiles a long statement over several turns.
- `u_graphql_parse_shapes`, `u_graphql_parse_errors`, `u_graphql_parse_turns`, `u_graphql_document_kinds`, `u_graphql_schema_descriptor`, `u_graphql_schema_write`, `u_graphql_frontend_table`, `u_graphql_quote_name`: the GraphQL parser's trees, error positions, one-token turns and 200,000 nested selection sets without recursion. A mixed document is refused, a subscription is refused by name, and the operation is chosen by name. Two operations of one name and an anonymous operation beside another are refused, and so are numbers with a leading zero or a `.` at either end. The tests also cover the schema descriptor's one validator, the schema write as one `Catalog` node with a catalog write effect, and the front end's tables.
- `u_graphql_schema_model`, `u_graphql_lower_shapes`, `u_graphql_lower_errors`: the stored schema's model and its errors (root field clashes, missing `@node` or `@relationship`, unknown types, names given twice, reserved or generated, unknown directives, interfaces left out); queries lowered to `ConstructTree` over `Apply` and `Union` with absolute columns, where, orderBy, first, fragments, merged fields, `@skip` and `@include` on a variable as the field's condition, and create, update and delete with connect and disconnect; each validation error (undefined, unused and mistyped variables, unused fragments, merged fields with differing arguments, arguments in another order still merged) and each named refusal; literal coercion with the specification's messages (an `Int` beyond 32 bits or not integral, a string for an `Int`, an enum value its enum lacks, a string for an enum, a direction other than `ASC` or `DESC`); one value where a list is wanted lowered as the list of it; `@skip(if: false) @include(if: false)` dropping the field; an unknown `__type` lowered to no row.
- `u_graphql_introspection`: `__schema` and `__type` lowered to constant tables joined on owner and type id; fragments on `__Type`, `includeDeprecated`, generated input types, root and mutation fields in tables; descriptions; list item types (as schema writes them); input objects with defaults; built-in directives; `@deprecated` on field and enum value (reason or default one), `@specifiedBy` as `specifiedByURL`; lists of `__Type` null on kinds without them; `isOneOf`; the filters of list fields; no `T_OrderBy` or `T_Input` without fields; the errors of unknown introspection fields and arguments.
- `u_graphql_variable_values`: a variable of input object type lowered like the same value written inline (a six-level `and`, `or` and `not` where, a relationship filter inside `or`, one object for a list, connect and disconnect in an input, an `orderBy`, a default, a large value whose nested map, list and string are longer than an inline value); a key longer than an inline value read in pieces and refused as an unknown field; an update that writes only the fields its value holds; unknown fields and mistyped leaves refused; an `Int` beyond 32 bits refused in a scalar variable and inside an input object; a variable the execute leaves unbound lowered as its default written inline, a bound one as a parameter read; the same variable in the filter of a mutation refused by name, an empty or absent `where` kept; a prepare without values deferred.
- `u_graphql_list_values`: list variables and literals of one and two levels: one value wrapped at each level, items of another type, null items of a non-null type and values deeper than the type refused, a null for a list kept as null; an input field given twice; each field type's operators, and the others refused.
- `u_graphql_lower_abstract`: fields of interface and union type over the labels of their node types, `__typename` as a CASE over those labels, type-conditioned fields kept per row, fragments on an interface or union a node type belongs to, one response key on two union members refused when their types differ and kept when they agree, and the schema errors of an interface field mapped differently and a union member that is no object type.
- `u_graphql_lower_large`: 5,000 aliases of one field lowered, in time linear in their number under `b_graphql_lower_large` (four times the aliases in less than eight times the time), the merge finding each response key through a hash and the children side by side in a `Union` whose column maps cover only their own columns; selections nested 10,000 deep lowered or stopped at the memory limit.
- `u_graphql_schema_large`: a 5,000-byte SDL written as a temp large value whose LOB_REF head is the write's constant and reads back whole; the descriptor validator takes a large value of bytes and refuses strings and inline sizes.
- `u_api_answers_sparql_arith_error`: arithmetic on a term that is no number is an error value: `FILTER` drops the row and `BIND` leaves the variable unbound.
- `u_api_answers_sparql_join_terms`: every form of join on a shared variable pairs equal terms among 2, 2.0, "2" and "2"@en, while `FILTER` and openCypher take 2 and 2.0 as equal.
- `u_api_answers_sparql_large_term`: a computed literal too large for its row is written in full by every triple of a template that names it.
- `u_api_answers_sparql_optional_bind`: a `BIND` variable that an `OPTIONAL` also names keeps its value on a row the `OPTIONAL` does not match.

## Lessons applied

23 (one algebra), 24 (official suites, skips are failures), 40 (names and licences).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X25-gql defaults (match mode, null order, comparison rules) | Set from the openGQL TCK and the readings of the GQL section; no measurement | `TRAIL` with no path mode, openCypher's null order and `CMP_CYPHER` comparisons |
| X19 RDF orders | 06-model.md | Three orders |
| X25-sparql decimal division scale | Largest of: the XPath minimum (18 digits) and what the W3C tests require | 18 fractional digits |
| X25-gremlin `GraphComputer` scenarios | Count as supported only those whose expected results the algorithm operators reproduce exactly | Listed as excluded |
