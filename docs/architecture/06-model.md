# LPG and RDF data model and values

## Responsibilities

- Map labelled property graphs and RDF datasets onto the keyspaces of 04-format.md, with one storage engine, one transaction path and one log.
- Define identity for nodes, relationships, properties, RDF terms and graphs.
- Define the value types, their exact semantics (numbers, decimals, temporal values, large values) and the comparison modes that each language selects.
- Own the catalog, the dictionaries, statistics, constraints and declared indexes, and the contract by which search indexes are maintained.

Key and value layouts are specified in 04-format.md and are not repeated here. Conflict rules are in 07-mvcc.md.

## Graphs and graph instances

- A database holds named graph objects of kind `LPG` or `RDF`. A new database contains the LPG graph `default`, used by openCypher, GQL, Gremlin and GraphQL, and the RDF dataset `default`, used by SPARQL.
- A name maps to a graph instance id through the graph's versioned `KS_CATALOG` entry. The instance id is the `graph` component of every data key and of every base-tree directory entry. `DROP`, `CLEAR` of a whole graph, re-creation, and the bulk loader's fast path each give the name a new instance id in one catalog write. Readers resolve the name at their snapshot, so they see either the old instance or the new one as a whole.
- LPG nodes and RDF resources are different entities in different keyspaces. A query in one model reads the other only through explicit functions (16-languages.md, D-TWOMODELS).

## LPG

| Keyspace | Holds |
|---|---|
| `KS_NODE` | One record per node: its label set id and its property set id |
| `KS_LABEL` | One entry with no value per (label, node) for every label of every node |
| `KS_RTYPE` | One entry with no value per relationship, keyed (type, source, `rel_id`) |
| `KS_NPROP` | One entry per node property value, grouped by property key, then node id |
| `KS_OUT`, `KS_IN` | Each relationship twice: by source and by target. The `KS_OUT` entry is the relationship's record and carries its property set id |
| `KS_EPROP` | One entry per relationship property value, keyed by property key, then `rel_id` |
| `KS_KEY` | Entries of declared indexes and uniqueness constraints: indexed value, then owner |
| `KS_PMETA`, `KS_USERID` | Gremlin multi-properties and meta-properties; user-supplied element ids |

- Node ids are 64-bit and are assigned from the instance's node sequence in creation order. The id of a committed node is never reused. Bulk loads assign ids grouped by key label and, inside a group, in key order, then to the unkeyed nodes in input order, so label and key locality follow id order.
- A node exists if `KS_NODE` has a visible record. A label set and a property set are dictionary entries (`KS_NAMES`, `KS_NAMEID`): sorted lists of label ids or property key ids, each with a 64-bit id from sequence 10 (04-format.md), so a graph whose every element has its own set never runs out of set ids. `MATCH (n:L)` reads the `KS_LABEL` range `(L, *)`, which lists the nodes with label `L` in id order, and merges it with the `KS_NODE` and `KS_NPROP` ranges it needs; `MATCH (n:L1:L2)` intersects two such ranges. Every write that changes a node's label set (create, `SET n:L`, `REMOVE n:L`, delete) adds or tombstones the `KS_LABEL` entries of exactly the labels that changed, in the same statement as the record.
- The property set tells which properties an element has: `properties(n)`, `keys(n)`, `RETURN n` and element deletion read the set and then exactly those property keys. Setting an existing property changes only its value entry, while adding or removing a property also rewrites the record with the new set id.
- Every relationship has a 64-bit `rel_id`, unique among the relationships of its graph instance, and is keyed `(src, type, dst, rel_id)` in `KS_OUT` and `(dst, type, src, rel_id)` in `KS_IN`. A fast-path bulk load numbers its relationships in `KS_OUT` order from the instance's relationship-id sequence, and sets the sequence past its largest `rel_id` in the publishing commit. A relationship created by a statement or by an append-path load takes the next value of the sequence, so it needs no search and never collides. The `rel_id` of a committed relationship is never reused: an element id stays valid for good and never denotes another relationship. Parallel relationships differ by `rel_id`.
- A typed hop reads the contiguous range `(src, type, *)`; an untyped hop reads `(src, *)`; "all relationships of node v" is one range per direction. A scan of one relationship type over the whole graph reads the range `(type)` of `KS_RTYPE`, one entry `(type, src, rel_id)` per relationship (04-format.md), and seeks `(src, type, *)` in `KS_OUT` for each distinct source, in source order. Each entry is written and tombstoned with its relationship, so two transactions write one entry only when they write the same relationship.
- Element ids for users: `elementId()` returns a string (`n:<graph>:<node>`, `r:<graph>:<src>:<type>:<dst>:<rel_id>`), so a lookup by element id is one seek. `id(n)` returns the node id and `id(r)` the `rel_id`, both 64-bit integers. No keyspace maps a `rel_id` to its endpoints, so `id(r) = x` with no endpoint bound is a scan of `KS_OUT`; with an endpoint bound it is a scan of that node's range.
- References reached from their relationship carry only its `rel_id`: `KS_EPROP` keys and the owner fields of `KS_PMETA`, `KS_FT_OWNER` and `KS_VEC_OWNER`. Entries a lookup starts from carry the whole relationship `(src, type, dst, rel_id)`: the `KS_KEY` owner, and the owner value in `KS_USERID`, `KS_FT_DOC` and `KS_VEC_LIST`, so a keyed lookup returns the relationship without a scan. A path value keeps each relationship's endpoints, type and `rel_id`, so a returned path reaches its relationships without the scan that `id(r)` alone costs. Layouts are in 04-format.md.
- `KS_LABEL` and `KS_RTYPE` index labels and relationship types. `KS_OUT` and `KS_IN` carry a kind 4 signature of the type column for scans of a single type.
- A property that is absent is not stored. By default Gremlin stores an explicit null and returns the key among the owner's properties. With `gremlin.tinkergraph.allowNullPropertyValues` set to false, assigning null deletes the key. Explicit removal always deletes the key. Other property assignments of null delete. A null fails a required property constraint and cannot be a user id. Relationship properties have one copy: reading property `p` after a hop sorts the batch's `rel_id`s, reads the range `(p, *)` of `KS_EPROP` in batches, and restores the row order. In a bulk-loaded graph `rel_id` order is `KS_OUT` order, so after an outgoing hop the reads are nearly sequential.
- Each property keyspace has one base tree per `(tag, graph)`, ordered by property, so each property is one key range with its own zone maps. A read of several properties of one element descends their ranges together, level by level, prefetching each level's pages (`buf_prefetch`, 03-buffer.md), so `k` properties take about as many read rounds as one descent.
- Properties are dynamically typed: the same key can hold different types on different elements.
- Gremlin: the first value of a property (ordinal 0) is an ordinary property. A second or later value of a multi-property is `KS_PMETA(owner, prop, ordinal ≥ 1, 0)`. A meta-property `m` of the value with ordinal `o` is `KS_PMETA(owner, prop, o, m)`, also for `o = 0`. A property's identity is `(owner, prop, ordinal)` with a 64-bit ordinal, so one owner can hold as many values of one property as the storage model holds. Every `KS_PMETA` write also writes the owner's record key unchanged, as a covered property write does (07-mvcc.md), so it conflicts with a delete of the owner, which tombstones that key. Graphs that never use these pay nothing.
- User-supplied ids (Gremlin `T.id`, imports that keep ids): `KS_USERID` maps the supplied id to the element, and a reserved property `@id` holds it on the element. `@id` is interned with the fixed id `FMT_PROP_USERID` (2^63 − 1, above every id the catalog sequence hands out) when the database's first graph is created. Setting it (``SET n.`@id` ``, Gremlin `T.id`) moves the element's entry. One id has one holder per kind (node, relationship) and graph instance. A cut id takes the lowest disambiguator that no visible entry of its group takes, and a writer of the same one conflicts on the key. `store_userid_find` reads it back.

## RDF

| Keyspace | Holds |
|---|---|
| `KS_SPOG`, `KS_POSG`, `KS_OSPG` | Each quad three times, as term ids, in three column orders |
| `KS_GRAPHS` | One entry per named graph: `EXPLICIT` flag and generation |
| `KS_TERM2ID`, `KS_ID2TERM` | The term dictionary, both directions. An RDF literal's datatype id, `rdf:langString`'s included, is always interned in and read from graph 0's dictionary, so it means one IRI in every graph; dropping or purging a graph never removes a graph 0 entry that a literal names as its datatype |

