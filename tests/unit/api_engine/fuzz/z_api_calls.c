/* libFuzzer: a sequence of API calls picked by the bytes of the input, over a few connections, statements, results,
 * batches and readers of an in-memory database. It includes calls on handles already closed and out-of-range arguments.
 * Every call returns a public status, and once the target closes what it holds, no handle stays open. */
#include "fuzz_api.h"

// NOLINTNEXTLINE(readability-identifier-naming,misc-use-internal-linkage): libFuzzer names its entry point
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

enum : uint32_t { SLOTS = 4 };

static const struct {
    uint32_t lang;
    const char *text;
} statements[] = {
    {CN_LANG_OPENCYPHER, "RETURN 1 AS one"},
    {CN_LANG_OPENCYPHER, "UNWIND range(1, 5000) AS i RETURN i, toString(i) AS s"},
    {CN_LANG_OPENCYPHER, "CREATE (:N {v: 1})-[:R {w: 'x'}]->(:N {v: 2})"},
    {CN_LANG_OPENCYPHER, "MATCH (n:N)-[r]->(m) RETURN n, r, m, [n.v, {k: r.w}] AS l"},
    {CN_LANG_OPENCYPHER, "MATCH (n) DETACH DELETE n"},
    {CN_LANG_OPENCYPHER, "UNWIND range(1, 10) AS i RETURN 1 / (i - 5)"},
    {CN_LANG_OPENCYPHER, "RETURN $p AS p"},
    {CN_LANG_OPENCYPHER, "RETURN reduce(s = '', x IN range(1, 200) | s + 'abcdefgh') AS big"},
    {CN_LANG_SPARQL, "SELECT ?s ?p ?o WHERE { ?s ?p ?o }"},
    {CN_LANG_SPARQL, "INSERT DATA { <http://x/a> <http://x/p> \"v\" }"},
};

struct state {
    cn_conn conns[SLOTS];
    cn_stmt stmts[SLOTS];
    cn_result results[SLOTS];
    cn_batch batches[SLOTS];
    bool conn_open[SLOTS], stmt_open[SLOTS], result_open[SLOTS], batch_open[SLOTS];
    uint32_t conn_of_stmt[SLOTS], stmt_of_result[SLOTS], result_of_batch[SLOTS];
};

static void check(cn_status status)
{
    FUZZ_CHECK(fuzz_public(status));
}

static void close_batch(struct state *s, uint32_t i)
{
    if (s->batch_open[i]) check(cn_batch_release(s->batches[i]));
    s->batch_open[i] = false;
}

static void close_result(struct state *s, uint32_t i)
{
    for (uint32_t b = 0; b < SLOTS; b++)
        if (s->batch_open[b] && s->result_of_batch[b] == i) close_batch(s, b);
    if (s->result_open[i]) FUZZ_CHECK(cn_result_close(s->results[i]) == CN_OK);
    s->result_open[i] = false;
}

static void close_stmt(struct state *s, uint32_t i)
{
    for (uint32_t r = 0; r < SLOTS; r++)
        if (s->result_open[r] && s->stmt_of_result[r] == i) close_result(s, r);
    if (s->stmt_open[i]) FUZZ_CHECK(cn_stmt_close(s->stmts[i]) == CN_OK);
    s->stmt_open[i] = false;
}

static void close_conn(struct state *s, uint32_t i)
{
    for (uint32_t t = 0; t < SLOTS; t++)
        if (s->stmt_open[t] && s->conn_of_stmt[t] == i) close_stmt(s, t);
    if (s->conn_open[i]) {
        check(cn_rollback(s->conns[i]));
        FUZZ_CHECK(cn_disconnect(s->conns[i]) == CN_OK);
    }
    s->conn_open[i] = false;
}

/* Reads one cell of the batch to its end through a value reader, then closes the reader. */
static void read_cell(cn_batch batch, uint32_t col, uint32_t row)
{
    cn_value_reader reader;
    cn_error err;
    cn_status status = cn_value_reader_open(batch, col, row, &reader, &err);
    fuzz_error_check(status, &err);
    if (status != CN_OK) return;
    cn_value_event event = 0;
    cn_value scalar;
    do {
        status = cn_value_reader_next(reader, &event, &scalar, &err);
        fuzz_error_check(status, &err);
    } while (status == CN_OK && event != CN_VE_END);
    check(cn_value_reader_close(reader));
}

