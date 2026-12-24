/* Graph algorithms on small random graphs, with self-loops, parallel relationships, ties and parts out of reach,
 * against their definitions worked out by brute force. */
#include "oracle.h"

#include <math.h>

enum : uint32_t { N = 11, RELS_MAX = 40, ROWS_MAX = N * N };

static struct {
    uint32_t from[RELS_MAX], to[RELS_MAX], weight[RELS_MAX], n;
    double dist[N][N];  /* INFINITY out of reach */
    double paths[N][N]; /* shortest paths, each parallel relationship its own */
    bool linked[N][N];  /* undirected, no self-loop */
} graph;

struct answer {
    double cells[ROWS_MAX][3];
    uint32_t n;
};
static struct answer answer;

static bool ask(cn_conn conn, const char *text)
{
    cn_error error = {0};
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    uint32_t columns = 0;
    answer.n = 0;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status == CN_OK) {
        status = cn_execute(stmt, &result, &error);
        if (status == CN_OK) {
            status = cn_result_column_count(result, &columns);
            while (status == CN_OK && (status = cn_result_next(result, &batch, &error)) == CN_OK) {
                uint32_t rows = 0;
                status = cn_batch_rows(batch, &rows);
                for (uint32_t row = 0; status == CN_OK && row < rows && answer.n < ROWS_MAX; row++, answer.n++)
                    for (uint32_t col = 0; status == CN_OK && col < columns; col++) {
                        cn_value value;
                        status = cn_batch_value(batch, col, row, &value);
                        answer.cells[answer.n][col] = value.type == CN_TYPE_INT64 ? (double)value.u.i64 : value.u.f64;
                    }
                cn_batch_release(batch);
            }
            if (status == CN_EOF) status = CN_OK;
            cn_result_close(result);
        }
        cn_stmt_close(stmt);
    }
    if (status != CN_OK) printf("  status %u, %s: %s\n", status, cn_error_message(&error), text);
    return status == CN_OK;
}

static bool graph_make(cn_conn conn, struct rng *rng)
{
    char text[256];
    memset(&graph, 0, sizeof graph);
    graph.n = rng_below(rng, RELS_MAX + 1);
    snprintf(text, sizeof text, "UNWIND range(0, %u) AS i CREATE (:V {i: i})", N - 1);
    if (exec_text(conn, "MATCH (n) DETACH DELETE n") != CN_OK || exec_text(conn, text) != CN_OK) return false;
    for (uint32_t i = 0; i < graph.n; i++) {
        const uint32_t from = rng_below(rng, N), to = rng_below(rng, N), weight = 1 + rng_below(rng, 4);
        graph.from[i] = from;
        graph.to[i] = to;
        graph.weight[i] = weight;
        if (from != to) graph.linked[from][to] = graph.linked[to][from] = true;
        snprintf(text, sizeof text, "MATCH (a:V {i: %u}), (b:V {i: %u}) CREATE (a)-[:E {w: %u}]->(b)", from, to,
                 weight);
        if (exec_text(conn, text) != CN_OK) return false;
    }
    return true;
}

static double weight_of(uint32_t rel, bool weighted)
{
    return weighted ? graph.weight[rel] : 1.0;
}

static void distances(bool weighted)
{
    for (uint32_t s = 0; s < N; s++)
        for (uint32_t t = 0; t < N; t++) graph.dist[s][t] = s == t ? 0 : INFINITY;
    for (uint32_t round = 0; round < N; round++)
        for (uint32_t s = 0; s < N; s++)
            for (uint32_t r = 0; r < graph.n; r++)
                graph.dist[s][graph.to[r]] =
                    fmin(graph.dist[s][graph.to[r]], graph.dist[s][graph.from[r]] + weight_of(r, weighted));
    memset(graph.paths, 0, sizeof graph.paths);
    // No shortest path is longer than 4 * N, so the counts of a distance need only those of smaller ones.
    for (uint32_t s = 0; s < N; s++) {
        graph.paths[s][s] = 1;
        for (uint32_t at = 1; at <= 4 * N; at++)
            for (uint32_t r = 0; r < graph.n; r++) {
                const uint32_t to = graph.to[r];
                if (graph.dist[s][to] == at && graph.dist[s][graph.from[r]] + weight_of(r, weighted) == at)
                    graph.paths[s][to] += graph.paths[s][graph.from[r]];
            }
    }
}

static double betweenness(uint32_t v)
{
    double sum = 0;
    for (uint32_t s = 0; s < N; s++)
        for (uint32_t t = 0; t < N; t++)
            if (s != v && t != v && s != t && graph.dist[s][t] < INFINITY &&
                graph.dist[s][v] + graph.dist[v][t] == graph.dist[s][t])
                sum += graph.paths[s][v] * graph.paths[v][t] / graph.paths[s][t];
    return sum;
}

static double harmonic(uint32_t v)
{
    double sum = 0;
    for (uint32_t t = 0; t < N; t++)
        if (t != v) sum += 1 / graph.dist[v][t];
    return sum;
}

static double triangles(uint32_t v)
{
    uint32_t n = 0;
    for (uint32_t a = 0; a < N; a++)
        for (uint32_t b = 0; b < a; b++) n += graph.linked[v][a] && graph.linked[v][b] && graph.linked[a][b];
    return n;
}

