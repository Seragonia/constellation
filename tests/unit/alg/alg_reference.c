/* Results on random graphs against direct computations of their definitions, with the state and the adjacency in memory
 * and without memory for them. */
#include "alg_test.h"

enum : uint32_t { REF_NODES = 40, REF_RELS = 150, REF_ARCS = 2 * REF_RELS, REF_ROWS = 4096 };

struct ref_arc {
    uint32_t from, to;
    double weight;
};

/* The view: nodes of label 1 in id order, and the relationships of type 1 between them, as arcs in one direction. */
static struct {
    uint64_t ids[REF_NODES];
    struct ref_arc rels[REF_RELS], arcs[REF_ARCS];
    uint32_t n, n_rels, n_arcs;
} ref;

enum ref_weights : uint8_t { REF_NONE, REF_ZERO_UP, REF_POSITIVE, REF_NEGATIVE };

/* Sparse ids, self-loops, parallel relationships, nodes and relationships outside the view, and dead ends. A negative
 * weight is a difference of potentials plus a positive cost, so no cycle is negative. */
static void ref_graph(uint64_t seed, enum ref_weights weights, uint32_t n_rels)
{
    uint64_t rng = seed;
    uint32_t index[REF_NODES];
    double potential[REF_NODES];
    dg_reset();
    ref.n = ref.n_rels = 0;
    for (uint32_t i = 0; i < REF_NODES; i++) {
        const uint64_t id = 7 + 3ull * i * i * i;
        const bool in_view = tmp_test_next(&rng) % 8 != 0;
        dg_node(id, in_view ? 3 : 1);
        index[i] = in_view ? ref.n : UINT32_MAX;
        potential[i] = (double)(tmp_test_next(&rng) % 20);
        if (in_view) ref.ids[ref.n++] = id;
    }
    for (uint32_t i = 0; i < n_rels; i++) {
        const uint32_t src = tmp_test_next(&rng) % REF_NODES, dst = tmp_test_next(&rng) % REF_NODES;
        const uint64_t type = tmp_test_next(&rng) % 5 == 0 ? 2 : 1;
        double weight = (double)(tmp_test_next(&rng) % 6);
        if (weights == REF_POSITIVE) weight += 1;
        if (weights == REF_NEGATIVE) weight += potential[dst] - potential[src];
        const uint64_t src_id = 7 + 3ull * src * src * src, dst_id = 7 + 3ull * dst * dst * dst;
        if (weights == REF_NONE)
            dg_rel(src_id, type, dst_id, i);
        else
            dg_rel_w(src_id, type, dst_id, i, weight);
        if (type == 1 && index[src] != UINT32_MAX && index[dst] != UINT32_MAX)
            ref.rels[ref.n_rels++] = (struct ref_arc){index[src], index[dst], weights == REF_NONE ? 1.0 : weight};
    }
    dg_finish();
}

static struct alg_args ref_args(struct alg_test *test, enum ref_weights weights, uint8_t dir)
{
    static const uint64_t one[1] = {1};
    struct alg_args args = alg_test_args();
    args.labels = alg_test_list(test->list_buf[0], 1024, one, 1);
    args.types = alg_test_list(test->list_buf[1], 1024, one, 1);
    args.weight_prop = weights == REF_NONE ? 0 : ALG_TEST_WEIGHT;
    args.dir = dir;
    ref.n_arcs = 0;
    for (uint32_t i = 0; i < ref.n_rels; i++) {
        const struct ref_arc rel = ref.rels[i];
        if (dir & ALG_DIR_OUT) ref.arcs[ref.n_arcs++] = rel;
        if (dir & ALG_DIR_IN) ref.arcs[ref.n_arcs++] = (struct ref_arc){rel.to, rel.from, rel.weight};
    }
    return args;
}