static void step(struct state *s, cn_db database, uint8_t op, uint8_t arg)
{
    const uint32_t i = arg % SLOTS, k = (uint32_t)(arg / SLOTS) % (sizeof statements / sizeof statements[0]);
    cn_error err;
    cn_status status;
    switch (op % 14) {
    case 0:
        if (s->conn_open[i]) break;
        FUZZ_CHECK(cn_connect(database, &s->conns[i], nullptr) == CN_OK);
        s->conn_open[i] = true;
        break;
    case 1: {
        const uint32_t c = (uint32_t)(arg >> 4) % SLOTS;
        if (s->stmt_open[i]) close_stmt(s, i);
        status = cn_prepare(s->conns[c], statements[k].lang, statements[k].text, strlen(statements[k].text), 0,
                            &s->stmts[i], &err);
        fuzz_error_check(status, &err);
        s->stmt_open[i] = status == CN_OK;
        s->conn_of_stmt[i] = c;
        break;
    }
    case 2:
        if (s->result_open[i]) close_result(s, i);
        status = cn_execute(s->stmts[i], &s->results[i], &err);
        fuzz_error_check(status, &err);
        s->result_open[i] = status == CN_OK;
        s->stmt_of_result[i] = i;
        break;
    case 3: {
        const uint32_t r = (uint32_t)(arg >> 4) % SLOTS;
        if (s->batch_open[i]) close_batch(s, i);
        status = cn_result_next(s->results[r], &s->batches[i], &err);
        fuzz_error_check(status, &err);
        s->batch_open[i] = status == CN_OK;
        s->result_of_batch[i] = r;
        break;
    }
    case 4:
        check(cn_batch_release(s->batches[i]));
        s->batch_open[i] = false;
        break;
    case 5:
        if (s->result_open[i])
            close_result(s, i);
        else
            check(cn_result_close(s->results[i]));
        break;
    case 6:
        if (s->stmt_open[i])
            close_stmt(s, i);
        else
            check(cn_stmt_close(s->stmts[i]));
        break;
    case 7:
        if (s->conn_open[i])
            close_conn(s, i);
        else
            check(cn_disconnect(s->conns[i]));
        break;
    case 8: check(cn_cancel(s->conns[i])); break;
    case 9:
        status = cn_begin(s->conns[i], 0, &err);
        fuzz_error_check(status, &err);
        break;
    case 10: {
        cn_commit_info info = {.struct_size = sizeof info};
        status = (arg & 0x80) != 0 ? cn_rollback(s->conns[i]) : cn_commit(s->conns[i], &info, &err);
        FUZZ_CHECK(fuzz_public(status) || status == CN_COMMIT_UNKNOWN);
        break;
    }
    case 11: {
        uint32_t rows = 0;
        status = cn_batch_rows(s->batches[i], &rows);
        check(status);
        if (status == CN_OK) read_cell(s->batches[i], (uint32_t)(arg >> 6), (uint32_t)(arg >> 2) % (rows + 1));
        break;
    }
    case 12: {
        cn_value value;
        check(cn_batch_value(s->batches[i], (uint32_t)(arg >> 5), (uint32_t)(arg >> 2) * 97u, &value));
        break;
    }
    case 13: {
        const int64_t v = (int8_t)arg;
        cn_value value = {.type = (arg & 1) != 0 ? CN_TYPE_INT64 : CN_TYPE_NULL, .u.i64 = v};
        check(cn_bind_value(s->stmts[i], "p", 1, &value));
        break;
    }
    }
}

// NOLINTNEXTLINE(readability-identifier-naming)
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct state s;
    const cn_db database = fuzz_db();
    memset(&s, 0, sizeof s);
    for (size_t at = 0; at + 1 < size && at < 512; at += 2) step(&s, database, data[at], data[at + 1]);
    for (uint32_t i = 0; i < SLOTS; i++) close_conn(&s, i);
    FUZZ_CHECK(fuzz_only_conns(database, 0));
    return 0;
}