/* The largest k for which v survives taking away the nodes with fewer than k neighbours left. */
static double coreness(uint32_t v)
{
    for (uint32_t k = 1;; k++) {
        bool in[N];
        memset(in, true, sizeof in);
        for (uint32_t round = 0; round < N; round++)
            for (uint32_t a = 0; a < N; a++) {
                uint32_t degree = 0;
                for (uint32_t b = 0; b < N; b++) degree += in[b] && graph.linked[a][b];
                in[a] = in[a] && degree >= k;
            }
        if (!in[v]) return k - 1;
    }
}

/* One row per node, its value within the rounding of a few sums. */
static bool nodes_are(const char *name, double (*want)(uint32_t))
{
    bool seen[N] = {false};
    for (uint32_t i = 0; i < answer.n; i++) {
        const uint32_t v = (uint32_t)answer.cells[i][0];
        const double value = answer.cells[i][1], right = want(v);
        if (!seen[v] && fabs(value - right) <= 1e-9 * (1 + right)) {
            seen[v] = true;
            continue;
        }
        printf("  %s of %u: %.17g, not %.17g\n", name, v, value, right);
        return false;
    }
    return answer.n == N;
}

/* Two nodes share a component exactly when they reach each other: both ways, or by the undirected links. */
static bool components_are(bool strong)
{
    bool reach[N][N];
    for (uint32_t a = 0; a < N; a++)
        for (uint32_t b = 0; b < N; b++)
            reach[a][b] = strong ? graph.dist[a][b] < INFINITY : a == b || graph.linked[a][b];
    for (uint32_t via = 0; via < N; via++)
        for (uint32_t a = 0; a < N; a++)
            for (uint32_t b = 0; b < N; b++) reach[a][b] = reach[a][b] || (reach[a][via] && reach[via][b]);
    if (answer.n != N) return false;
    for (uint32_t i = 0; i < N; i++)
        for (uint32_t k = 0; k < N; k++) {
            const uint32_t a = (uint32_t)answer.cells[i][0], b = (uint32_t)answer.cells[k][0];
            if ((answer.cells[i][1] == answer.cells[k][1]) != (reach[a][b] && reach[b][a])) return false;
        }
    return true;
}

static bool distances_are(void)
{
    uint32_t reached = 0;
    for (uint32_t s = 0; s < N; s++)
        for (uint32_t t = 0; t < N; t++) reached += s != t && graph.dist[s][t] < INFINITY;
    for (uint32_t i = 0; i < answer.n; i++) {
        const uint32_t s = (uint32_t)answer.cells[i][0], t = (uint32_t)answer.cells[i][1];
        if (answer.cells[i][2] != graph.dist[s][t]) return false;
    }
    return answer.n == reached;
}

#define CALL(name, args, value) "CALL algo." name "(" args ") YIELD node, " value " RETURN node.i, " value
#define PAIRS(args)                                                                                                    \
    "CALL algo.apsp(" args ") YIELD source, target, distance WHERE source <> target "                                  \
    "RETURN source.i, target.i, distance"

static bool answers_right(cn_conn conn)
{
    distances(false);
    bool good = ask(conn, CALL("wcc", "", "component")) && components_are(false);
    good = good && ask(conn, CALL("scc", "", "component")) && components_are(true);
    good = good && ask(conn, CALL("triangle_count", "", "triangles")) && nodes_are("triangles", triangles);
    good = good && ask(conn, CALL("kcore", "", "coreness")) && nodes_are("coreness", coreness);
    good = good && ask(conn, CALL("betweenness", "", "score")) && nodes_are("betweenness", betweenness);
    good = good && ask(conn, CALL("harmonic", "", "score")) && nodes_are("harmonic", harmonic);
    good = good && ask(conn, PAIRS("")) && distances_are();
    distances(true);
    good = good && ask(conn, CALL("betweenness", "null, null, null, null, 'w'", "score")) &&
           nodes_are("weighted betweenness", betweenness);
    good = good && ask(conn, CALL("harmonic", "null, null, null, null, 'w'", "score")) &&
           nodes_are("weighted harmonic", harmonic);
    return good && ask(conn, PAIRS("null, null, null, null, 'w'")) && distances_are();
}

CN_TEST(x_alg_oracle)
{
    const uint64_t seed = oracle_env("CN_ORACLE_SEED", 1), rounds = oracle_env("CN_ORACLE_ROUNDS", 60);
    cn_db db;
    cn_conn conn;
    CN_CHECK(db_open_at(":memory:", &db) == CN_OK && cn_connect(db, &conn, nullptr) == CN_OK);
    for (uint64_t i = 0; i < rounds; i++) {
        struct rng rng = {seed + i};
        CN_CHECK(graph_make(conn, &rng));
        const bool good = answers_right(conn);
        for (uint32_t r = 0; !good && r < graph.n; r++)
            printf("  %u -> %u, weight %u\n", graph.from[r], graph.to[r], graph.weight[r]);
        if (!good) printf("  seed %llu\n", (unsigned long long)(seed + i));
        CN_CHECK(good);
    }
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(db) == CN_OK);
}