/* Runs name in memory, then with no memory to grow by, then parked at every turn: the same rows. */
static bool ref_run(struct alg_test *test, const char *name, const struct alg_args *args)
{
    static struct alg_test_row plain[REF_ROWS];
    if (alg_test_run(test, name, args) != CN_OK || test->n_rows > REF_ROWS) return false;
    const uint64_t n = test->n_rows;
    memcpy(plain, test->rows, n * sizeof plain[0]);
    bool same = alg_test_hold(test, 0) && alg_test_run(test, name, args) == CN_OK && test->n_rows == n &&
                alg_test_rows_equal(plain, test->rows, n);
    alg_test_release(test);
    test->park_each_turn = true;
    same = same && alg_test_run(test, name, args) == CN_OK && test->n_rows == n &&
           alg_test_rows_equal(plain, test->rows, n);
    test->park_each_turn = false;
    return same;
}

/* Column 1 of every node's row is want, within slack; an infinite want means no row. */
static bool ref_values(const struct alg_test *test, const char *name, const double *want, double slack)
{
    uint64_t rows = 0;
    for (uint32_t i = 0; i < ref.n; i++) {
        const struct alg_test_row *row = alg_test_find(test, (int64_t)ref.ids[i]);
        const bool reached = isfinite(want[i]);
        rows += reached;
        const double got = row == nullptr ? INFINITY : row->tag[1] == FMT_TAG_FLOAT ? row->f[1] : (double)row->i[1];
        if (reached ? fabs(got - want[i]) <= slack : row == nullptr) continue;
        printf("  %s: node %llu: %.17g, not %.17g\n", name, (unsigned long long)ref.ids[i], got, want[i]);
        return false;
    }
    return test->n_rows == rows;
}

/* Distances by relaxing every arc until nothing changes; hops: every arc costs 1. */
static void ref_distances(uint32_t source, bool hops, double *dist)
{
    for (uint32_t i = 0; i < ref.n; i++) dist[i] = i == source ? 0.0 : INFINITY;
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t i = 0; i < ref.n_arcs; i++) {
            const struct ref_arc *arc = &ref.arcs[i];
            const double next = dist[arc->from] + (hops ? 1.0 : arc->weight);
            if (!(next < dist[arc->to])) continue;
            dist[arc->to] = next;
            changed = true;
        }
    }
}

static bool ref_bfs(struct alg_test *test, struct alg_args args)
{
    const uint64_t sources[2] = {ref.ids[3], ref.ids[ref.n / 2]};
    double first[REF_NODES], second[REF_NODES];
    args.sources = alg_test_list(test->list_buf[2], 1024, sources, 2);
    ref_distances(3, true, first);
    ref_distances(ref.n / 2, true, second);
    for (uint32_t i = 0; i < ref.n; i++) first[i] = fmin(first[i], second[i]);
    return ref_run(test, "bfs", &args) && ref_values(test, "bfs", first, 0.0);
}

static bool ref_sssp(struct alg_test *test, struct alg_args args)
{
    double dist[REF_NODES];
    args.sources = alg_test_list(test->list_buf[2], 1024, &ref.ids[3], 1);
    ref_distances(3, false, dist);
    if (!ref_run(test, "sssp", &args) || !ref_values(test, "sssp", dist, 0.0)) return false;
    // A predecessor is the start of an arc that gives the distance.
    for (uint32_t i = 0; i < ref.n; i++) {
        if (i == 3 || !isfinite(dist[i])) continue;
        const int64_t pred = alg_test_find(test, (int64_t)ref.ids[i])->i[2];
        bool found = false;
        for (uint32_t arc = 0; arc < ref.n_arcs; arc++)
            found |= ref.arcs[arc].to == i && (int64_t)ref.ids[ref.arcs[arc].from] == pred &&
                     dist[ref.arcs[arc].from] + ref.arcs[arc].weight == dist[i];
        if (!found) return false;
    }
    return true;
}

static bool ref_centrality(struct alg_test *test, const struct alg_args *args)
{
    double close[REF_NODES], harmonic[REF_NODES], dist[REF_NODES];
    for (uint32_t i = 0; i < ref.n; i++) {
        double sum = 0, inverse = 0, reached = 0;
        ref_distances(i, false, dist);
        for (uint32_t j = 0; j < ref.n; j++) {
            if (j == i || !isfinite(dist[j])) continue;
            reached += 1;
            sum += dist[j];
            inverse += 1.0 / dist[j];
        }
        close[i] = reached == 0 ? 0.0 : reached / (ref.n - 1) * (reached / sum);
        harmonic[i] = inverse;
    }
    return ref_run(test, "closeness", args) && ref_values(test, "closeness", close, 1e-12) &&
           ref_run(test, "harmonic", args) && ref_values(test, "harmonic", harmonic, 1e-12);
}