- The canonical quad is `(s, p, o, g)` of term ids. `g = 0` is the default graph. The same triple in two named graphs is two quads. The key enforces RDF set semantics: inserting an existing quad changes nothing and counts nothing.
- Three orders answer every triple pattern with a bound prefix: `S??`, `SP?`, `SPO` (SPOG); `?P?`, `?PO` (POSG); `??O`, `S?O` (OSPG). A pattern with `g` bound filters on the fourth column.
- Named graphs, frozen semantics. `CREATE GRAPH g` writes `KS_GRAPHS(g)` with `EXPLICIT`; it is an error if `g` exists, unless `SILENT`. The first quad inserted into an unlisted `g` writes `KS_GRAPHS(g)` without the flag. A graph exists for a query if its entry is visible and it is `EXPLICIT` or its exact quad count is above zero. `CLEAR GRAPH g` deletes its quads and keeps the entry, so an `EXPLICIT` graph stays as an empty graph and an implicit one stops existing. `DROP GRAPH g` deletes the quads and writes the entry with `DROPPED` and the same generation, never a tombstone, so a concurrent insert into `g` conflicts with it on the same key; it is an error if `g` does not exist, unless `SILENT`. `CREATE` writes generation + 1 of the newest version, dropped or not, so a re-created graph never reuses a generation.
- Term identity is exact: a term id stands for one IRI, one blank node, or one literal with its exact lexical form, datatype IRI, language tag and base direction. `"01"^^xsd:integer` and `"1"^^xsd:integer` are two different terms. The SPARQL comparison mode computes value equality from the parsed value and never merges term ids.
- Language tags are stored lower-cased, as RDF 1.1 allows, and term identity and keys compare the lower-cased tag.
- Small terms are stored in the id: ids with the top bit set carry the value itself. Top bits `10` mean an `xsd:integer` in [-2^60, 2^60), with the low 61 bits holding the value plus 2^60. Top bits `11` mean that bits 61 to 56 hold the value's tag (`0x01` false, `0x02` true, `0x0C` date, `0x10` datetime), followed by a 56-bit payload: 0 for a boolean, the days plus 2^55 for an `xsd:date`, and the UTC seconds plus 2^55 for an `xsd:dateTime` with no fraction, offset 0 and no zone name. A term is inlined only if converting it back yields the identical lexical form. Otherwise it is interned. Inline ids need no dictionary read.
- The term kind byte of a `KS_TERM2ID` key is the term's tag, and its value component is the term's `CMP_SPARQL_TERM` key. The value component of a `KS_KEY` is the `CMP_CYPHER` key of the indexed value. For several properties it is the Cypher key of the list of their values (`FMT_RANK_LIST`, then `0x01` and each value's key, then `0x00`).
- Other terms are interned through the dictionary (07-mvcc.md "Dictionary interning"): one id per term, committed before any quad uses it.
- Blank node labels in data (a loaded document, `INSERT DATA`) are scoped to that document or request. Labels in an update or `CONSTRUCT` template are scoped to one solution's instance of the template (12-plan.md), so two solutions never share a blank node. Every scope, and every `BNODE()` call, allocates fresh blank node ids from graph 0's term sequence (`FMT_SEQ_TERM`, graph 0), database-wide, so a blank node keeps one id in any graph it is inserted into. Ids are taken in blocks and never reused. A statement that cannot write never stores its blank nodes, so it takes ephemeral ids from 2^63 up, a range that no sequence reaches: they are distinct from every stored blank node and from the others of the same statement.
- RDF 1.2 triple terms: tag `0x16` and a term kind byte are reserved. Format 1 rejects them with `CN_ERR_UNSUPPORTED_RDF12`.

## Catalog, dictionaries and statistics

- `KS_CATALOG` contains the versioned descriptors of the catalog: graphs (name id, kind, current instance id, options), constraints, declared indexes, full-text indexes and vector indexes (committed when the build of those indexes ends; a build in progress is only in RAM, 07-mvcc.md), procedures and functions registered by the host, settings, the GraphQL schema (SDL text, a large value when it is longer than an inline value). A statement reads the catalog of its snapshot.
- `KS_NAMES` and `KS_NAMEID` are the name dictionary: labels, relationship types, property keys, graph names, constraint and index names (`FMT_NAME_SCHEMA`), label sets and property sets. The catalog id of a graph, constraint or index is the id of its name. Every name id comes from the one catalog sequence (`FMT_SEQ_CATALOG`), and indexes and constraints share the `FMT_NAME_SCHEMA` names, so one catalog id names exactly one `CAT_INDEX`, `CAT_FT_INDEX`, `CAT_VEC_INDEX` or `CAT_CONSTRAINT` entry. `plan_seek.index` may be either kind, and `store_catalog_get` tells them apart. Name ids are 64-bit, from the catalog sequence. Set ids are 64-bit, from the set sequence. No id is reused.
- `KS_STATDELTA` holds exact counts as increments (05-tree.md rule 3 of the merged stream), keyed `(stat, a, b, c)` with the ids of `store.h`: `STAT_NODES(label)`, and `STAT_NODES(0)` for all nodes; `STAT_RELS(type)` and `STAT_RELS(0)`; `STAT_QUADS(p, 0)` per predicate, `STAT_QUADS(0, g)` per named graph `g ≠ 0`, and `STAT_QUADS(0, 0)` for all; `STAT_PROP_VALUES(prop, kind)` with kind 1 for nodes and 2 for relationships; `STAT_INDEX_KEYS(index)` for cut keys. Counts are by label, never by label set: a node create, delete or label change adds `+1` or `−1` to `STAT_NODES` of exactly the labels whose `KS_LABEL` entries it writes, and to `STAT_NODES(0)` on create and delete. An increment is written by the transaction that causes it. All increments of one transaction to one key add into one entry.
- `KS_HIST` holds sampled histograms and sketches, and the relationship counts per `(source label, type, target label)` that `ANALYZE` counts (14-optimizer.md).
- The catalog cache is a fixed, direct-mapped table (`ACC_FIXED`, 256 entries at the minimum limit) filled on demand, each slot a `cat_entry` cut to its first 232 body bytes, with the catalog version it was read at, under a 64-bit sequence lock. A lookup hits only an entry of the transaction's own catalog version, and every catalog commit raises the version to its `csn` at publication (`txn_catalog_set` marks the transaction), so a stale entry is never returned and needs no invalidation. A longer descriptor (a full-text index with long tokenizer options) is read from the catalog tree at each lookup. A catalog with a million predicates costs no RAM beyond the cache.
- A graph's catalog id is the id of its name (`FMT_NAME_GRAPH`), so `store_graph_resolve` reads `KS_NAMES` and then that descriptor. The body of a graph descriptor is `name u64`, `instance u64`, 8 reserved bytes, 0 (little-endian), then `model u8` (1 LPG, 2 RDF): 25 bytes. A name that `store_graph_create` or `store_graph_replace` creates is LPG. Every graph instance, LPG or RDF, has a `KS_GRAPHS(instance, 0)` row naming its catalog id, written with the catalog entry that creates the instance. Every write into the instance reads that row once and, after its installs, checks the `KS_CATALOG` entry it names.

The descriptors of indexes and constraints (`CAT_INDEX`, `CAT_FT_INDEX`, `CAT_VEC_INDEX`, `CAT_CONSTRAINT`) share one body, with little-endian integers: `graph u64`; `label u64`, a label id for nodes or a type id for relationships; `key_index u64`, the index component of its `KS_KEY` or `KS_FT_*` entries, new at each creation, 0 when it keeps none; `kind u8`, `CAT_INDEX_VALUE`, `_FTS`, `_VEC` or a `CAT_CONSTRAINT_` kind; `element u8`, 1 node, 2 relationship; `flags u8`, bit 0 unique, constraints only; `n_props u8`, 1 to 8, or 0 for an endpoint rule; that many property key ids `u64`; `spec_len u16`; and the kind's spec. The spec is a `fts_tok_spec`, a `vec_spec`, an endpoint rule's source and target label ids (`u64` each, 0 for a free end), or a foreign key's parent constraint id. `store_cat_index_decode` and `store_cat_constraint_decode` return a `struct cat_index` or `struct cat_constraint`, of `store.h`; `spec` borrows the `cat_entry`.

Schema is optional. Without declarations any label, type and property is accepted. Declarations add: `NOT NULL`, uniqueness of a property tuple per label (backed by `KS_KEY`), node key, relationship endpoint label rules, foreign keys between keyed labels (`NO ACTION` only), and declared indexes on one or more properties of nodes or relationships. A key or index of several properties stores its values as one tuple component (04-format.md). Constraints and indexes over existing data are built as in 07-mvcc.md "Index and constraint builds". `NOT NULL` and the presence of a node key's properties are checked on the element's row at the statement's end (`store_stmt_check`); the bulk loader takes its fast path only into a graph that declares neither index nor constraint (19-import-export.md). Foreign keys are stored in `KS_FKEY` (04-format.md): one entry per child row with every referenced component present. `store` keeps `KS_KEY` and `KS_FKEY` itself from the graph's catalog (value indexes with a `key_index`, uniqueness, key and foreign-key constraints) on every property set, label change and delete, with the checks of 07-mvcc.md; such a write needs the statement's state (`store_stmt_open`), else `CN_ERR_MISUSE`, and a refusal names its constraint in the statement's `run_ctx` error. A foreign key's visibility check waits for the statement's end (`store_stmt_check`, D-FK-END): the groups the statement touched are kept in its temp space. A deleted element's `KS_PMETA` entries are tombstoned with it. An endpoint rule on a type holds for every relationship of that type at the statement's end (D-FK-END): `store_rel_create` of a ruled type records the relationship and a label change that drops a ruled label records the node in the same temp stream, and `store_stmt_check` reads the end label sets, or the node's relationships of that type at that end; both need the statement's state, and several rules on one type all hold.

## Index maintenance contract

`fts` and `vec` each set one table per index kind at start (`store_index_ops_set`):

```c
struct store_index_prep { uint64_t ids[2]; uint32_t done; }; /* ids taken by prepare for on_change, 0 = none; done: installs on_change completed */
/* One per index registered for the statement (store_index_register), zeroed when registered: the kind's own
   state for that index (its token stream). */
struct store_index_stmt { alignas(8) uint8_t state[256]; };
struct store_index_ops {
    /* Called by store before it installs a property change of a covered element, with no latch, no key guard
       and no edit open. Validates the value and takes the sequence ids on_change will need. Never waits. */
    cn_status (*prepare)(struct txn *, const struct cat_index *, const struct val_ref *new_v,
                         struct store_index_stmt *stmt, struct sch_wait_desc *w, struct store_index_prep *out);
    /* Called by store after the install, in the same transaction and statement, with no latch and no key guard
       held. old_v or new_v may be null. A label change that moves an element into or out of the index's coverage
       is reported the same way: (null, value) on entry, (value, null) on exit, for each indexed property, with
       no property change; a deleted owner is (old value, null) for each indexed property. Returns CN_WAIT only
       when an edit cannot begin while a freeze is pending; it is then called again with the same arguments and
       prep->done, the number of its installs and appends that completed, and skips that many, so each install
       and each append is made once. */
    cn_status (*on_change)(struct txn *, const struct cat_index *, const struct store_owner *,
                           uint64_t prop, const struct val_ref *old_v, const struct val_ref *new_v,
                           struct store_index_stmt *stmt, const struct run_ctx *ctx, struct store_wstate *ws,
                           struct sch_wait_desc *w, struct store_index_prep *prep);
    /* At every Eager barrier and before the statement ends, until *done. */
    cn_status (*flush_step)(struct txn *, const struct cat_index *, struct store_index_stmt *stmt,
                            const struct run_ctx *ctx, struct store_wstate *ws, struct sch_wait_desc *w, bool *done);
    /* At the statement's end and on rollback; never fails, frees every extent. */
    void (*stmt_drop)(struct store_index_stmt *stmt);
};
cn_status store_index_ops_set(uint8_t index_kind, const struct store_index_ops *);   /* before workers start */
cn_status store_stmt_open(struct txn *, const struct run_ctx *); /* the operator that opens a writing statement, before its first store write: the statement state, a slab of ctx's account; writes report a violated constraint in ctx->error; interning needs it and spills a large request to ctx's temp space; store_index_register opens it too */
cn_status store_index_register(struct txn *, const struct run_ctx *, uint8_t index_kind, const struct cat_index *); /* the operator that opens a writing statement, per index its writes may cover; the statement state takes a slab of ctx's account at the first call */
cn_status store_search_register(struct txn *, const struct run_ctx *, uint64_t graph); /* a writer whose plan names no index (a bulk load, a property job), once per transaction: registers every full-text and vector index of graph at the snapshot; opens the statement state too */
cn_status store_index_flush(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct run_ctx *); /* exec: each registered index's flush_step until done; CN_WAIT with w armed, the place kept in st */
cn_status store_userid_find(struct txn *, uint64_t graph, uint8_t kind /* FMT_TAG_NODE or FMT_TAG_RELATIONSHIP */, const val_ref *id, bool *found, struct store_owner *out); /* the element whose @id is id, at the snapshot; engine worker */
cn_status store_stmt_check(struct txn *); /* exec, in the end-of-statement checks after the deleted-node check: no foreign-key group the statement touched keeps a visible child without a visible parent, and no relationship or node it touched breaks an endpoint rule; CN_ERR_CONSTRAINT names the constraint in the statement's run_ctx error */
void store_stmt_clear(void *store, void *state); /* txn_env.stmt_clear: cancels the statement's interning ticket, stmt_drop of every registered index, then the reclaim of a large value whose entry was not installed, whose edits wait for a pending freeze, then the slab back; never fails: what it cannot free stays for the next open */
```

- The callee writes only its own keyspaces (`KS_FT_*`, `KS_VEC_*`), through `store_put`, `store_del` and `store_add`. Those keyspaces have no indexes, so there is no re-entry.
- Its writes are ordinary versions of the caller's statement: a statement rollback, a transaction rollback and recovery treat them like the property change itself.
- Any error it returns fails the statement.
- `store` keeps one `struct store_index_stmt` (256 bytes) per index registered for the statement (`store_index_register`, `store_search_register`) in the statement's state (`txn_stmt_state`). It is zeroed on registration and passed to each callback of that index. `on_change` also gets the statement's `run_ctx`, a `store_wstate` of its own and the wait descriptor. A deleted owner is reported as `on_change(old_v, null)` for each indexed property, before the delete's installs, since its values go with them. A label change is reported after its installs, to each index whose coverage of the node it changes, with `prepare` first when the node enters the index. `exec` calls `store_index_flush` at each `Eager` and before the statement ends; it calls each index's `flush_step` until the work is done. `stmt_drop` is called at the statement's end and on rollback; it never fails and frees every extent. In an A → B → C change of one value in one flush window, B is cancelled: the flush writes nothing for a document created and replaced within the window.
- A statement resumes between a property install and its index maintenance only at an edit boundary: `store` keeps the change's place in its write state, `prep->done` counts the maintenance installs made, and the caller keeps `old_v` and `new_v` valid until the change returns something other than `CN_WAIT`. Ids taken by a `prepare` whose change is not made are skipped, like any unused sequence value.

## Value types

| Class | Types | Notes |
|---|---|---|
| Scalars | null, boolean, int64, float64, string (UTF-8), bytes | Integer arithmetic overflow follows the language flag (error, or promotion to decimal). Strings compare by code point |
| Exact numbers | decimal | Sign, base-10^9 limbs, 64-bit scale; any number of limbs. Scale arithmetic is checked: a literal or result whose scale leaves `[−(2^63 − 1), 2^63 − 1]` is `CN_ERR_ARGUMENT`. An inline decimal holds up to 247 limbs, and arithmetic on it streams limb by limb; a longer decimal is a large value. Arithmetic reads limbs in windows and streams its result. Long division uses paged arrays for the numerator and divisor when they exceed the local workspace. Integers of any size are decimals with scale 0 |
| Temporal | date, local time, time, local datetime, datetime, duration | Years ±999,999,999. Offsets have seconds. Zone ids index the embedded zone table |
| Containers | list, set, map | Nested without limit. Stored lists must be homogeneous simple types for openCypher (`InvalidPropertyType` otherwise); other languages state their rule in 12-plan.md |
| Graph | node, relationship, path | References by identity. A path keeps each relationship's stored direction |
| RDF | IRI, blank node, literal | Exact terms |
| Other | UUID, vector, property-as-value, unbound | Vector: fixed dimension, element type f16, f32, f64 or i8 |

- Float text: `val_float_parse` reads the text in pieces and rounds it half to even to the nearest double at any length, keeping 800 digits and whether any later digit is not zero; it reads `NaN`, `INF` and `Infinity`, and a finite text beyond the double range is `CN_ERR_ARGUMENT`. `val_float_text` prints the shortest of 15, 16 or 17 significant digits that parses back to the same bits, plain from 10^−3 to below 10^7 (`0.001`, `1.0`) and as one digit, a point and an exponent outside (`1.0E7`, `1.5E-4`), with `-0.0`, `NaN`, `Infinity` and `-Infinity`. Both are `val`'s own code: `strtod` and `printf` read the C locale, which is process state (conventions.md).
- Scalar text: `val_text` prints a scalar in the plain or JSON style. Integers as digits, floats as float text, decimals in the to-scientific-string form of the General Decimal Arithmetic (plain when the exponent is at most 0 and the adjusted exponent at least −6, else `1.25E+7`, so a scale of ±2^62 stays short). Temporals in ISO 8601 extended form: `2015-07-21`, years outside 0 to 9999 with a sign and at least four digits; `21:40:32.142`, the fraction without trailing zeros; offsets `Z`, `+01:00` or `+01:00:30`; a named zone in brackets after the offset; durations `P1Y2M3DT4H5M6.5S`, each part signed toward zero, `PT0S` when zero. Bytes in lower-case hex, UUIDs as 8-4-4-4-12, blank nodes `_:b7`, an RDF literal its lexical form, null and unbound `null`. JSON quotes and escapes every text that is not a number, boolean or null, and gives NaN and the infinities as `"NaN"`, `"Infinity"` and `"-Infinity"`. `val_temporal_parse` reads that temporal text back, also `HH:MM` without seconds; a zone in brackets needs the offset the zone has at that local time. `val_dec_digits` gives a decimal's sign, scale and digits for the C API.
- Decimal arithmetic: addition, subtraction and multiplication are exact. The caller gives a division its result scale: 34 fractional digits in Gremlin, 24 in a SPARQL `AVG`, 18 elsewhere, each rounded half to even. `val_dec_div` takes that scale and a rounding (toward zero, half away from zero, half to even), and divides exactly before it rounds. It has no paged memory, so a quotient above 248 limbs (2,232 digits) is `CN_ERR_UNSUPPORTED`; `val_dec_eval`, which `exec` calls, takes a `run_ctx` and keeps longer operands in paged arrays. A quotient that rounds to zero is zero at any scale.
- A large value (`LOB_REF`) is `CN_ERR_UNSUPPORTED` for decimal text, and for decimal arithmetic without a `run_ctx`; `val_dec_eval` reads it. Decimal text and sums stop at the sink's first error, so the caller's sink bounds and cancels them.
- Month arithmetic clamps to the last valid day and is not associative, so the optimizer never combines durations. A step of zero months or days keeps the instant. The clock is read once per statement, `transaction()` reads the value stored at `BEGIN`, and `realtime()` reads the OS clock.
- Time zones: a pinned IANA release compiled to one read-only table (`#embed`), built with `backward` and without `backzone`. The OS zone database is never used. Zone names map to 16-bit ids. The release is 2025c, taken from the `tzdata` Python package by `src/val/val_tz_table.py`: 598 names over 341 zones, 229,360 bytes. A zone id is the 1-based position of its name in byte order, and names match exactly. Each zone keeps its transitions and the POSIX rule of its last one, which gives every later year up to 999,999,999; before its first transition a zone has its local mean time. Instants and local times beyond ±2^56 seconds are `CN_ERR_ARGUMENT`. A local time in an overlap takes the preferred offset when it is one of the two, else the earlier one; a local time in a gap takes the offset after it and moves later by the gap's length, as `java.time` does. Adding a duration to a datetime with a named zone moves the local time by the months and then the days, each resolved with the current offset preferred, then moves the instant by the time part.

## Comparison modes

A mode is a `VAL_CMP_*` constant of `val.h`, written here without `VAL_`. `val` implements four operations per mode: equality (three-valued where the language says so), comparability, total order, and equivalence. Equivalence is byte equality of the normalized key of 04-format.md built in that mode, computed in full for cut keys; grouping, `DISTINCT`, set operations, hashing and sort keys all use that key, so they cannot disagree. One pair is exempt: in `CMP_SPARQL_VALUE` an integer or decimal against a double is equal after XPath promotes it to double, so `2^53 + 1 = 2^53.0` holds, while their keys stay exact and differ. SPARQL `=` and `IN` are evaluated with `val_equal`, never through keys; `DISTINCT`, `GROUP BY` and joins use term identity, which is what the keys encode.

| Mode | `1` and `1.0` equivalent | NaN | Null or missing | Used by |
|---|---|---|---|---|
| `CMP_CYPHER` | yes | `=` false and `<>` true against any non-null value, NaN included; `<`, `<=`, `>`, `>=` false against a number, null against a non-number; orders after every number and before null; equivalent to itself for grouping and `DISTINCT` | null equivalent to null | openCypher, GQL |
| `CMP_SQL` | yes | equal to itself and greater than every number, as PostgreSQL orders it | `=` and `<` give null; "not distinct" for grouping | no query language |
| `CMP_GREMLIN` | equal by `==`, not equivalent for `dedup` | equal to nothing, itself included; relational tests false; equivalent to itself | null is a value, equal to null | Gremlin |
| `CMP_SPARQL_TERM` | no: term identity | equivalent to itself | unbound is separate from every term | `sameTerm`, grouping, `DISTINCT` |
| `CMP_SPARQL_VALUE` | yes, by value | per XPath: equal to nothing, relational tests false | error value | `=`, `<`, filters |

`val_mode_eq_is_key(mode, tags_left, tags_right)` is true when equality on those tag sets equals key equivalence minus null and NaN. A tag set is a bit set, bit `1 << tag`, and the call is false when any pair of tags from the two sets is. A pair is false in `CMP_GREMLIN` for numbers of different tags, in `CMP_SPARQL_VALUE` for an integer or decimal against a double, and when both sides are lists or maps in `CMP_CYPHER`, lists, maps, sets or object paths in `CMP_GREMLIN`, or lists in `CMP_SQL`, since a null or NaN item makes equality null or false while the keys match. Literals of datatypes outside the native ones are equal in `CMP_SPARQL_VALUE` only when identical, so their keys agree.

Datetimes with the same instant and different zones are equal and equivalent in `CMP_CYPHER`, and times whose local time minus offset is the same instant of the day are equal and equivalent; the key holds the instant, and for a time the local nanoseconds minus the offset, not wrapped into one day. A path compares as the list of its nodes and relationships in walk order, without the direction of each step, so a path that walks a self-loop against its direction is equal to one that walks it along (Comparison1[14]); a path and its reverse walk are different lists. Maps with a null entry are incomparable; durations are equal by their four parts, never comparable, and ordered by their length with a month of 30.436875 days, then by months, days, seconds and nanoseconds. Types the mode does not order (bytes, UUID, vector, set, RDF terms, property values) are `CN_ERR_TYPE` for its key, equality and comparison. A large value (`LOB_REF`) keys, equals and compares exactly as its inline twin would, read through the pool that `val_key` takes or `val_ctx` holds, through a window: items and keys of any length in pieces, at any depth (11-values-api.md). Without a pool it is `CN_ERR_ARGUMENT`; content that breaks its layout is `CN_ERR_CORRUPT_PAGE`.

`CMP_SQL` compares within one family only: numbers, strings, bytes, booleans, each temporal type, intervals, lists, nodes and relationships. Any other pair is `CN_ERR_TYPE`, as the binder would refuse it. A duration is an interval, either year-month (months only) or day-time (days, seconds, nanoseconds, a day being 86,400 seconds). Two intervals of different kinds, or one with both parts, are `CN_ERR_TYPE`. An interval with both parts has no key, and the zero interval compares with both kinds. Lists compare item by item, and null items make the result null. Nodes and relationships are equal by identity and never less or greater. Datetimes and times compare by instant, as in `CMP_CYPHER`. Maps, paths, UUIDs, RDF terms and unbound are `CN_ERR_TYPE`.

`CMP_GREMLIN` orders the entries of a map by key, first by the rank of its type, then by value. A string key compares the same in a map with string keys and in a map with keys of any type. An object path compares by its sequence of values, also with a walk through the same elements; its step labels are not compared. A stored property cannot hold an object path or a map with keys of any type.

`CMP_GREMLIN` follows TinkerPop's equality and orderability. `1 == 1.0` is true, yet `1`, `1.0` and decimal `1.0` are three values for `dedup` and `order()`, which puts the integer first. Decimals of one value are equivalent whatever their scale. Null equals null. Null and any value of another type are unequal and, for `<`, null. The order across types is null, boolean, number, date, local time, time, local datetime, datetime, duration, string, UUID, vertex, edge, property, path, set, list, map, bytes. Lists, sets, maps, paths, vertices, edges, properties, bytes and durations are equal or unequal and never less or greater. A property value is equal by owner, key and ordinal. The executor emits set members in increasing key order, and sets compare and key by that sequence, including inside maps.

`CMP_SPARQL_TERM` is RDF term identity. Native values stand for canonical literals of their XSD type (integer `xsd:integer`, float `xsd:double`, decimal `xsd:decimal`, string `xsd:string`, the temporal types `xsd:date`, `xsd:time`, `xsd:dateTime` and `xsd:duration`); an RDF literal tag holds every other literal (language strings, other datatypes, ill-typed or non-canonical forms) and is compared as its lexical form, language, datatype id and direction. So `1` and decimal `1` differ, `-0.0` and `0.0` differ, a datetime keeps its offset, decimals of one value at two scales (`1.0` and `1.00`) are two terms, and NaN is one term. Order is `ORDER BY`'s: unbound, blank nodes, IRIs, then literals by datatype. An `xsd:integer` outside int64 and every `xsd:float` are RDF literal tags with their canonical lexical form; a native decimal is always `xsd:decimal`.

`CMP_SPARQL_VALUE` is XPath's operators over the native values, and RDFterm-equal for everything else: two literals that are not one term are an error (null), an IRI or blank node equals only itself. Numbers compare by value; an integer or decimal against a double is promoted to double, as XPath does, while keys stay exact. A dateTime or time with an offset and one without compare by the XSD rule: the local one may be up to 14 hours either way, so they are less or greater only when more than 14 hours apart and incomparable otherwise. Durations are equal when their months and their day-time length agree, and ordered only when both are year-month or both day-time. Order is `ORDER BY`'s: unbound, blank nodes, IRIs, then literals, booleans, numbers, dates, dateTimes, times, durations, strings, other literals. The executor turns a literal of a known datatype that is not canonical into the native value before it reaches this mode.

Lists, maps, sets, nodes, relationships, paths, null, bytes, UUIDs and vectors are `CN_ERR_TYPE` in both SPARQL modes.

## Large values

- A value bigger than 1,000 encoded bytes is a large value for pages (`fmt_lob`), for the database when stored and for the temp file when a query intermediate. In memory, it's always a `lob_loc` (05-tree.md): a locator that points to the slot and lease of the file. A database value and a temp value with the same page id and generation are not confused. A stored large value is written with a staging owner and owned by the entry in the edit that installed it (see 05-tree.md, rule 10). If that entry is never installed, the end of the statement frees the pages, so trying the write again does not add a copy.
- Builders (`val_builder`) append bytes or items and switch from inline to pages themselves. Readers (`val_reader`) stream bytes, and yield the items of a list, set or map (`val_items`). `collect()`, string concatenation, list functions, construction of paths, import fields, tokens and decimal arithmetic use them. A builder that was refused a page (`CN_ERR_NO_FRAME`) in an append or while it writes a large value returns that once, and `CN_ERR_MEMORY_LIMIT` to every later call, since a part of the bytes can be missing.
- Functions over large values run in bounded pieces: comparison and keys read each side through a window of 1,536 bytes, `list[i]` walks the items from the first one, and `reverse` of a string reads pieces backwards. `val` never sorts.
- No function requires a contiguous value larger than one slab.

## Source-backed assertions

A schema for knowledge graphs, built from ordinary labels, keys and statements. The engine has no code for it.

- `(:Claim {claim_id, proposition_key, slot_key, valid_from, valid_to})`: one asserted fact. `proposition_key` names the fact (subject, predicate, object); `slot_key` names its subject and predicate, so two claims with one slot and different propositions disagree. Valid time is `[valid_from, valid_to)`, both optional. Node key `claim_id`; indexes on `proposition_key` and `slot_key`.
- `(:Source {source_id, revision, withdrawn})`: one revision of a source. The node key is `(source_id, revision)`.
- `(:Source)-[:SUPPORTS {extractor, score}]->(:Claim)`: the source asserts the claim. Extractor and score are optional.
- Queries over it answer four questions: the live sources that support a proposition; the propositions of a slot whose live supports conflict over overlapping valid time; the claims that lose their last live support if a given source is withdrawn; and the facts valid at a given time. A live support is one whose source has `withdrawn` false.
- Withdrawing a source sets `withdrawn` on its `Source` record. This is one transaction of one record however many claims the source supports, so every answer changes at once at its commit, and readers that began earlier keep the old answers.
- A write that needs approval is stored as data first, as a `(:Proposal {proposal_id, statement, params, state})`. Accepting it applies the statement in a fresh transaction. That transaction first checks the state the proposal was made against and creates an `(:Application {application_id})` under its node key, so a proposal is applied at most once.
- The RDF form uses ordinary statement resources: a claim is a resource with its proposition's subject, predicate and object and its valid time, and supports link sources to it.

## Interface

```c
/* val.h — layer 8. Pure unless a builder or reader touches pages. `run_ctx` is the neutral context of base.h. */
typedef struct val_ref { uint8_t tag; uint8_t pad[7]; union { int64_t i; double f; cn_slice s; uint8_t raw[40]; } u; } val_ref; /* 48 bytes; raw holds the lob_loc of a LOB_REF */
struct val_sink { cn_status (*write)(struct val_sink *, const uint8_t *bytes, uint32_t n); }; /* a builder, a hash or a buffer */
bool val_decode(base_cursor *in, val_ref *out); /* false on a broken encoding; the caller picks the CN_ERR_CORRUPT_* */
cn_status val_key(const val_ref *value, uint8_t mode, struct buf_pool *pool, struct val_sink *key_out); /* pool reads a LOB_REF; nullptr is CN_ERR_ARGUMENT for one */
cn_status val_equal(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *, int8_t *tri); /* 1, 0, −1 = null */
cn_status val_compare(const val_ref *left, const val_ref *right, uint8_t mode, struct val_ctx *, int8_t *ord, uint8_t *rel); /* rel: LT, EQ, GT, UNORDERED (NaN: every relational test false), NULL */
cn_status val_encode(const val_ref *value, struct val_sink *sink); /* the value encoding val_decode reads; CN_ERR_ARGUMENT for what it refuses, CN_ERR_UNSUPPORTED past an inline value */
cn_status val_builder_init(struct val_builder *, struct run_ctx *, uint8_t tag); /* string, bytes, IRI, list or map; CN_ERR_TYPE for others */
cn_status val_builder_append(struct val_builder *, cn_slice bytes); /* content bytes, or item encodings of any length (a map's keys before their values), cut anywhere */
cn_status val_builder_finish(struct val_builder *, val_ref *out); /* inline: out borrows the builder's page until close; past 1,000 encoded bytes: a LOB_REF to the caller's temp large value, holding the encoding after the tag (04-format.md) */
void val_builder_close(struct val_builder *); /* frees the page and an unfinished large value, after any result */
void val_builder_keep(struct val_builder *, val_ref *value, uint8_t bytes[FMT_INLINE_VALUE_MAX]); /* a value kept past the turn: an inline one moves to bytes and its page is unpinned, as a task holds no pin between turns */
cn_status val_reader_open(struct val_reader *, const val_ref *, struct run_ctx *); /* the content of a string, bytes or IRI, inline or large (through lob_read) */
cn_status val_reader_read(struct val_reader *, uint8_t *dst, uint32_t cap, uint32_t *n); /* CN_EOF after the last byte */
cn_status val_src_open(struct base_src *out, struct val_reader *, const val_ref *, struct run_ctx *); /* that content as a base_src, read in pieces */
cn_status val_items_open(struct val_items *, const val_ref *, struct buf_pool *pool); /* a list, set or map, inline or large; no page held between calls */
cn_status val_items_next(struct val_items *, val_ref *key, val_ref *value); /* one item, a map's key with it; past an inline value, ptr nullptr and the length; CN_EOF after the last */
cn_status val_items_read(const struct val_items *, bool key, uint64_t off, uint8_t *dst, uint32_t cap, uint32_t *n); /* pieces of the last key or value */
cn_status val_items_open_item(struct val_items *child, const struct val_items *parent); /* the items of parent's last value, a list, set or map */
cn_status val_dec_parse(const struct base_src *text, struct val_sink *sink); /* decimal text read in pieces to its value encoding */
cn_status val_dec_text(const val_ref *value, struct val_sink *sink);         /* plain notation */
cn_status val_dec_div(const val_ref *left, const val_ref *right, int64_t scale, uint8_t rounding, struct val_sink *sink); /* VAL_ROUND_DOWN, _HALF_UP, _HALF_EVEN */
cn_status val_float_parse(const struct base_src *text, double *out);
cn_status val_float_text(double value, struct val_sink *sink);
cn_status val_dec_digits(const val_ref *value, bool *negative, int64_t *scale, struct val_sink *digits); /* value = digits x 10^-scale, ASCII, first digit not 0 unless zero */
cn_status val_text(const val_ref *value, uint8_t style, struct val_sink *sink); /* VAL_TEXT_PLAIN or VAL_TEXT_JSON, scalars only */
cn_status val_temporal_parse(uint8_t tag, cn_slice text, struct val_sink *sink); /* the temporal text val_text prints, to a value encoding */
bool val_mode_eq_is_key(uint8_t mode, uint32_t tags_left, uint32_t tags_right);
struct val_xacc36 { int64_t limb[36]; uint64_t pinf, ninf, nan; }; /* bit 0 = 2^-1074 */
struct val_xacc72 { int64_t limb[72]; };                          /* bit 0 = 2^-2148, products */
void val_xacc_add(struct val_xacc36 *, double);                    /* and val_xacc_add_acc */
double val_xacc_round(const struct val_xacc36 *);                  /* and val_xacc72_round */
int val_xacc72_cmp(const struct val_xacc72 *, const struct val_xacc72 *);
bool val_xacc_encode(const struct val_xacc36 *, uint8_t out[288]); /* and val_xacc_decode, val_xacc72_encode (576 bytes) */
void val_xacc_add_product(struct val_xacc72 *, double a, double b); /* and val_xacc72_add_acc, val_xacc72_shift */
bool val_date_from_civil(int64_t year, uint32_t month, uint32_t day, int64_t *days);
void val_date_to_civil(int64_t days, int64_t *year, uint32_t *month, uint32_t *day);
cn_status val_temporal_add(const val_ref *temporal, const val_ref *dur, const struct val_tz *, val_ref *out);
const struct val_tz *val_tz_table(void); /* the embedded table */
bool val_tz_find(const struct val_tz *, cn_slice name, uint16_t *id); /* and val_tz_name */
cn_status val_tz_offset(const struct val_tz *, uint16_t id, int64_t utc_seconds, int32_t *offset);
cn_status val_tz_local(const struct val_tz *, uint16_t id, int64_t local_seconds, int32_t preferred, int64_t *utc_seconds, int32_t *offset);

/* store.h — layer 9. Engine workers, inside a transaction context. */
enum : uint8_t { STAT_NODES = 1, STAT_RELS, STAT_QUADS, STAT_PROP_VALUES, STAT_INDEX_KEYS };
enum : uint8_t { STORE_GRAPH_CREATE = 1, STORE_GRAPH_CLEAR, STORE_GRAPH_DROP };
enum : uint8_t { CAT_GRAPH = 1, CAT_CONSTRAINT, CAT_INDEX, CAT_FT_INDEX, CAT_VEC_INDEX, CAT_PROCEDURE, CAT_SETTING };
enum : uint32_t { STORE_ROWS_MAX = 128, STORE_ITER_BYTES = 10240 };
/* kind FMT_TAG_NODE: node; FMT_TAG_RELATIONSHIP: node is the source, then type, dst and rel_id. 48 bytes. */
struct store_owner { uint8_t kind; uint8_t pad[7]; uint64_t graph, node, type, dst, rel_id; };
/* One descriptor as of one catalog version; body holds len bytes, the rest zero. 1,000 bytes. */
struct cat_entry { uint64_t catalog_version, id; uint8_t kind, state; uint16_t len; uint8_t pad[4]; uint8_t body[976]; }; /* CAT_BODY_BYTES: the row is an inline value */
struct cat_index { uint64_t id, graph, label, key_index; uint64_t props[CAT_PROPS_MAX /* 8 */]; cn_slice spec; uint8_t index_kind, element, n_props; uint8_t pad[5]; };
struct cat_constraint { uint64_t id, graph, label, key_index; uint64_t props[CAT_PROPS_MAX]; cn_slice spec; uint8_t kind, element, n_props; bool unique; uint8_t pad[4]; };
cn_status store_cat_index_decode(const struct cat_entry *, struct cat_index *out);           /* CN_ERR_CORRUPT_PAGE; spec borrows the entry */
cn_status store_cat_constraint_decode(const struct cat_entry *, struct cat_constraint *out);
struct store_shape { uint64_t pages, entries; uint8_t height; uint8_t pad[7]; };
struct store_maint { alignas(8) uint8_t opaque[STORE_MAINT_BYTES /* 2,560 */]; }; /* a drain, trim or purge task between its steps, zeroed before the first */
/* Slotted keyspaces: the visible rows as logical keys and value encodings (the flag byte removed), in the iterator's
   slab until the next call. A MERGE_SUM row's value is the integer encoding of its sum. */
struct store_row { cn_slice key, value; uint64_t leaf; /* the base leaf page the row came from; 0 for a row from the delta */ bool value_is_lob; uint8_t pad[7]; };
struct store_rows { uint32_t n; uint32_t pad; struct store_row row[STORE_ROWS_MAX]; };
struct store_iter { alignas(8) uint8_t opaque[STORE_ITER_BYTES]; };
/* Any thread, an engine worker included, after txn_mgr_open; the caller puts the result in txn_env.store. MEM_ACC_FIXED. */
cn_status store_open(mem_runtime *, struct txn_mgr *, const uint8_t hash_key[16] /* the database's cut-key hash key: the root's random db_id */, uint32_t claim_slots, uint32_t cat_entries, struct store **out);
cn_status store_start(struct store *);   /* host thread, once, before the first statement; CN_ERR_MISUSE on a second call */
void      store_close(struct store *);   /* host thread if started; any thread otherwise */
uint64_t  store_fixed_bytes(uint32_t claim_slots, uint32_t cat_entries);
cn_status store_graph_resolve(struct txn *, const struct base_src *name, uint64_t *graph); /* instance id at the snapshot; name read in pieces */
cn_status store_graph_default(struct txn *, uint64_t *instance, uint64_t *catalog_id); /* the graph named "default" at the snapshot; CN_ERR_ENTITY_NOT_FOUND when that name is gone */
cn_status store_graph_create(struct txn *sys, struct store_wstate *, struct sch_wait_desc *, const struct base_src *name, uint64_t instance); /* ckpt_create, inside its system transaction, on a worker, with the name "default" and instance 1: the name (written in that transaction), descriptor and KS_GRAPHS(instance, 0) row; CN_ERR_ARGUMENT when the name exists. Instance 1 is reserved for the default graph, so every instance allocator starts at 2 */
cn_status store_graph_replace(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct base_src *name, uint64_t new_graph); /* drop, clear, fast load: a new descriptor version naming new_graph and its KS_GRAPHS(new_graph, 0) row; creates a missing name; 0 drops the name; resumes like a change */
/* One per writing operator, zeroed before each change. A call that returns CN_WAIT armed w and keeps in st which
   redo records it appended and which installs it made; the caller calls again with the same arguments and st. */
struct store_wstate { alignas(8) uint8_t opaque[256]; };
cn_status store_node_create(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, uint64_t label_set, uint64_t *node);
cn_status store_node_delete(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, uint64_t node, bool detach);
cn_status store_node_set_labels(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, uint64_t node, uint64_t label_set);
cn_status store_prop_set(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct store_owner *, uint64_t prop, const val_ref *v); /* null deletes */
cn_status store_rel_create(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, uint64_t src, uint64_t type, uint64_t dst, uint64_t *rel_id);
cn_status store_rel_delete(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, uint64_t src, uint64_t type, uint64_t dst, uint64_t rel_id);
cn_status store_quad_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, const uint64_t spog[4], bool *was_new);
cn_status store_quad_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, const uint64_t spog[4], bool *existed);
cn_status store_named_graph_op(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint64_t graph, uint64_t g, uint8_t op /* CREATE, CLEAR, DROP */, bool silent);
cn_status store_index_range(const struct txn *, uint64_t graph, uint64_t index, const val_ref *values, uint32_t n, uint8_t *low, uint32_t *low_len, uint8_t *high, uint32_t *high_len); /* KS_KEY [low, high) of an equality probe, each bound at most FMT_KEY_MAX bytes, cut past 400 bytes as written, so the caller compares full values */
cn_status store_index_span(const struct txn *, uint64_t graph, uint64_t index, const val_ref *from, const val_ref *to, bool prefix, uint8_t *low, uint32_t *low_len, uint8_t *high, uint32_t *high_len, bool *any); /* KS_KEY [low, high) of an index of one property: the values of one type group from *from to *to with both ends, nullptr for an open end, or the strings that start with *from; any false when no value can be there */
cn_status store_term_find(struct txn *, uint64_t graph, const val_ref *term, bool *found, uint64_t *id); /* KS_TERM2ID at the latest committed state, or the inline id; no interning */
cn_status store_ft_term_part(struct txn *, const val_ref *term, uint8_t *out, uint32_t *len, bool *cut); /* the term's value component in KS_FT_TERM's key, out of STORE_FT_PART_MAX bytes */
cn_status store_ft_term_find(struct txn *, uint64_t graph, uint64_t index, const val_ref *term, bool *found, uint64_t *id); /* KS_FT_TERM at the latest committed state; no interning; CN_ERR_TYPE for a non-string */
cn_status store_term_get(struct txn *, uint64_t graph, uint64_t id, struct val_sink *out); /* inline ids decoded, others from KS_ID2TERM; CN_ERR_ENTITY_NOT_FOUND */
/* The same term as a value: an inline one borrows buf (FMT_INLINE_VALUE_MAX + 1 bytes), a longer one is the LOB_REF of
 * its database large value, valid while the transaction's view is. Operators read terms this way, so a term of any
 * length costs them one fixed buffer. */
cn_status store_term_value(struct txn *, uint64_t graph, uint64_t id, uint8_t *buf, val_ref *out);
cn_status store_intern_n(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index, const val_ref *entries, uint32_t n, uint64_t *ids); /* kind: FMT_NAME_LABEL to FMT_NAME_GRAPH or FMT_NAME_SCHEMA in KS_NAMES (graph 0, a string entry); 0 in KS_TERM2ID (any term; an inline one returns its inline id; KS_ID2TERM written with it) and KS_FT_TERM (strings; a cut key keeps the term after the id); index: the KS_FT_TERM index, else 0. Every missing entry queued at once; one CN_WAIT until their system transaction is acknowledged. Names and terms of any length, a large value (LOB_REF) included */
cn_status store_intern_each(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint16_t dict_keyspace, uint8_t kind, uint64_t graph, uint64_t index, uint64_t n, cn_status (*entry)(void *, uint64_t i, val_ref *), cn_status (*id)(void *, uint64_t i, uint64_t id), void *ctx); /* entries through a callback */
cn_status store_intern_set(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint8_t kind, const uint64_t *ids, uint32_t n, uint64_t *set_id); /* FMT_NAME_LABEL_SET or FMT_NAME_PROP_SET, n strictly ascending ids, any n; store encodes the set key */
typedef cn_status store_id_fn(void *ctx, uint64_t idx, uint64_t *id);
cn_status store_intern_set_each(struct txn *, struct store_wstate *, struct sch_wait_desc *, uint8_t kind, uint64_t n, store_id_fn *id_at, void *ctx, uint64_t *set_id); /* the same, the ids read by position through id_at, each possibly more than once: a set the caller holds in pages */
cn_status store_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice logical_key, const val_ref *v); /* generic install, for index keyspaces: a value encoding; a LOB_REF past the inline limit becomes a database large value */
cn_status store_put_raw(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice logical_key, cn_slice bytes); /* the fixed-layout values of 04-format.md (KS_FT_OWNER, KS_FT_POST, KS_FT_DOC), 1 to FMT_INLINE_VALUE_MAX bytes */
cn_status store_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice logical_key);
cn_status store_pmeta_put(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct store_owner *, uint64_t prop, uint64_t ordinal, uint64_t meta, const val_ref *v); /* KS_PMETA with the owner's record key unchanged; CN_ERR_ENTITY_NOT_FOUND for an owner the writer does not see */
cn_status store_pmeta_del(struct txn *, struct store_wstate *, struct sch_wait_desc *, const struct store_owner *, uint64_t prop, uint64_t ordinal, uint64_t meta);
cn_status store_add(struct txn *, struct store_wstate *, struct sch_wait_desc *, cn_slice logical_key, int64_t delta); /* MERGE_SUM */
cn_status store_graph_changed(struct txn *, uint64_t graph, bool *changed); /* a catalog version of graph committed after S, at the latest committed state */
struct store_cat_cursor { uint64_t graph, next_id; uint8_t kind; bool done; uint8_t pad[6]; }; /* resumable from itself */
void      store_constraints_open(struct txn *, uint64_t graph, struct store_cat_cursor *);
cn_status store_constraints_next(struct txn *, struct store_cat_cursor *, struct cat_entry *out); /* constraints and indexes of graph at S; CN_EOF */
/* lo and hi: logical keys, [lo, hi); index 0 outside index keyspaces; selects the base tree (tag, graph, index). One slab
   of ctx's account until store_iter_close. */
cn_status store_iter_open(struct store_iter *, struct txn *, const struct run_ctx *, uint16_t keyspace, uint64_t graph, uint64_t index, cn_slice lo, cn_slice hi, const struct bt_pred *);
cn_status store_iter_range(struct store_iter *, cn_slice lo, cn_slice hi);   /* another range of the open iterator, within the turn that opened it: the rows of a close and open, read from the base leaf the iterator is on when the range lies in it (`bt_seek_from`), the base found again only after a fold */
cn_status store_node_has_label(struct txn *, uint64_t graph, uint64_t node, uint64_t label, bool *has);   /* one read of `KS_LABEL` when the node has the label; else the node's record tells a node without it from CN_ERR_ENTITY_NOT_FOUND */
cn_status store_iter_next_block(struct store_iter *, struct fmt_block *out);    /* packed keyspaces: visible rows only; CN_EOF */
cn_status store_iter_next_column(struct store_iter *, struct fmt_block *out, struct fmt_numbers *numbers); /* same visibility, optional numeric view until the next call */
cn_status store_iter_next_rows(struct store_iter *, const struct store_rows **out); /* every keyspace; CN_EOF; after CN_ERR_NO_FRAME the next call goes on past the last row given */
void      store_iter_close(struct store_iter *);            /* releases pins and the slab; safe zeroed */
cn_status store_row_lob(const struct txn *, cn_slice value, lob_loc *out); /* a large row's fmt_lob bound for lob_read */
cn_status store_tree_build_open(struct txn *, uint16_t keyspace, uint64_t graph, uint64_t sub_id, struct store_tree_build *);
cn_status store_tree_build_add(struct store_tree_build *, struct sch_wait_desc *, cn_slice key, cn_slice value, bool value_is_lob); /* value_is_lob: the value is a temp large value's lob_loc, after a packed keyspace's other columns; store copies it into runs of the build's own KS_STAGED build */
cn_status store_tree_build_end(struct store_tree_build *, struct sch_wait_desc *, struct store_tree_ref *out); /* CN_WAIT while a freeze is pending */
cn_status store_tree_build_abort(struct store_tree_build *, struct sch_wait_desc *); /* a build not ended frees the runs of its own KS_STAGED build (bt_meta_reclaim_build_step); the transaction's other trees stay; CN_WAIT while a freeze is pending */
cn_status store_tree_publish(struct txn *, const struct store_tree_ref *refs, uint64_t n); /* via txn_publish_set: the commit takes the checkpoint path; refs is copied */
cn_status store_name_find(struct txn *, uint8_t kind, const struct base_src *name, bool *found, uint64_t *id); /* latest committed, no interning */
cn_status store_name_get(struct txn *, uint8_t kind, uint64_t id, struct val_sink *out); /* a label, type or property name's text at the view, any length; CN_ERR_ENTITY_NOT_FOUND, CN_ERR_ARGUMENT for a set kind */
cn_status store_catalog_get(struct txn *, uint8_t kind, uint64_t id, struct cat_entry *out); /* CN_ERR_ENTITY_NOT_FOUND */
cn_status store_catalog_read(struct txn *, uint8_t kind, uint64_t id, uint8_t *val, uint32_t cap, uint32_t *len, bool *is_lob); /* the whole stored value: the KS_CATALOG bytes value (state u8, body) or, with is_lob, its large-value reference; cap at least FMT_INLINE_VALUE_MAX + 1; not cached */
cn_status store_stat_read(struct txn *, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value);
cn_status store_stat_estimate(struct txn *, uint64_t graph, uint8_t stat, const uint64_t subject[3], int64_t *value); /* store_stat_read for a value that chooses how to run, never an answer: not recorded as read (07-mvcc.md, Serializable transactions) */
cn_status store_element_labels(struct txn *, const struct store_owner *, cn_status (*label)(void *, uint64_t), void *ctx); /* at the view; a relationship gives its type; CN_ERR_ENTITY_NOT_FOUND */
cn_status store_element_props(struct txn *, const struct store_owner *, cn_status (*prop)(void *, uint64_t prop, cn_slice value_enc, bool is_lob), void *ctx); /* streamed, ascending prop */
cn_status store_tree_shape(struct txn *, uint16_t keyspace, uint64_t graph, uint64_t index, struct store_shape *out); /* the base tree's; zero when it has none */
cn_status store_drain_step(struct store *, const struct run_ctx *, struct store_maint *, struct sch_wait_desc *); /* a trim step while a KS_DRAIN row is left, else a drain step of the next tree with a version at or below M (05-tree.md, Drain); sets and clears the begin gate; CN_EOF once a pass folded nothing */
cn_status store_trim_step(struct store *, const struct run_ctx *, struct store_maint *, struct sch_wait_desc *); /* of the first KS_DRAIN row; CN_EOF when none is left */
cn_status store_purge_step(struct store *, const struct run_ctx *, struct store_maint *, struct sch_wait_desc *); /* finds the next instance dropped below M, then the next tree of an index no catalog entry names, or deletes 64 delta leaves or frees 64 pages of the one being purged; CN_EOF when none is left */
void store_maint_drop(struct store_maint *); /* ends a task a step left in CN_WAIT; its staged pages wait for the reopen's reclaim */
```

A change returns `CN_WAIT` only between installs: before its first redo append, or at an edit boundary after an install. The state records the appends and installs made so far, so a resumed change appends and installs each record once. A `rel_id` or node id taken before the wait is kept in the state. Each stored large value gets a fresh staging owner, published by the edit that installs its entry.

`store_intern_n` looks every entry up at the latest committed state, queues the missing ones in one interning request, and returns `CN_WAIT` once; the re-call finds them all. New ids of one request are numbered in submission order. `store_intern_each` is the same request with entries read and ids returned through callbacks, so one request can hold more entries than memory. A statement that needs 10^6 new terms therefore waits for one system transaction, not 10^6.

A request is a ticket, one of 32 that `store` keeps for its life; with none free the statement waits until one is. The statement copies its missing entries into the ticket in the call that queues it: up to 1,024 bytes inline, past that into a temp stream of the statement's `run_ctx`, sealed and saved into the ticket, so the ticket holds no pointer into the statement and the task reads none. `store_stmt_clear` cancels a ticket still queued or being served; the task skips its entries if it has not started them, drops its stream and frees it after its system transaction. The interning task is spawned by `store_start`, a host-thread call made once after `store_open` and before the first statement, with its own owner, task slot and account, and stopped at `store_close` only if it was started; interning on a store never started is `CN_ERR_MISUSE`. The task runs urgent, takes every ticket queued when its system transaction begins, writes each missing entry with an id taken at that point, and resumes a commit that returned `CN_WAIT` alone. A name or set whose `KS_NAMEID` value passes 1,000 bytes is a large value under a fresh staging owner, published by the edit that installs it, and compared in pieces when a cut key has candidates. Terms follow the same rule: a `KS_ID2TERM` value past 1,000 bytes is the term as a large value, and a cut `KS_FT_TERM` entry whose id and term pass 1,000 bytes is a large bytes value whose body is that inline form. A request keeps each term's key component (its first 400 bytes, and its hash when cut) with its encoding, so the task never rebuilds a key from a large term. A set of any size is read back by position (`store_set_open`, `store_set_at`).

A maintenance step takes 4 slabs of its `run_ctx`'s grant, and more while it builds or frees. It holds its base tree's maintenance claim until it ends. It returns `CN_WAIT` with its wait armed, to be called again with the same task, while `CN_ERR_BUSY` means that another step holds the tree.

A base tree's keys are the logical keys without their tag, graph and index components, which its `KS_TREEDIR` key names: a packed tree's are its key columns as `u64` BE (05-tree.md), the `stat u8` of `KS_STATDELTA` and `KS_FT_STAT` widened to a column, a slotted tree's the remaining key bytes. The point reads (`store_stat_read`, `store_catalog_get`, `store_tree_shape`) run on an engine worker and use its decode scratch slab (`sch_worker_scratch(sch, 1)`) within the call. A `KS_CATALOG` value is a bytes value: the descriptor's state `u8`, then its body. `store_iter_next_rows` serves every keyspace, a packed row as its key columns and its other columns and value in the delta's value form; `store_iter_next_block` serves packed keyspaces and returns `CN_ERR_ARGUMENT` for a slotted one; when the delta holds no key from the base row under its cursor to the end of that row's decoded block, it copies those rows column by column without the per-row merge.
The merged read finds the first row of a packed block at or after its start key by bisection over the block's rows.

Errors: `CN_ERR_CONFLICT` (retryable), `CN_ERR_CONSTRAINT` naming the constraint (`base_error_set_diag`, `CN_DIAG_OTHER`, with `names[0]` the name the user gave it, since a constraint's catalog id is the id of its `FMT_NAME_SCHEMA` name), `CN_ERR_ENTITY_NOT_FOUND`, `CN_ERR_DISK_FULL`, `CN_ERR_TYPE`, plus storage errors.

## Data structures

| Structure | Size | Account |
|---|---|---|
| `val_ref` | 48 bytes | Caller |
| `store_owner` (node, or relationship `(src, type, dst, rel_id)`, with graph id) | 48 bytes | Caller |
| `store_iter` | 10,240 bytes: two cursors, the lookahead and last-emitted keys, a value copy, the recorded `fold_gen` | Caller, plus 1 slab of its `run_ctx` account |
| Maintenance claims | 24 bytes per background task slot | `ACC_FIXED` |
| Catalog cache slot | 264 bytes | `ACC_FIXED`, 256 entries at the minimum limit, more by `arena_bytes / 65,536` up to 65,536 |
| `val_ctx` (zone table and pool pointers, scratch for the comparison walk and a large-value window per side) | 16 bytes + 12 KiB of scratch | Statement control slab |
| `val_builder` | 232 bytes (with its `lob_writer`) + 1 temp page, pinned from finish to close; past an inline value, 1 slab and the large value's temp pages | Caller |
| `val_reader` | 80 bytes | Caller |
| `val_items` | 6,144 bytes | Caller |
| `val_xacc36`, `val_xacc72` | 312 and 576 bytes | Caller |
| Zone table | 229,360 bytes, embedded, read-only, part of the image | — |

## Invariants

1. In every snapshot, every relationship visible in `KS_OUT` is visible in `KS_IN` with the same four fields, and both of its end nodes are visible in `KS_NODE`. No two visible relationships of one graph instance share a `rel_id`.
2. An element's visible property keys are exactly the keys of its property set. No property, meta-property or index entry is visible for an element that is not visible.
3. Every quad visible in `KS_SPOG` is visible in `KS_POSG` and `KS_OSPG`, and each of its term ids resolves in `KS_ID2TERM` or is an inline id.
4. Every `KS_KEY` entry matches the current property values of its element, and every element covered by an index has its entry.
5. A term id, a name id and a `rel_id` denote the same thing forever. A node id is never reused.
6. The sum read from a `MERGE_SUM` key equals the true count in that snapshot.
7. Equivalent values in a mode have equal normalized keys in that mode. Equal values are equivalent in every mode with two exceptions: `CMP_GREMLIN`, where `1 == 1.0` and the two stay apart, and `CMP_SPARQL_VALUE` for an integer or decimal against a double, which are equal after promotion to double while their keys stay exact.
8. In every snapshot, `KS_LABEL` holds `(L, v)` exactly when node `v` is visible with label `L`, and `KS_RTYPE` holds `(t, v, r)` exactly when relationship `r` of type `t` from `v` is visible.

`cn_check` (20-c-api.md) checks 1 to 6 and 8, and invariant 7 of 18-search.md, by scanning, in bounded memory and with the external sorter.

## Memory and spill

Every structure here consists of tree pages. Builders and readers hold one page at a time. The catalog cache and the comparison contexts have a fixed size.

## Failure modes

| Failure | Result |
|---|---|
| Write to a missing or deleted element | `CN_ERR_ENTITY_NOT_FOUND`; openCypher maps it to `EntityNotFound` where the TCK requires |
| Unique, key or foreign-key constraint violated | `CN_ERR_CONSTRAINT`, statement rolls back |
| Stored value of a type the language cannot store | `CN_ERR_TYPE` (openCypher: `InvalidPropertyType`) |
| Zone id unknown to the embedded table | Value keeps its instant and offset; functions needing the zone rules return `CN_ERR_UNKNOWN_ZONE` |
| Unsupported RDF 1.2 term | `CN_ERR_UNSUPPORTED_RDF12` at parse or import |

## Tests

- `u_model_rel_identity`: parallel relationships, self-loops and concurrent parallel inserts get distinct `rel_id`s without any read. A bulk-loaded graph and later inserts never share a `rel_id`. `id(r)` is a unique 64-bit integer that round-trips through `=` and `IN` with and without a bound endpoint, and `elementId(r)` finds the relationship with one seek.
- `u_model_prop_set`: add, change and remove properties. `properties(n)` equals a reference, and a deleted node leaves no property, index or meta-property entry.
- `u_model_label_scan_equiv`: label scans and type scans equal a reference with clustered and scattered labels, with 1,000 label sets and 200 relationship types, after `SET n:L`, `REMOVE n:L`, deletes of the last relationship of a type from a node, and node deletes, at every snapshot.
- `store_element_prop` reads one property of an element with one point read at its `KS_NPROP` or `KS_EPROP` key. It reads the element itself only when the property is absent, to tell a missing property from an element that is not visible. An expression's `n.p` uses it, whereas `store_element_props` reads the element, its property set and every property (`u_store_write_paths` covers both).
- `u_store_wait_resume`: every write call, with an index on the property, is made to return `CN_WAIT` at each edit begin in turn: redo records, installs, statistics and index entries equal a run without waits.
- `u_store_merge_model`: compares the merged stream over a delta and a slotted base with a reference model at random snapshots. The data has the reader's own statements, aborted and invisible versions spread over leaves, tombstones, and `MERGE_SUM` keys with folded and unfolded increments. Each row names its base leaf, or none for a delta row. Ranges are cut inside a key group, and `fold_gen` changes at every read. Each key comes back once with its newest visible value, and a failed status read fails the read.
- `u_store_claim_race`: tasks on several threads claim trees with colliding and distinct keys in every order. One tree never has two holders, distinct trees are claimed at the same time, and every claim is given back.
- `u_store_cat_cache_version`: the cache hits only at the entry's catalog version, and a writer racing readers never yields a torn entry.
- `u_store_write_paths`: over a real delta and transaction manager with a stand-in commit, interning served by the task: the default graph created in a system transaction, a graph replaced, resolved and read back whole, names interned once (also names past 400 bytes) and sets refused out of order, nodes, a relationship and a property written, changed and removed, a detached delete, the exact counts after each, a row with no constraint passing and a NOT NULL failure naming its constraint as written, named graphs created twice (with and without `SILENT`) and dropped with their quads, a large property value that an index sees as its `LOB_REF` when replaced or removed, label changes moving a node into and out of an index and its delete reaching the index once per indexed property (entries prepared first), a relationship index seeing a property set and the relationship's delete, keys deleted and put again in one statement (the put wins) with a large and a raw value, inline terms read back from their ids, missing terms not found, a stored large value claiming 2^64−1 bytes refused as corrupt, `KS_KEY` probe ranges for one value, a tuple and a cut value, a set of 5,000 ids read by position interned once and found again, with an id out of order refused, strings of 999, 1,000 and 3,010 bytes after their tag interned and read back, a large term read as a value giving the reference of its database large value, a list of three 50 KB strings stored as a property and read back by item, `KS_KEY` entries following property sets, label changes and deletes, a duplicate refused naming its constraint, a second writer conflicting while the first is active and when it committed after the snapshot, cut-key twins under a constant hash told apart by their full values (inline and large), a change that keeps its cut bytes still checked, a foreign key checked at statement end (a child without a parent, a parent with a child deleted or re-keyed: refused; a child before its parent and a parent deleted before its children in one statement: accepted) with each side conflicting at once with the other's active writer, a deleted node's `KS_PMETA` entries tombstoned, a meta-property write and its owner's delete conflicting in both orders, and an endpoint rule checked at statement end (a relationship with a wrong end, a ruled label dropped from a node with such a relationship: refused, named by the rule; a relationship before its end's label, a label dropped before its relationship, an added label, a drop where no relationship of the type ends, another type: accepted) whose label drop and new relationship at that end conflict across writers in either order, while another type or a property change of the end does not; a 300 KB value written eight times against a conflict and cancelled eight times before its entry is installed, whose pages are allocated during each try and freed at each end, and an installed one that keeps its pages when its statement ends in an error.
- `u_store_intern_tickets`: new ids come in submission order, and a name that appears twice in one request is written once. A request past the inline bytes is spilled and its extents are returned. A name and a set past 1,000 bytes are stored as large values and found again. Names read back whole by id (an unknown id is not found, a set kind is refused). A commit that waits once is resumed. One statement is dropped while its ticket is queued (its entries are never written), and one while the task commits (its entries are kept). Each ticket is freed and the next request is served.
- `u_store_tree_build`: a packed `KS_NPROP` tree with row summaries and a slotted `KS_HIST` tree are built in one transaction under one staging owner, published by its commit and read back through the merged stream. A temp large value is copied into the slotted tree and read back to its last byte; a value that is not a `lob_loc` is refused. A third build of the same transaction is aborted and gives back every page it staged, the runs of its large value included, while the other two keep theirs. A keyspace of the meta tree, an index on a keyspace that has none, a missing index, keys out of order and a key of another graph are refused. A rollback gives back the pages of a finished build, published or not.
- `u_store_intern_race`: two statements intern the same new names at the same time, and each name gets one id every time.
- `u_stats_exact_counts`: after random creates, relabels, deletes, and quad writes in transactions that commit or abort, `STAT_NODES` counts per label and total and `STAT_RELS` counts per type and total, and `STAT_QUADS` counts equal scans of `KS_LABEL`, `KS_RTYPE`, and `KS_SPOG` at each snapshot.
- `u_store_sum_no_guard`: 16 writers add to a single `KS_STATDELTA` key, and no guard is taken (rank checker count). The sum is exact after commit, drain, and replay.
- `u_store_stat_read_long_txn`: one transaction adds 1 to a counter in each of 10,000 statements. A statistic read fixes as many pages after the last statement as after the first and reads the exact sum. After the rollback only the committed increment counts.
- `u_store_sum_no_guard_drain`: 16 writers add to one `KS_STATDELTA` key twice over on four workers, while drain steps run beside them. After the last drain and trim, the base alone holds the exact sum.
- `u_model_label_type_race`: two transactions delete the last two relationships of type `t` from node `v` while a third creates one, in every install and commit order: the type scan of `t` returns `v` exactly when a relationship of type `t` from `v` is visible, and the creator never conflicts with the deleters.
- `u_model_quads`: duplicate loads, the same triple in two graphs, `CREATE`/`CLEAR`/`DROP` with and without `SILENT`, an explicit empty graph that survives `CLEAR`, an implicit graph that ends when its last quad goes, blank-node scope across two imports, and inline and dictionary terms with non-canonical lexical forms.
- `u_model_graph_instance`: after a `DROP` and a re-creation, an older reader still sees the old data and a new one sees only the new instance. A `DROP` while another transaction has an unfinished write in the instance is `CN_ERR_CONFLICT`, and so is a later write into the dropped instance by a transaction that began before.
- `u_model_graph_instance_purge`: a read-write transaction older than a `DROP` holds the purge back. Once it ends, the purge removes every tree and delta row of the instance, while an older read-only reader still resolves the instance and reads it whole. The same holds once the `DROPPED` row has been drained into the base.
- `u_store_datatype_survives_purge`: a literal of graph 5 names a datatype IRI interned in graph 0; `DROP` of graph 5 and its purge to the end leave `store_term_get(txn, 0, id)` returning the IRI.
- `u_val_numbers`, `u_val_decimal` (against Python `decimal` on inline values, including division at every rounding), `u_val_temporal`, `u_val_modes` (each mode's equality, relation and key order, and random pairs whose keys must order as the comparison does).
- `u_val_key_prefix_free`: in every mode, over keys of values of every rank the mode orders, nested lists and maps, and strings and bytes holding `00` and `FF`, no key is a proper prefix of another. Complemented keys order in reverse, as composite and descending sort keys need.
- `u_val_float_text`: about 750 texts and 670 doubles generated with Python's `float` and `decimal` (halfway points between doubles and a hair either side, texts past 800 digits, subnormals, the range ends) parse to the same bits and print to the same text as in Python. The printed text parses back to the same bits.
- `u_val_zones`: every name finds its id; 3,000 instants and 3,000 local times in random zones against Python's `zoneinfo` on the same release; the rules in years 3000, 2400 and 100,000,000 in both hemispheres; overlap and gap choices; zoned additions across Stockholm's 2021 changes.
- `s_val_large`: a string, bytes, IRI, RDF literal, decimal, list, set, map and path each written as a temp large value key, equal and compare in every mode exactly as the inline value, against itself and a value just after it, on either side; 100 KB strings and bytes holding zeros against their twins in memory; a 100 KB list, map and path key to the key built from their items' keys, equal a copy and sort after themselves one item shorter; a 100 KB map whose extra last entry is null relates null to the shorter one, as inline maps do; map keys out of order, twice near the end or not UTF-8, a list's byte length, a byte after the last item or step, a long item or key past its container's end, a key length that starts in a long map and ends past it, a large string whose length disagrees with its content (also to `val_reader_open`), a decimal's sign and a literal's trailing byte are `CN_ERR_CORRUPT_PAGE`.
- `s_val_long_items`: a list of three 50 KB strings and a map holding a 2 MB string and a list of two 1,500-byte strings, built with `val_builder`, read back with `val_items` in pieces and through `val_items_open_item`, key to the key built from their items and compare equal to a copy and in order against a value differing in a last byte; a map of four 1,530-byte keys reads each key as a span, the first held in the window and the others running past it; two long decimals in one list each read their own limbs, and a limb of 10^9, a literal direction past right to left and long map keys out of order are refused with `CN_ERR_ARGUMENT`; strings of 999 encoded bytes after the tag stay inline and of 1,000 and 3,010 are large values holding their length then their bytes, read back through `val_reader`, also when written by hand in that form.
- `s_val_deep`: a list 200 deep around a 5 KB string keys to its built key, equals a copy and orders by the string's last byte; 100 levels of 1,000 items key with at most four times the page fixes of 25 levels of 4,000; 1,000 levels of alternating null and number pairs are unequal, ordered by the first unequal pair, and related as the first decided pair, null or less, in Cypher, and null in Gremlin.
- `s_val_items`: the items of an inline list and map, a nested list and map that come whole, a large list of 100,000 integers and a 100 KB large map, each item once and in order, `CN_EOF` at the end and after; another kind is `CN_ERR_TYPE`, a large value without a pool `CN_ERR_ARGUMENT`.
- `u_model_gremlin_meta` (a second value with no meta-property, a meta-property on ordinal 0 and on ordinal 2, and a sparse insertion, lookup and deletion at ordinals 2^32 − 1, 2^32 and 2^32 + 1), `u_model_userid` (`@id` reserved at creation with its fixed id; a node's and a relationship's id found; a second holder refused; a change moving the id; a delete freeing it, then another element taking it: accepted; a second writer conflicting while the first is active; cut twins under a constant hash told apart by their full ids), `u_model_foreign_key`.
- `u_model_index_contract`: a registered test index sees every change once, including label-only coverage changes, and its entries vanish with a statement rollback; a node delete reaches it as `on_change(old, null)` per indexed property; `on_change` meets a pending freeze at each of its installs and appends, and the index and the redo records equal a run without waits; an A → B → C change in one statement leaves only C; `stmt_drop` after a failed statement frees every extent.
- `u_val_decimal_scale_past_2_32`: a generated `xsd:decimal` literal `0.` followed by 2,147,483,647 zeros and `1`, streamed without being stored, binds to scale 2,147,483,648, is compared and printed back; a scale of `2^63` is refused with `CN_ERR_ARGUMENT`.
- `b_val` (with `-DCN_BENCH=ON`): `u_val_decimal_scale_past_2_32` with its elapsed-time bound checked: a sum, a difference and a text 2^32 limbs long stop on a sink error within a second.
- `u_val_mode_eq_is_key`: over every pair from a corpus of each tag (numbers that promotion makes equal, containers holding null and NaN, literals of other datatypes), in every mode, a pair the call accepts is equal under `val_equal` exactly when the keys are equal, and every pair of tags it refuses has values that tell the two apart; one refused pair refuses a set.
- `u_val_cypher_nan`: in `CMP_CYPHER`, NaN against 1, 1.0, NaN, 'a' and null for `=`, `<>`, `<`, `<=`, `>`, `>=`, in `ORDER BY` with 1.5 and null, and in `DISTINCT`, equal to Comparison1[8], Comparison2[5] and ReturnOrderBy1[11].
- `u_model_fkey_long_tuple`: a two-column foreign key whose two referenced values are 1 MiB strings, with `fmt_key_hash` replaced by a constant and two parents that share the first 400 bytes of the tuple: each child key is at most 512 bytes, cuts to the same bytes as its parent's `KS_KEY` value, and resolves to the right parent by full tuple comparison.
- `u_val_temporal_key_order`: dates, local times, times, datetimes and durations on both sides of the epoch and of zero (one day before 1970-01-01 among them): `memcmp` order of the keys equals time order.
- `u_val_path_body`: a path body whose node and relationship counts disagree, whose relationship does not join its neighbours, or with one byte after its last part is refused.
- `u_val_nested_items`: list, set and map items nested inside a value are checked as a whole value is. The test refuses a string, IRI, lexical form or language tag that is not UTF-8, a map key that is not UTF-8, map keys out of order or repeated, and an RDF direction without a language tag.
- `u_val_encode`: every value that the decoder reads encodes back to its bytes. A value that the decoder refuses is `CN_ERR_ARGUMENT`, and a value past 1,000 encoded bytes or a large-value reference is `CN_ERR_UNSUPPORTED`. The sink sees no byte of either. A sink error is returned to the caller.
- `u_val_builder_refused`: a builder with each of its page fixes and large value writes refused in turn returns `CN_ERR_NO_FRAME` once, then `CN_ERR_MEMORY_LIMIT` from append and finish.
- `u_val_builder_encoded`: an encoded builder takes a decimal parsed inline and at 3,000 digits, refuses a limb of 10^9, takes a 300-element vector and 20,000 nested lists in one pass with their heads, and refuses PROPERTY and INTEGER.
- `u_val_gremlin_containers` checks the key and the comparison of maps and paths in both forms.
- `u_val_builder`: a string built from pieces that split a character, and a list built from item encodings cut anywhere, finish as the value that their whole bytes encode. They read back in pieces through a reader and a source, with `CN_EOF` at the end. A value that passes 1,000 encoded bytes, through an append or through the head, is a temp large value: a string whose characters are split by appends and by the check's window reads back through a reader and a source, and a list holds its head after the tag, then the items. Broken content, inline or large, including bad UTF-8 at the end of a list item longer than an inline value, is `CN_ERR_ARGUMENT`, and a set is `CN_ERR_TYPE`. Every temp page is freed at close or by `lob_drop_temp`. `val_builder_keep` moves an inline string to the caller's bytes and leaves the worker with no pin.
- `u_val_xacc`: 414 sums and 307 product sums from `tests/unit/val/xacc_cases.py` (terms that cancel exactly, `DBL_MAX + DBL_MAX − DBL_MAX`, ties at the overflow edge and in subnormals, products past both ends of the double range, shifts by 1 and 2) round to Python's `Fraction` result; two halves merged give the same limbs as one pass; encodings order as the sums and decode to them; infinities and NaN are counted, merged and have no encoding.
- `u_val_text`: every scalar type in both styles, a decimal with scale ±2^62 and ±(2^63 − 1), a datetime with a named zone, the refused types, a large value, a bad style and a full sink.
- `u_val_dec_digits`: the sign, scale and digits of decimals and integers, including `INT64_MIN`. A float is `CN_ERR_TYPE`, and a full sink stops the digits.
- `u_val_temporal_parse`: every temporal text that `val_text` prints reads back to the same value, a named zone included. Other spellings of a value read too, among them a named zone without an offset, which takes the zone's offset at that time (the earlier one in an overlap, the time moved past a gap, as `datetime()` does). Impossible dates and times, offsets past 18 hours, a zone with another offset, an unknown zone, and durations that are empty, misordered or past 64 bits are `CN_ERR_ARGUMENT`.
- `u_model_ids_near_limit`: with the node-id, `rel_id`, label-set and property-set sequences at 2^63 − 2 and the catalog-id sequence at 2^63 − 1, a `CREATE` of two nodes and one relationship succeeds, the next create fails with `CN_ERR_ID_SPACE` and a new label with `CN_ERR_CATALOG_FULL`, each with nothing installed and the transaction still able to roll back.
- `u_model_ids_past_2_32`: node ids, term ids, `rel_id`s, counts, label-set ids, property-set ids and catalog ids (labels, relationship types, property keys, graph instances) above 2^32: a set dictionary whose next id is set past 2^32 by a test hook, and node and relationship records that carry those ids, read back, scanned by label and checkpointed.
- `u_check_clean`: a graph built with nodes, labels, relationships and properties passes the whole-graph check with no problem.
- `u_check_clean_after_writes`: after label, node, relationship and property writes, the whole-graph check still finds no problem.
- `u_check_stat_total`: the node statistic of the whole graph is one more than its rows, and the check reports that one statistic problem with the expected and found counts.
- `u_check_stat_label`: the node statistic of one label is one more than its rows, and the check reports that statistic problem for that label.
- `u_check_stat_prop`: the value statistic of one property is two more than its rows, and the check reports that statistic problem.
- `u_check_missing_twin`: the incoming entry of a relationship is deleted, and the check reports one twin problem on its outgoing entry.
- `u_check_missing_node`: a node's row is deleted, and the check reports two missing outgoing rows.
- `u_check_duplicate_rel`: a relationship gets a second outgoing entry with its incoming and type entries, and the check reports one duplicate in the outgoing keyspace and no twin problem.
- `u_check_empty_graph`: a graph with no nodes or relationships passes the whole-graph check with no problem.
- `u_check_cancel`: a whole-graph check with its cancel flag set stops with `CN_ERR_CANCELLED`.
- `u_check_resume_fault`: each call takes one record, or the check pauses after every second problem, and the same seven problems are reported.
- `u_check_resume_clean`: a clean graph checked in calls of 97 rows, with pauses, reports nothing.
- `u_check_label_missing`: a node's label entry is deleted, and the check reports one twin problem for the label and a label count that is one short.
- `u_check_label_extra`: an entry is added for a label that the node does not carry, and the check reports one twin problem and a label count that is one over.
- `u_check_nprop_missing`: a node property without its row is reported. The property's statistic moves too, so each walk reports two problems.
- `u_check_nprop_extra`: a row for a node property that the node does not carry is reported. The property's statistic moves too, so each walk reports two problems.
- `u_check_eprop_missing`: a relationship property without its row is reported. The property's statistic moves too, so each walk reports two problems.
- `u_check_eprop_extra`: a row for a relationship property that the relationship does not carry is reported. The property's statistic moves too, so each walk reports two problems.
- `u_check_pages_clean`: the page check of a clean store, run as a read-only transaction, finds no page problem.
- `u_check_pages_after_writes`: after label, node, relationship and property writes, the page check finds no page problem.
- `u_check_pages_unallocated`: clearing the space-map bit of a page that the root reaches is reported as an unallocated page.
- `u_check_pages_unreached`: setting the space-map bit of a page that nothing reaches is reported as an unreached page.
- `u_check_two_graphs`: with two graphs, the second of which has one wrong node total, the walk reports that graph's statistic and nothing of the first.
- `u_check_pages_duplicate_child`: the second child of the root links to the first child's page, and the check reports that page as having two parents.
- `u_check_pages_inexact_writer`: a page marked allocated but not reached is found when nothing changes. Here a writer commits between the first call and the rest, so the only row reported is an inexact one.
- `u_check_drained_clean`: a graph with base trees and a delta reports no problem, in one call and in small resumed calls, at both check levels.
- `u_check_faults_drained`: every injected fault case of the table is run on the drained graph.
- `u_check_dropped_graph`: a graph that is dropped at the snapshot is not walked for its statistic fault, and no listed graph reports it.
- `u_check_index_clean`: the indexed fixture, with three indexes declared before the nodes are written, passes the whole-graph check.
- `u_check_entry_missing`: an index entry of node 0 is deleted, and the check reports one missing index entry.
- `u_check_entry_extra`: the index entry of node 0 moves to node 2, which has no property p, and the check reports an entry with no covered row.
- `u_check_unique`: node 6 of label A takes the value of node 0 in the unique index, and the check reports that both owners hold the value.
- `u_check_index_stat`: the index key statistic is one more than its entries, and the check reports that statistic problem.
- `u_check_pause_once`: a sink that pauses the check at every finding receives a wrong dictionary row, the dictionaries' unequal counts and a wrong index key statistic once each.
- `u_check_quad_clean`: the quads of the clean fixture (three in the default graph, one in named graph 77) pass the check, and the quad total reads 4.
- `u_check_quad_order`: the quad (1, 2, 3) of the default graph is left only in the POSG index, and the check reports it.
- `u_check_term`: a quad whose subject is an id that is neither inline nor in the dictionary is reported.
- `u_check_name`: a label row of node 0 for a label id that no name has is reported.
- `u_check_quad_stat`: the quad statistic of one subject is one more than its quads, and the check reports one statistic problem.
- `u_check_cut_distinct`: two 600-byte values that are equal in their first 400 bytes are stored as distinct keys, and the check reports nothing.
- `u_check_cut_stat`: the index key statistic counts two cut entries plus one more, and the check reports that count as the statistic's problem.
- `u_check_cut_duplicate`: node 6 takes the cut value of node 0 in the unique index, and the check reports the two owners that hold equal full values.
- `u_check_rel_entry_missing`: the index entry of relationship 0 is gone, and the check reports it.
- `u_check_pages_interleaved`: the page check, interrupted after every call count of a walk by a drain step and a checkpoint, finds no problem on a clean graph except the inexact row.
- `u_check_model_interleaved`: the whole-graph check, interrupted after every call count by a drain step and a checkpoint, finds no problem.
- `u_check_fault_under_maintenance`: a damaged page of the delta tree is walked at each call count during maintenance, and only the damage and the inexact row are reported.
- `u_store_block_range`: a scan of 1,000 drained property rows by blocks takes every row from its block; with one row changed and one added in the delta it gives every row once and those two from the delta.

## Lessons applied

11 (64-bit ids), 14 (no RAM per row), 16 (bit-exact encodings), 20 (never retype silently), 26 (deleted entities keep identity and type), 27 (one equivalence per mode).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X7a adjacency order: node-first against type-first | Switch to type-first only if the weighted workload of 25-benchmarks.md improves by at least 10% and untyped hop p99 is no more than 5% worse. A second order per direction is added only if it repays its disk and write cost under the same rule | Node-first, one order per direction |
| X7c `rel_id` column cost for graphs built by single inserts | Add a `rel_id` encoding only if such a graph is more than 20% larger than its bulk-loaded equivalent; `rel_id`s are never renumbered, since `id(r)` must stay stable | Sequence values stored as they are |
| X9 relationship property copy in `KS_IN` order, measured on SNB reads of `KNOWS.creationDate` in both directions and SSSP weights; covering copy for wide node reads as an entity-major keyspace `(graph, node, prop) → value` in packed leaves, read as one range, absent properties absent, measured on W1 and SNB IS1 to IS7. | Add each as a declared option only if the workload it serves improves by 10% (copy) or 2x (wide reads) | One copy; one key range per property |
| X19 RDF orders | Add a fourth order, by predicate then subject or by graph first, only if a query of the SPARQL test mix reads 2x fewer pages with it | SPOG, POSG, OSPG |
