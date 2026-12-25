# Algorithms

## Responsibilities

- Run every algorithm of the roster on a graph of any size at any RAM limit: in RAM when its state fits the grant, otherwise from disk, and never refused for size.
- Give every algorithm one exact definition and one implementation, so its result is the same at every RAM limit and thread count.
- Make long runs observable, cancellable and resumable, with a fixed input snapshot and a stated delivery contract for their output.

## One implementation per algorithm

Every roster entry has exactly one implementation: the textbook algorithm over the paged containers of 10-operators.md (`pc_array`, `pc_bitmap`, `pc_stack`, `pc_queue`, `pc_pq`) and the external sorter. It reads relationships from the run's adjacency or, for one pass, from a `store_iter`.

- When the state fits, the containers are in slabs that the grant grows by, and the algorithm runs in RAM. When it does not, the same code runs with the containers on temp pages, and a random access can cost a page read.
- A run's account has 6 slabs: its control slab, one for a store iterator, and 4 for a sorter or `pc_pq`. The arrays of `alg_state_array` take none of them: each grows the grant by one slab at a time while memory is free, and goes to temp pages for good at the first slab it is refused. An array gives the grant back when it closes or parks. A run whose grant is asked for slabs parks arrays at its next turn, in the order they were opened, until the request is met. State arrays are opened once per run. In `betweenness`, `closeness`, `harmonic`, `apsp` and `similarity` the state is not cleared between sources: each element holds the ordinal of the source that wrote it, and an element with another ordinal reads as initial. Queues are closed and opened for each source, because a `pc_queue` does not free any page as it pops.
- All indexes are 64-bit: a state array for 9 billion relationships is one `pc_array`.
- Node ids of a graph may be sparse. State is indexed by rank. The rank map is built in one scan of `KS_NODE` (or `KS_LABEL` for a label projection) in id order: a `pc_array` of 264-byte blocks, one per 2,048 ids, each a 256-byte bitmap of present ids and the rank of the block's first present id, so a lookup reads one element; holes cost nothing. When the ids have no hole, the rank is the id less the smallest id, with no map; a range with holes keeps the map, since a hole read as a rank would be a node that does not exist. The inverse, rank to id, is a `pc_array` of 8-byte ids.
- Steps that are a sort in the textbook (Kruskal's edge order, grouping messages by target) use the external sorter.

## Adjacency

An algorithm that visits relationships more than once, or node by node, asks for an adjacency in its `plan`: one direction or both, and the rule its weights obey. The run builds it once, before `start`, and every edge iterator then reads it.

- One direction is three arrays: `off`, of `n + 1` 8-byte offsets, `far`, of neighbour ranks, 4 bytes each up to 2^32 nodes and 8 above, and, when weighted, `wgt`, of float64 weights. The relationships of rank `r` are the entries `off[r]` to `off[r + 1]`, in the order of the keyspace: type, neighbour id, `rel_id`.
- It is one scan of `KS_OUT` for outgoing relationships and one of `KS_IN` for incoming ones, with no sort, because the keys already have that order. Both ends become ranks and each weight is read once, in the scan. A weight the rule refuses fails the run there, whether or not the algorithm would reach the relationship.
- `'BOTH'` reads the outgoing entries of a node, then its incoming ones; a self-loop is in both.
- The undirected simple view is the same structure, built through the external sorter.
- `far` and `wgt` are in memory when they fit the free memory beside the state, which `plan` states; otherwise they are on temp pages from the start, and the state, which is read at random, has the memory. An iterator reads 128 entries at a time and, on pages, reads on past the node it is at, so a pass over the nodes in rank order reads the pages in sequence.
- Its size is `8(n + 1) + 4m` bytes per direction, `8m` more when weighted, for `m` relationships.
- The adjacency is no part of a saved state: a restored run builds it again from the pinned input.

`wcc` and `msf` make one pass and need relationship order or ids only, so they scan the store, as do `max_flow`, `min_cut` and the matchings, which build their own graph from one scan. `bfs` with a `max_level` and `khop` read the store node by node, because they may visit few nodes; so does `random_walk` when its steps are fewer than 1/128 of the relationships.

There are no other out-of-core kernels, such as destination stripes or sorted message passes.

## Roster

`louvain`, `leiden` and `random_walk` refuse a weight property with `CN_ERR_ARGUMENT`: the gains of `louvain` and `leiden` are exact 128-bit integers over relationship counts, and each step of `random_walk` is uniform over the relationships of the node.

Each definition fixes the result, including ties. Adjacency is the keyspace: `(type, neighbour id, rel_id)` in `KS_OUT` or `KS_IN`. Ties between values (labels, ids, predecessors) are resolved to the smaller id. `triangle_count`, `local_clustering`, `kcore`, `coloring`, `louvain`, `leiden`, `label_propagation` and `similarity` read the undirected simple view, built once for the run with the external sorter: the ranks of each node's neighbours, sorted, each once, without the node itself. Weighted algorithms read a named numeric relationship property; a missing or non-numeric weight is an error naming the relationship.

| Algorithm | Definition | State on paged containers | Output (positions) |
|---|---|---|---|
| `bfs`, `khop` | Levels from a source set over chosen types and direction | Queue, visited bitmap, level array | `node, level` (unit level, row within) |
| `sssp` | Non-negative weights: Dijkstra; distances are float64 sums in path order, ties by smaller predecessor id. Negative weights: Bellman–Ford per component; a reachable negative cycle is an error returning one cycle | `pc_pq`, distance and predecessor arrays | `node, distance, predecessor` (one unit) |
| `check` | The integrity check of the database (20-c-api.md, `cn_check`): option `level` 1 walks every page, 2 also the model of every graph; one row per problem | The walk's position | `severity, kind, page, keyspace, detail` |
| `wcc` | Component id = smallest node id in the component | Union-find arrays (parent, rank) over one scan of `KS_OUT` | `node, component` |
| `scc` | Tarjan with an explicit stack; component id = smallest node id | `pc_stack`, index, lowlink and on-stack arrays | `node, component` |
| `pagerank` (optionally personalized, weighted) | Power iteration from the uniform vector; option `damping` (0.85); dangling mass spread uniformly; each node's new value is the exact-accumulator sum of its in-neighbours' contributions in source-id order (read from the adjacency of incoming relationships); stops after `max_iterations` (20) or when the L1 change is below `tolerance` (1e-7) | Score array, two arrays of score over out-weight (this round's and the next's), out-weight array | `node, score` |
| `label_propagation` (Graphalytics CDLP) | Synchronous rounds; a node takes the most frequent neighbour label, smallest label on ties; fixed round count | Two label arrays; per node a count of neighbour labels: sorted in the run's control block while they fit (1,024), else through the external sorter, counted as they are read | `node, label` |
| `triangle_count`, `local_clustering` | Undirected simple view (parallel relationships and direction ignored, self-loops ignored); counts per node by sorted intersection of adjacency ranges in degree order | Count array | `node, triangles`; `node, coefficient` |
| `kcore` | Coreness by bucket peeling | Degree, bucket position and order arrays | `node, coreness` |
| `msf` | Kruskal on relationships sorted by (weight, source id, target id, `rel_id`) | External sort; union-find arrays | `relationship, weight` |
| `louvain` | Sequential Louvain: nodes visited in id order each pass; a node moves to the neighbouring community with the largest modularity gain, smallest community id on ties, only for a gain above `1e-12`; passes repeat until no move; then contraction; levels repeat until no gain. All sums use the exact accumulator | Community, degree and total arrays; per node its links per neighbouring community: sorted in the run's control block while they fit (1,024), else through the external sorter, summed as they are read; the contracted graph from the sorter into `pc_array`s of offsets, arcs and self weights. Level 0 is unweighted, and later levels carry integer weights, so every gain is an exact 128-bit integer | `node, community, level` |
| `leiden` | Louvain's move phase as above, then the refinement phase of Traag et al. (γ = 1): in id order, a node still alone in its refined community and well connected in its community joins a well-connected refined community of the same community whose gain is positive, picked with probability proportional to the exact gain by the random word `r` as the first whose running sum of gains passes `⌊r × total / 2^64⌋`; the generator is `SipHash-2-4` keyed by the 64-bit seed (both key halves) over the little-endian words (level, node), its 64-bit output taken as the random word; then aggregation on the refined partition, each aggregate node starting in its node's community; levels repeat until a level makes no move; communities are connected | As `louvain`, plus refined-community array and `pc_queue` | `node, community, level` |
| `betweenness` | Brandes over all sources (or a given source set), unweighted or weighted. Weights must be finite and strictly positive; zero, negative, NaN or infinite weights are `CN_ERR_ARGUMENT` naming the relationship, so the shortest-path graph of every source is acyclic. Unweighted distances are `u64` hop counts; weighted distances are sums in the exact accumulator (10-operators.md) and compared exactly, so equal distances are exact ties and every predecessor of `w` has a strictly smaller distance. Path counts are exact integers: 64-bit while they fit; past that, for the rest of that source, each count is a binary integer of 64-bit limbs in a paged `pc_array` of limbs that each source reuses from index 0, named by its (offset, length) element; a count that grows past its limbs moves to the top. Each relationship is one step of a path, so parallel relationships count separately; self-loops are ignored. Dependencies are float64 in pull form: nodes are taken in non-increasing distance, and for each `v`, `δ(v) = Σ (σ(v) / σ(w)) × (1 + δ(w))` over the relationships from `v` to a `w` with `d(w)` greater than `d(v)` on a shortest path (`d(w) = d(v) + 1` unweighted, `d(w) = d(v) + weight` exactly when weighted), summed in adjacency order, each ratio correctly rounded from the exact counts. The order among nodes at equal distance does not matter, since each `δ(v)` reads only strictly farther nodes. The per-node result sums sources with the exact accumulator (`val_xacc`); its 288-byte state per node is in the estimate | Per source: distance (8 bytes unweighted, the exact accumulator's canonical form weighted), count, dependency and source-stamp arrays, a visit-order array; one result array of accumulators | `node, score` |
| `closeness`, `harmonic` | From per-source BFS or SSSP distances; unreachable pairs contribute 0 (harmonic) or are excluded with the Wasserman–Faust scaling (closeness) | As `bfs` or `sssp`, one source at a time | `node, score` |
| `apsp` | One `bfs` or `sssp` per source in id order; rows `(source, target, distance)` streamed in (source, target) order; never stored unless the caller writes them. Row counts are 128-bit checked counters, so 5 billion nodes in one ring (2.5 × 10^19 pairs) are counted and resumed exactly | One source at a time | `source, target, distance` (major: source ordinal; minor: the row's ordinal within the source; unreachable pairs emit no row) |
| `similarity` (common neighbours, Jaccard, Adamic–Adar, resource allocation, preferential attachment) | For a given pair list, or top `k` per node with ties by id | Per pair: two adjacency ranges intersected; top `k` by `pc_pq` | `node1, node2, score` |
| `topological_sort`, `has_cycle` | Kahn's order, smallest id first among ready nodes | In-degree array, `pc_pq` of ready nodes | `node, position`; `has_cycle` |
| `max_flow` (and `min_cut`) | Maximum `s`–`t` flow. Integer and decimal capacities are computed exactly. Float64 capacities give the float64 result of FIFO push-relabel without the global relabel heuristic, whose operation order is fixed | Height and excess arrays; flow per relationship in a `pc_array` indexed by the relationship's ordinal in `KS_OUT` order | `value`; `min_cut`: `relationship` |
| `matching_bipartite` | Maximum cardinality; Hopcroft–Karp with nodes and neighbours in id order | Mate, level and queue arrays | `relationship` |
| `matching_general` | Maximum cardinality; Edmonds' blossom algorithm in its array form, roots in id order, one search per free root; neighbours in id order, and the arc taken to a neighbour is its smallest ordinal, as in `matching_bipartite`, whose relationship graph it reads; self-loops are ignored | Mate, parent, base and queue arrays; a search stamp per node, so a search clears nothing | `relationship` |
| `coloring` | Greedy colouring in id order, smallest free colour | Colour array; a `pc_array` that holds, per colour, the rank of the last node whose neighbour has it, so the smallest free colour is the first entry not marked by the current node and nothing is cleared between nodes | `node, color` |
| `random_walk` | Walker `i` at step `t` chooses by the generator `SipHash-2-4` keyed by the 64-bit seed (both key halves) over the little-endian words (walker, step), its 64-bit output taken as the random word | One walker at a time; paths streamed | `walker, step, node` |

A run holds at most one sorter or `pc_pq` at a time, of 4 slabs; a sorter grows its grant like an array, so with more free memory it merges in fewer passes, and gives the growth back when it closes or parks. Scans of the store take turns on one iterator of 1 slab, and reading the adjacency takes none. With the run's control slab that is the operator's 6 slabs.

Final-pass algorithms emit in rank order with major 0 and minor the row ordinal. `alg_unit_end` moves to the next major only when the unit emitted a row, so units that emit nothing leave the position alone.

| Units | Algorithms |
|---|---|
| One round | `pagerank`, `label_propagation` |
| One pass of a level | `louvain`, `leiden` |
| One source or walker | `betweenness`, `closeness`, `harmonic`, `apsp`, `similarity` (top `k` per node), `random_walk` |
| One level | `bfs`, `khop` |
| One bucket | `kcore` |
| One phase or augmentation | `matching_bipartite` (Hopcroft–Karp phase), `matching_general` (augmentation) |
| The whole run, so a resume restarts it and the estimate says so | `wcc`, `sssp`, `scc`, `topological_sort`, `has_cycle`, `triangle_count`, `local_clustering`, `coloring`, `msf` (its sorter holds every relationship until the edge pass ends), `max_flow` and `min_cut` (a push-relabel phase has no point where the queue is empty before the end) |

The roster has no approximate method.

## Cost honesty

- `algo.estimate(name, args)` returns whether the state and the adjacency fit the memory that is free now, their size, the page reads per pass when they do not fit (those of the adjacency alone when only it does not), the number of passes, the temp bytes, the rows and a time. The time counts 20 ns per node and relationship for a pass that fits and 100 µs per page read for one that does not; an unknown number of passes counts as one.
- When the state does not fit, random access to paged state makes a run slow. PageRank over 9 billion relationships with its state on disk takes about one page read per relationship per pass; with the state in memory and only the adjacency on disk, a pass reads the adjacency once in sequence. The estimate shows this before a run starts. The run is never refused for it.
- Exact `betweenness` and `apsp` over all sources at 1 billion nodes are estimated in years (about 285 years of relationship visits). They start when asked, report progress, and resume. Nothing is swapped for an approximation.
- The estimate also states the output size: `apsp` over `V` nodes emits up to `V²` rows.

## Jobs, snapshots and resume

An algorithm runs either inline in a statement (`CALL algo.pagerank(...) YIELD node, score`; cancel discards everything; a refused page, `CN_ERR_NO_FRAME`, starts the run again past the rows already given) or as a job. Each roster entry is the procedure `algo.<name>(labels, types, sources, options, weight, seed, dir)`, every argument optional and null by default: `labels` and `types` are lists of names, `sources` a list of nodes or node ids, `options` the entry's map, `weight` a property name, `seed` an integer and `dir` `'OUT'`, `'IN'` or `'BOTH'`. The operator turns names into ids as last committed; an unknown name is `CN_ERR_ARGUMENT`, not an empty view. Inline, the algorithm is the statement's `Algorithm` operator (6 slabs, 10-operators.md): it calls `step` once per turn on the statement's grant and emits rows downstream, and parking it moves its state to pages. Every algorithm runs at 6 slabs, because its state is paged containers and a sorter needs only 4 slabs. With `Algorithm` 6 and the stage overhead 5, the stage is 11 slabs, the execution part of `G_MIN`, and the parent stages are parked meanwhile, so an inline call fits `G_MIN` at `N = 1` at any nesting depth. An inline call streams any output, including `apsp` over 5 billion nodes, through stage cuts and `Apply` chunks of one chunk each. A job runs the same `alg_desc` as a background task with a background grant. The `Algorithm` operator runs as one instance: `exec_stage_plan` adds no parallel instance to its pipeline (as for `row_order = SEQUENCE`, 12-plan.md), and its batches carry sequence numbers in position order, so downstream exact aggregates see one order at every `N`. A job is submitted with `CALL algo.submit(name, args, {resumable: true, output: …})`. Submission runs only as an autocommit statement; inside an explicit transaction it fails with `CN_ERR_SEMANTIC`, as an index build does. A job reads its input through a read view on its pin, and writes its state, output and counters through its own short transactions on the current state. `algo.status`, `algo.output`, `algo.ack`, `algo.resume(job, {restart})`, `algo.cancel` and `algo.drop` are the job procedures, each a registry entry. They are table procedures (`FUNC_PROCEDURE_TABLE`) that read the database's `struct alg_env` through `exec_ctx.host`: `algo.submit(name, args, opts) YIELD job`, where `args` is a map of the inline signature's arguments by name and `opts` holds `output` (`'TABLE'`, the default, `'PROPERTY'` or `'STREAM'`), `resumable` (default false) and, for `PROPERTY`, `property`, a name interned on first use; `algo.status(job) YIELD state, units_done, units_total, rows, bytes_read, bytes_written, temp_bytes, state_bytes, pinned_bytes, acked`, with `units_total` null when unknown, `rows` a float past a 64-bit integer, and `acked` the list `[major, minor]`; `algo.output(job) YIELD major, minor, row`, the committed rows of a `TABLE` or `STREAM` job in order of position, each `row` the list of the algorithm's columns, and no row for a `PROPERTY` job; `algo.ack(job, [major, minor])`; `algo.resume(job, {restart})`; `algo.cancel(job)`; `algo.drop(job)`, which returns once the rows and the pin are gone; and `algo.estimate(name, args) YIELD fits, state_bytes, temp_bytes, page_reads, passes, rows, seconds, resumable`. A position's major and minor go out and come back as the integer with the same 64 bits. An unknown job is `CN_ERR_ARGUMENT`.

- A large argument has a reference tag in the job row. Its value lives in `KS_JOBSTATE(job, name)` under `labels`, `types`, `sources` or `options` until the job is dropped. Short argument lists fit the control slab, and longer ones spill into paged arrays.
- A job has a row in `KS_JOB` that contains its id, its name, arguments, definition version, the `csn` and epoch of the input, state, unit counter, output position, and progress counters.
- Input snapshot. A job's input is the committed image at its submission commit's `csn`, not the submitting transaction's snapshot: commits between that snapshot and the submission are part of the input, and the arguments are values fixed at submission. Every job, resumable or not, is pinned, so it reads exactly the submission commit's image: its submission is a checkpoint commit (08-log-recovery.md) that also adds a durable pin to the root record: the job id and a copy of that very root's epoch, `ckpt_csn`, `meta` reference and delta reference. The pin therefore names an image whose every page is durable before the pin exists, in the same root write. A pin counts as a referenced view for page release (05-tree.md). Recovery recreates a frozen view from each pin before it releases anything. At most 4 pins exist; a fifth job gets `CN_ERR_BUSY`. The pin is removed by the checkpoint commit that ends or drops the job, and the open drops a pin that no `KS_JOB` row names. Each of the 4 job slots has its scheduler task from the open on, so a committed submission always starts. A job that is not resumable is not restarted after a crash: `job_resume_all` marks it failed and drops its pin. The pages a pin holds back count against `max_file_bytes`; `cn_memory_stats` reports the number of pins (`durable_pins`).
- State checkpoints: at unit boundaries (round, source, level, augmentation phase) the job may commit one transaction that writes its state as large values under `KS_JOBSTATE(job, name)` (streamed through `lob_writer`, never held whole), deletes the previous state values, and updates `KS_JOB`. The state is the run's persistent `pc_array`s (`alg_state_array` with `persist`) streamed in index order, plus the algorithm's control block (`self_bytes`, at most one slab), written whole. A restore opens the run on the same pinned input, rebuilds the rank map and the simple view, which depend only on that input, then reads the control block and the arrays back and goes on from the boundary; `start` is not called. At a unit boundary no sorter, `pc_pq`, `pc_stack` or `pc_queue` is open; a stack or queue that lives across units is a persistent `pc_array` with its counters among the scalars. A checkpoint is written at a boundary when the time since the last one is at least 4 times what the last one took, and at every boundary of a `STREAM` job. A state above the log-path limit makes this a checkpoint commit. Before the commit a restart sees the old state and the old counters, after it the new ones. The deleted state values are released at a later step although the job's durable pin lives: the pin is older than every page they were written to, and a view older than a run's first write does not hold it (05-tree.md rule 4). So a job keeps on disk its current state and the input pages its pin holds, not every round's state. No file or directory outside the database is created.
- Output positions: every output row has a position `(major u64, minor u64)`, in lexicographic order (the Output column of the roster). Minors are dense within a major, and a position always has the same row.
- `TABLE` output: the rows are written to `KS_JOBOUT(job, major, minor)` in the transaction that writes the job's next state checkpoint, so output and progress commit together.
- `PROPERTY` output: the values are written to a node property in that same transaction, and the graph's full-text and vector indexes are maintained with them.
- `STREAM` output: the rows are written like those of `TABLE`, with a checkpoint at every unit boundary. After that commit the job waits until every position it has written is acknowledged, then computes the next unit; the last unit ends the job without a wait. The client reads the rows with `algo.output` and acknowledges with `algo.ack(job, position)`, a commit that writes the position alone under `KS_JOBSTATE(job, "ack")`, a key the job never writes. A restarted job goes on from its last checkpoint and does not write a row again whose position is acknowledged. Delivery is at least once: a client that crashed before its acknowledgement reads those rows again and removes repeats by position.
- Resume refuses when the definition version in `KS_JOB` differs from the binary's (`CN_ERR_JOB_VERSION`), and restarts from the beginning only on request.
- Progress: `algo.status(job)` reads the job's row as of its last checkpoint, with the columns given above.
- A cancel is checked at every turn. On a disk-full error the job stops at its last checkpoint in the state `PAUSED_DISK_FULL`. The transaction that records how a job ended is tried again until it commits (07-mvcc.md). A refused page (`CN_ERR_NO_FRAME`) ends no job: 100 ms later it runs again from its last checkpoint.

## Interface

```c
/* Layer 14: graph algorithms and jobs. One task drives a run; a run is never shared between tasks. */

struct txn;
struct sch_wait_desc;
struct txn_mgr;
struct ckpt;
struct sch;
struct tmp_space;
struct exec_funcs;
struct alg_jobs;

/* Filled by api at open, borrowed for the database's life. */
struct alg_env {
    struct txn_mgr *mgr;
    struct ckpt *ckpt;
    struct sch *sch;
    struct mem_runtime *runtime;
    struct tmp_space *temp;
    struct buf_pool *pool;
    struct alg_jobs *jobs; /* job_table_open's */
};

enum : uint32_t {
    ALG_SLABS_MIN = 6,     /* the inline Algorithm operator */
    ALG_JOB_SLABS_MIN = 8, /* a job's background grant */
    ALG_STATE_MAX = 16,    /* containers registered per run */
    ALG_COLS_MAX = 8,
    ALG_RUN_BYTES = 1024,
    ALG_EDGE_ITER_BYTES = 3072,
};

enum alg_flag : uint32_t { ALG_SIMPLE_VIEW = 1u };
enum alg_dir : uint8_t { ALG_DIR_OUT = 1, ALG_DIR_IN = 2, ALG_DIR_BOTH = 3 };
enum alg_mode : uint8_t { ALG_MODE_TABLE = 2, ALG_MODE_PROPERTY, ALG_MODE_STREAM };
enum alg_job_state : uint8_t {
    ALG_JOB_RUNNING = 1,
    ALG_JOB_WAIT_ACK,
    ALG_JOB_PAUSED_DISK_FULL,
    ALG_JOB_DONE,
    ALG_JOB_FAILED,
    ALG_JOB_CANCELLED,
};

/* An output row's place: lexicographic order; minor is dense within a major. */
struct alg_pos {
    uint64_t major;
    uint64_t minor;
};

/* An output column as the function registry lists it: one value tag of 04-format.md, and null when nullable. */
#define ALG_COL(text, tag, nullable) {(text), sizeof(text) - 1, 1u << (tag) | ((nullable) ? 1u << FMT_TAG_NULL : 0u)}

/* Borrowed for the call that takes them; lists and the options map may be large values. */
struct alg_args {
    val_ref labels;  /* list of label ids, or null for every node */
    val_ref types;   /* list of type ids, or null for every relationship */
    val_ref sources; /* list of node ids, or null for every node */
    val_ref options; /* map; each algorithm's plan refuses keys it does not list */
    uint64_t graph;
    uint64_t weight_prop; /* 0: unweighted */
    uint64_t seed;
    uint8_t dir;
    uint8_t pad[7];
};

struct alg_estimate {
    uint64_t state_bytes;
    uint64_t temp_bytes;
    uint64_t page_reads_per_pass;
    uint64_t passes; /* UINT64_MAX when data-dependent */
    uint64_t rows_hi; /* output rows, 128-bit upper bound */
    uint64_t rows_lo;
    double seconds;
    bool fits;
    bool resumable_mid_run; /* false when the whole run is one unit */
    uint8_t pad[6];
};

struct alg_run {
    alignas(8) uint8_t state[ALG_RUN_BYTES];
};

struct alg_desc {
    const char *name;
    uint32_t version;
    uint32_t flags;
    const struct func_column *cols;
    uint32_t n_cols;
    uint32_t self_bytes; /* the algorithm's control block, at most one slab, zeroed; a state image holds it whole */
    cn_status (*plan)(struct alg_run *run, struct alg_estimate *out);  /* options and sizes; reads no page */
    cn_status (*start)(struct alg_run *run);                           /* opens state; not called on restore */
    cn_status (*step)(struct alg_run *run, struct sch_wait_desc *wait, bool *done); /* one bounded turn */
};

/* Receives each row once, in position order. CN_PENDING: the row is taken and the sink is full. */
struct alg_sink {
    cn_status (*row)(void *ctx, struct alg_pos pos, const val_ref *row, uint32_t n_cols);
    void *ctx;
};

/* view: the input snapshot; ctx: the grant, temp space, pool, cancel flag and error. ctx's account has ALG_SLABS_MIN
 * slabs for the run; the state's arrays take theirs by growing the grant. */
struct alg_input {
    struct txn *view;
    struct run_ctx *ctx;
};

/* The roster entry by name; nullptr when none. */
const struct alg_desc *alg_find(cn_slice name);
cn_status alg_estimate(const struct alg_desc *desc, const struct alg_args *args, const struct alg_input *in,
                       struct alg_estimate *out);

/* Errors of every run call: CN_ERR_TEMP_FULL, CN_ERR_CORRUPT_TEMP, the I/O errors, CN_ERR_CANCELLED, CN_ERR_ARGUMENT
 * naming the element (weights, options), the store errors; CN_WAIT with wait armed; CN_PENDING from the sink. */
cn_status alg_run_open(struct alg_run *run, const struct alg_desc *desc, const struct alg_args *args,
                       const struct alg_input *in, const struct alg_sink *sink);
cn_status alg_run_step(struct alg_run *run, struct sch_wait_desc *wait, bool *done);
/* Every registered container to its pages or park image; no slab held after. Idempotent. */
cn_status alg_run_park(struct alg_run *run);
cn_status alg_run_unpark(struct alg_run *run);
/* Frees every container and slab; safe zeroed, failed or parked; never writes the error. */
void alg_run_close(struct alg_run *run);

/* For the algorithm's own code, inside plan, start and step. */
void *alg_self(struct alg_run *run);
cn_status alg_emit(struct alg_run *run, const val_ref *row, uint32_t n_cols); /* taken; CN_PENDING: return now */
void alg_unit_end(struct alg_run *run); /* major + 1, minor 0; a job may checkpoint after this step */
/* In memory while the grant grows, on temp pages from the first slab it cannot have. persist: saved and restored by job
 * checkpoints. */
cn_status alg_state_array(struct alg_run *run, struct pc_array *a, uint32_t elem_size, bool persist);
cn_status alg_state_pq(struct alg_run *run, struct pc_pq *q, uint32_t elem_size);
cn_status alg_state_sorter(struct alg_run *run, struct sorter *s, const struct sort_spec *spec);
void alg_state_close(struct alg_run *run, void *handle); /* any handle registered above */

uint64_t alg_node_count(const struct alg_run *run);
cn_status alg_node_id(struct alg_run *run, uint64_t rank, uint64_t *node);

struct alg_edge {
    uint64_t src;    /* ranks */
    uint64_t dst;
    uint64_t rel_id; /* UINT64_MAX from the run's adjacency, which keeps no relationship ids */
    uint64_t type;
    val_ref weight;  /* null when unweighted; from the adjacency a checked float, else as stored */
};
struct alg_edge_iter {
    alignas(8) uint8_t state[ALG_EDGE_ITER_BYTES];
};
/* The relationships of rank in dir, each from rank to its neighbour, by (type, neighbour id, rel_id), the outgoing ones
 * first; UINT64_MAX: those of every rank in turn. The simple view has each neighbour once, by rank, whatever dir. Read
 * from the run's adjacency when its plan asked for one, else from the store, whose scan takes one slab while it is open
 * and keeps a key, not pages, between turns. */
cn_status alg_edges_open(struct alg_run *run, struct alg_edge_iter *it, uint64_t rank, uint8_t dir);
cn_status alg_edges_next(struct alg_edge_iter *it, struct sch_wait_desc *wait, struct alg_edge *out); /* CN_EOF */
void alg_edges_close(struct alg_edge_iter *it);

/* Jobs. Submission is an autocommit checkpoint commit with a durable pin; CN_ERR_BUSY past 4 pins,
 * CN_ERR_SEMANTIC inside an explicit transaction. */
struct alg_job_opts {
    uint8_t mode; /* ALG_MODE_TABLE, _PROPERTY or _STREAM */
    bool resumable;
    uint8_t pad[6];
    uint64_t property; /* ALG_MODE_PROPERTY: the property key written */
};
struct alg_job_status {
    struct alg_pos acked;
    uint64_t units_done;
    uint64_t units_total; /* UINT64_MAX: unknown */
    uint64_t rows_hi;
    uint64_t rows_lo;
    uint64_t bytes_read;
    uint64_t bytes_written;
    uint64_t temp_bytes;
    uint64_t state_bytes;
    uint64_t pinned_bytes;
    uint8_t state;
    uint8_t pad[7];
};
/* From algo.submit inside its autocommit statement: the KS_JOB row and the pin go into txn, so its commit is the
 * submission commit, and a task slot is reserved for txn until job_after_commit; CN_ERR_BUSY when none is free. ctx is
 * the statement's. *job and wst are zeroed before the first call; after CN_WAIT the caller calls again with both as
 * they are. */
cn_status job_submit(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, const struct alg_desc *desc,
                     const struct alg_args *args, const struct alg_job_opts *opts, struct store_wstate *wst,
                     struct sch_wait_desc *wait, uint64_t *job);
enum : uint32_t { ALG_JOB_TABLE_SLABS = 2 }; /* the account of the job tasks' table, part of the minimum limit */
/* The job tasks' table, in env->jobs: api, at open before job_resume_all, and at close, which cancels and waits. */
cn_status job_table_open(struct alg_env *env);
void job_table_close(struct alg_env *env);
/* api, after the commit outcome of every autocommit statement and before txn_end, txn_rollback or txn_abandon, on
 * any thread: committed is true only when ckpt_commit returned CN_OK. It starts each job txn submitted, in the
 * slot job_submit reserved for it, or frees those slots. A job whose commit returned CN_COMMIT_UNKNOWN and did commit
 * waits for job_resume_all at the next open. Not committed, the pins txn asked for are forgotten. */
void job_after_commit(const struct alg_env *env, const struct txn *txn, bool committed);
/* The procedures', each in its statement's txn and ctx. status reads the row as of the last checkpoint. ack puts the
 * position under KS_JOBSTATE(job, "ack") in txn, wst as for job_submit. resume: CN_ERR_JOB_VERSION unless restart,
 * CN_ERR_ARGUMENT for a job that ended. drop ends the job, deletes its rows and drops its pin: CN_WAIT until its task
 * has done so. */
cn_status job_status(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, uint64_t job,
                     struct alg_job_status *out);
cn_status job_ack(struct txn *txn, const struct alg_env *env, uint64_t job, struct alg_pos pos,
                  struct store_wstate *wst, struct sch_wait_desc *wait);
cn_status job_resume(struct txn *txn, struct run_ctx *ctx, const struct alg_env *env, uint64_t job, bool restart);
cn_status job_cancel(const struct alg_env *env, uint64_t job);
cn_status job_drop(const struct alg_env *env, uint64_t job, struct sch_wait_desc *wait);
/* After recovery, before statements, on a worker: starts or fails each job left running, and drops the pins that no job
 * row names. */
cn_status job_resume_all(const struct alg_env *env);

/* Registers the Algorithm operator kind, and the roster and the job procedures in one database's funcs; api, before
 * the workers start. */
cn_status alg_register(struct exec_funcs *funcs);
```

## Data structures

| Structure | Size |
|---|---|
| `alg_run` | 1,024 bytes (`ALG_RUN_BYTES`) + the grant |
| Rank map block | 264 bytes per 2,048 ids: a 256-byte bitmap and the rank of the first present id |
| Adjacency, per direction | 8 bytes per node, 4 per relationship (8 above 2^32 nodes), 8 more per relationship when weighted |
| Betweenness result per node | 288 bytes: the exact accumulator |
| Per-node and per-relationship state | Declared per algorithm (bytes per element); `pc_array`s |
| Job row | Up to 1,000 bytes inline |
| Durable pin | 104 bytes in the root record (04-format.md) |
| State value | A large value per state array, any size |

## Invariants

1. For every roster algorithm, graph and argument set, the result is bit-identical at every grant and every `N`.
2. A job reads only its input snapshot, before and after any restart. Every page of the snapshot was durable before the job's pin.
3. Output positions are dense within a major, and a position always has the same row.
4. A job's stored state, unit counter and output change together, in one transaction. A `STREAM` job starts a unit only when every position of the units it computed since it started or resumed is acknowledged.
5. No roster name resolves to an approximate method.

## Memory and spill

The grant is the only RAM. State beyond it is temp pages. A job's checkpointed state is large values inside the database file; it counts against `max_file_bytes` and is reported per job.

## Failure modes

| Failure | Result |
|---|---|
| A refused page | Inline: the run starts again past the rows given. Job: it runs again from its last checkpoint |
| Temp or disk full | Inline: statement fails. Job: pauses at its last checkpoint |
| Crash | Job resumes from the state and counters of its last committed checkpoint on its pinned snapshot; inline runs are gone |
| Stored state fails its page checks | `CN_ERR_CORRUPT_PAGE`; the job can be restarted from the beginning on its still-pinned snapshot |
| Negative cycle, invalid weight, non-bipartite input to `matching_bipartite` | Error naming the element |
| Path count beyond 64 bits | Binary limb counts in the source's paged limb array for the rest of that source; same result |

## Tests

- `x_alg_oracle` (`tests/unit/api_oracle/algo.c`): wcc, scc, triangle_count, kcore, betweenness, harmonic and apsp, the last three also weighted, against brute force on 60 random graphs of 11 nodes with self-loops, parallel relationships and ties. `CN_ORACLE_SEED` and `CN_ORACLE_ROUNDS` make longer runs.
- `u_alg_index_past_2_32`: `wcc` and `max_flow` on a sparse synthetic graph whose node ids and relationship ordinals exceed 2^32.
- `u_alg_sigma_overflow`: a layered graph with more than 2^64 shortest paths.
- `u_alg_betweenness_hops`: unweighted betweenness keeps 8 bytes of distance per node and equals the weighted run with all weights 1.
- `u_alg_names_lint`, `u_alg_estimate_present` (every roster entry returns an estimate), `u_alg_cancel` (every entry cancels within one turn).
- `m_algorithm_jobs`: model M8 (24-testing.md).
- `u_alg_state_budget`: without free memory, a run of 10,000 sources never holds more than its 6 slabs.
- `u_alg_rank_bitmap`: ids at 0, 2^32 and 2^62, and holes. Each lookup touches one element.
- `u_alg_sigma_bigint`: σ of 3^2,000 paths (about 2^3,170) on a diamond chain with a doubled side. Every ratio equals the correctly rounded third or two thirds. The optimized sanitizer build runs this size, and the -O0 build runs 3^400.
- `u_alg_hub_count`: a hub of 10^6 neighbours within the 6-slab grant in label propagation, Louvain, Leiden and colouring. The optimized sanitizer build runs this size, and the -O0 build runs 10^5. It runs as its own test executable, `unit_alg_hub`, so it has the whole test timeout.
- `u_alg_reference`: `bfs`, `sssp` (zero and negative weights included), `closeness`, `harmonic`, `wcc`, `scc`, `has_cycle`, `topological_sort` and `pagerank` (weighted, dangling nodes, 0, 1 and 20 rounds) on random graphs, in the three directions, against direct computations of their definitions, in memory, without memory and parked at every turn. The graphs have sparse ids, self-loops, parallel relationships, and nodes and types outside the view.
- `u_alg_empty_view`: a view without nodes gives no row, and no cycle.
- `u_alg_walk_paths_equal`: walks that read the store take the steps of longer ones that read the adjacency.
- `u_alg_resume_equal`: every entry of the roster on 200 nodes and 800 random relationships (and `matching_bipartite` on a bipartite graph with that many nodes) saved at every unit boundary, restored into a new run, in memory and without memory, gives the status and rows of the run without stops.
- `u_alg_emit_pending`: a full sink at every row of a unit gives the same rows and positions.
- `u_alg_single_instance`: at `N = 16` the algorithm runs once and its rows equal those at `N = 1`, through exec over the real store (`unit_alg_store`).
- `u_alg_op_refused`: a run ended by `CN_ERR_NO_FRAME` at each of its steps and rows in turn: the operator starts another, and each row comes out once.
- `u_alg_simple_view`: parallel relationships, both directions and self-loops give one neighbour.
- `u_alg_rng_fixed`: fixed words for a fixed (seed, level, node).
- `u_alg_roster_small`: every roster entry on small graphs (directed, weighted, disconnected, cyclic, with self-loops, parallel relationships and ties) against hand-computed rows.
- `u_job_row_codec`: a `KS_JOB` row with every field set, and with lists past an inline value, decodes to the same fields. Every shorter prefix and a wrong version are `CN_ERR_CORRUPT_PAGE`.
- `u_alg_park_equal`: on 2,000 nodes, the rows of a run in memory are those of the run parked at every turn, and of runs with no slab and with 3 slabs of free memory, which never hold more than their 6 slabs and those.
- `u_job_table_run` (`unit_alg_job`): on the real checkpoint layer, a `TABLE` job of `wcc` started by `job_after_commit` ends `DONE` with one `KS_JOBOUT` row per node and without its pin, and `job_drop` removes the rows. Resuming a job saved with another algorithm version fails with `CN_ERR_JOB_VERSION`. A job that is not resumable, committed but never started, ends `FAILED` without its pin after `job_resume_all`. An `sssp` job without a source, refused by its run before the first checkpoint, ends `FAILED` without its pin.
- `u_job_refused` (`unit_alg_job`): a `wcc` job with `CN_ERR_NO_FRAME` from one call at a time (its transactions, view, run, steps, saves and deletes) ends `DONE` with the rows and the row count of an undisturbed job, and without its pin.
- `u_job_end_recorded` (`unit_alg_job`): a job none of whose transactions can begin stays `RUNNING` with its pin, is `PAUSED_DISK_FULL` once one can, and ends `DONE` after a resume; a committed submission runs when the scheduler has no task left for it; the next open drops a pin that no job row names.
- `u_api_engine_algo_refusals`: an unknown label, relationship type, weight property, direction, algorithm, `algo.submit` argument, output, or job of `algo.status`, `algo.cancel` and `algo.ack` fails with `CN_ERR_ARGUMENT` naming it; `leiden`, `louvain` and `random_walk` each refuse a weight under their own name; `algo.submit` of `pagerank` with an option it does not take, and of `sssp` without a source, fails at submission.
- `u_api_engine_algo_columns`: the columns `node`, `position` and `fits` of the procedures are named in openCypher without quotes, and `algo.estimate` says that a small graph fits.
- `u_api_engine_algo_submit_rolled_back`: six submissions whose statement then fails leave no pin, before and after a reopen, and the next submission ends `DONE`.
- `u_job_procedures` (`unit_alg_job`): the procedures are called as `ProcedureCall` calls them. `algo.submit` refuses a call outside autocommit with `CN_ERR_SEMANTIC` and an unknown name with `CN_ERR_ARGUMENT`. The commit of a submitted `wcc` job starts it, `algo.status` reads it `DONE` with its rows, an `algo.ack` position comes back through `algo.status`, and an ended job does not resume. After `algo.drop` its status is `CN_ERR_ARGUMENT`. `algo.estimate` yields one row.

## Lessons applied

14 (no state sized by the graph in RAM), 19 (results independent of RAM and threads), 34 (resumable state exact).

## Open experiments

| Experiment | Decision rule | Default |
|---|---|---|
| X18 out-of-core kernels (destination stripes, sorted message passes) per algorithm | Add a kernel for an algorithm only if its results are bit-identical to the paged implementation on the oracle suite and it is at least 2x faster at 32 MiB on a graph 10 times the limit | Paged implementation only |
| X18 exact reductions for `betweenness` (degree-1 folding, identical nodes, biconnected blocks) | Add a reduction only with a proof for the graph class and a measured gain of at least 2x including its setup | None |
| X18 durable pin against copying the input into job state | Switch to a copy only if retained pages exceed 2x the copy's size in the update-heavy test | Durable pin |