static bool ref_components(struct alg_test *test, const struct alg_args *args)
{
    static bool reach[REF_NODES][REF_NODES];
    double weak[REF_NODES], strong[REF_NODES];
    memset(reach, 0, sizeof reach);
    for (uint32_t i = 0; i < ref.n_arcs; i++) reach[ref.arcs[i].from][ref.arcs[i].to] = true;
    for (uint32_t mid = 0; mid < ref.n; mid++)
        for (uint32_t i = 0; i < ref.n; i++)
            for (uint32_t j = 0; j < ref.n; j++) reach[i][j] |= reach[i][mid] && reach[mid][j];
    bool cycle = false;
    for (uint32_t i = 0; i < ref.n; i++) {
        uint32_t least = i;
        cycle |= reach[i][i];
        for (uint32_t j = 0; j < i && least == i; j++)
            if (reach[i][j] && reach[j][i]) least = j;
        strong[i] = (double)ref.ids[least];
        weak[i] = (double)ref.ids[i];
    }
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t i = 0; i < ref.n_rels; i++) {
            double *from = &weak[ref.rels[i].from], *to = &weak[ref.rels[i].to];
            changed |= *from != *to;
            *from = *to = fmin(*from, *to);
        }
    }
    if (!ref_run(test, "wcc", args) || !ref_values(test, "wcc", weak, 0.0)) return false;
    if (!ref_run(test, "scc", args) || !ref_values(test, "scc", strong, 0.0)) return false;
    if (!ref_run(test, "has_cycle", args) || test->rows[0].tag[0] != (cycle ? FMT_TAG_TRUE : FMT_TAG_FALSE))
        return false;
    if (cycle) return alg_test_run(test, "topological_sort", args) == CN_ERR_ARGUMENT;
    if (!ref_run(test, "topological_sort", args) || test->n_rows != ref.n) return false;
    for (uint32_t i = 0; i < ref.n_arcs; i++)
        if (alg_test_find(test, (int64_t)ref.ids[ref.arcs[i].from])->i[1] >=
            alg_test_find(test, (int64_t)ref.ids[ref.arcs[i].to])->i[1])
            return false;
    return true;
}

static bool ref_pagerank(struct alg_test *test, struct alg_args args, uint32_t rounds)
{
    const char *const keys[2] = {"max_iterations", "tolerance"};
    const val_ref values[2] = {alg_test_int(rounds), alg_test_float(0.0)};
    args.options = alg_test_map(test->list_buf[3], 1024, keys, values, 2);
    const double n = ref.n;
    double score[REF_NODES], out[REF_NODES] = {0};
    for (uint32_t i = 0; i < ref.n; i++) score[i] = 1.0 / n;
    for (uint32_t i = 0; i < ref.n_arcs; i++) out[ref.arcs[i].from] += ref.arcs[i].weight;
    for (uint32_t round = 0; round < rounds; round++) {
        double next[REF_NODES] = {0}, dangling = 0;
        for (uint32_t i = 0; i < ref.n; i++) dangling += out[i] == 0 ? score[i] : 0;
        for (uint32_t i = 0; i < ref.n_arcs; i++) {
            const struct ref_arc *arc = &ref.arcs[i];
            if (out[arc->from] > 0) next[arc->to] += score[arc->from] * arc->weight / out[arc->from];
        }
        for (uint32_t i = 0; i < ref.n; i++) score[i] = 0.15 / n + 0.85 * (next[i] + dangling / n);
    }
    return ref_run(test, "pagerank", &args) && ref_values(test, "pagerank", score, 1e-12);
}

static void reference_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    for (uint64_t seed = 1; seed <= 6; seed++) {
        // From a graph of few relationships, most of whose nodes end a path, to one that is nearly one component.
        const uint32_t n_rels = (uint32_t)(REF_RELS * seed / 6);
        for (uint8_t dir = ALG_DIR_OUT; dir <= ALG_DIR_BOTH; dir++) {
            ref_graph(seed, REF_NONE, n_rels);
            struct alg_args args = ref_args(test, REF_NONE, dir);
            CN_CHECK(ref_bfs(test, args) && ref_sssp(test, args));
            CN_CHECK(ref_centrality(test, &args) && ref_components(test, &args));
            CN_CHECK(ref_pagerank(test, args, 0) && ref_pagerank(test, args, 1) && ref_pagerank(test, args, 20));

            ref_graph(seed, REF_ZERO_UP, n_rels);
            args = ref_args(test, REF_ZERO_UP, dir);
            CN_CHECK(ref_sssp(test, args) && ref_pagerank(test, args, 20));

            ref_graph(seed, REF_POSITIVE, n_rels);
            args = ref_args(test, REF_POSITIVE, dir);
            CN_CHECK(ref_centrality(test, &args));

            if (dir == ALG_DIR_BOTH) continue; // a negative relationship both ways is a negative cycle
            ref_graph(seed, REF_NEGATIVE, n_rels);
            args = ref_args(test, REF_NEGATIVE, dir);
            CN_CHECK(ref_sssp(test, args));
        }
    }
    CN_CHECK(dg_open_iters() == 0);
}

CN_TEST(u_alg_reference)
{
    CN_CHECK(alg_test_body(reference_body));
}

/* A view without nodes: no rows, and no cycle. */
static void empty_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    static const char *const names[] = {"wcc", "scc", "pagerank", "topological_sort", "bfs", "kcore", "closeness"};
    ref_graph(1, REF_NONE, REF_RELS);
    static const uint64_t absent[1] = {5};
    struct alg_args args = alg_test_args();
    args.labels = alg_test_list(test->list_buf[0], 1024, absent, 1);
    for (uint8_t dir = ALG_DIR_OUT; dir <= ALG_DIR_BOTH; dir++) {
        args.dir = dir;
        for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++)
            CN_CHECK(ref_run(test, names[i], &args) && test->n_rows == 0);
        CN_CHECK(ref_run(test, "has_cycle", &args) && test->n_rows == 1 && test->rows[0].tag[0] == FMT_TAG_FALSE);
    }
}

CN_TEST(u_alg_empty_view)
{
    CN_CHECK(alg_test_body(empty_body));
}

/* Walks short enough to read the store take the steps that long ones take in the adjacency. */
static void walk_body(void *arg, uint32_t, int *failed)
{
    struct alg_test *test = arg;
    static struct alg_test_row brief[64];
    enum : uint32_t { NODES = 100, RELS = 5000, BRIEF = 5 };
    dg_reset();
    uint64_t rng = 11;
    for (uint64_t id = 1; id <= NODES; id++) dg_node(id * 5, 1);
    for (uint64_t rel = 0; rel < RELS; rel++)
        dg_rel(5 * (1 + tmp_test_next(&rng) % NODES), 1 + rel % 3, 5 * (1 + tmp_test_next(&rng) % NODES), rel);
    dg_finish();
    const uint64_t sources[2] = {15, 250};
    const char *const keys[1] = {"walk_length"};
    const val_ref lengths[2] = {alg_test_int(BRIEF), alg_test_int(200)};
    struct alg_args args = alg_test_args();
    args.sources = alg_test_list(test->list_buf[0], 1024, sources, 2);
    args.seed = 9;
    for (uint8_t dir = ALG_DIR_OUT; dir <= ALG_DIR_BOTH; dir++) {
        args.dir = dir;
        args.options = alg_test_map(test->list_buf[1], 1024, keys, &lengths[0], 1);
        CN_CHECK(ref_run(test, "random_walk", &args) && test->n_rows == 2 * (BRIEF + 1));
        memcpy(brief, test->rows, test->n_rows * sizeof brief[0]);
        args.options = alg_test_map(test->list_buf[1], 1024, keys, &lengths[1], 1);
        CN_CHECK(ref_run(test, "random_walk", &args) && test->n_rows == 2 * 201);
        CN_CHECK(alg_test_rows_equal(brief, test->rows, BRIEF + 1));
        CN_CHECK(alg_test_rows_equal(brief + BRIEF + 1, test->rows + 201, BRIEF + 1));
    }
}

CN_TEST(u_alg_walk_paths_equal)
{
    CN_CHECK(alg_test_body(walk_body));
}
