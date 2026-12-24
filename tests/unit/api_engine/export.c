/* COPY (query) TO over the real engine: to a file under the write grant and to a bound host sink, in every format that
 * the writers take, then read back by COPY ... FROM. Also the failures: a file that exists, a lossy column and a
 * failing host sink, each of which leaves no file and gives the sink one finish(0). */
#include "engine_test.h"

static cn_error error;
static char dir[CN_TEST_PATH];

enum : uint32_t { SINK_MAX = 1u << 20, PEOPLE = 500 };

struct sink_state {
    uint8_t bytes[SINK_MAX];
    uint32_t len;
    uint32_t writes, finishes, commit;
    uint32_t fail_at;                 /* the write that fails, 0 for none */
    uint32_t last_write, finished_at; /* in the events of both sinks */
};

static struct sink_state sink_state, rel_state;
static uint32_t sink_events;

static void sink_reset(uint32_t fail_at)
{
    memset(&sink_state, 0, sizeof sink_state);
    memset(&rel_state, 0, sizeof rel_state);
    sink_events = 0;
    sink_state.fail_at = fail_at;
}

static cn_status sink_write(void *ctx, const uint8_t *src, uint32_t n)
{
    struct sink_state *sink = ctx;
    sink->writes++;
    if (sink->writes == sink->fail_at) return CN_ERR_IO;
    if (n > SINK_MAX - sink->len) return CN_ERR_ARGUMENT;
    memcpy(sink->bytes + sink->len, src, n);
    sink->len += n;
    sink->last_write = ++sink_events;
    return CN_OK;
}

static cn_status sink_finish(void *ctx, uint32_t commit)
{
    struct sink_state *sink = ctx;
    sink->finishes++;
    sink->commit = commit;
    sink->finished_at = ++sink_events;
    return CN_OK;
}

/* The sink's bytes as a source, for the round trip back. */
struct source_state {
    const uint8_t *bytes;
    uint32_t len, pos;
};

static cn_status source_read(void *ctx, uint8_t *dst, uint32_t cap, uint32_t *n)
{
    struct source_state *source = ctx;
    uint32_t take = source->len - source->pos < cap ? source->len - source->pos : cap;
    memcpy(dst, source->bytes + source->pos, take);
    source->pos += take;
    *n = take;
    return CN_OK;
}

static void dir_make(const char *name)
{
    cn_test_mkdir(CN_SCRATCH_DIR);
    snprintf(dir, sizeof dir, "%s/%s_%lu", CN_SCRATCH_DIR, name, cn_test_pid());
    cn_test_mkdir(dir);
}

static void file_path(char *out, const char *name)
{
    snprintf(out, CN_TEST_PATH, "%s/%s", dir, name);
}

static bool open_granted(const char *name, char *path, cn_db *database, cn_conn *conn)
{
    scratch_path(path, CN_TEST_PATH, name);
    cn_open_options options = {.flags = CN_OPEN_ALLOW_UNVERIFIED_FS,
                               .struct_size = sizeof options,
                               .busy_timeout_ms = UINT32_MAX,
                               .memory_limit = 256ull << 20,
                               .threads = 2,
                               .file_access = CN_FS_GRANTED_ONLY};
    return cn_open(path, strlen(path), &options, database, &error) == CN_OK &&
           cn_fs_grant(*database, dir, strlen(dir), CN_FS_READ | CN_FS_WRITE, &error) == CN_OK &&
           cn_connect(*database, conn, nullptr) == CN_OK;
}

static bool close_granted(const char *path, cn_db database, cn_conn conn)
{
    return cn_disconnect(conn) == CN_OK && all_closed(database) && cn_close(database) == CN_OK && cn_test_remove(path);
}

/* Runs text with $out bound to the sink when sink is set, and $rels bound to the second sink when rel is set. Gives the
 * first cell of its one row, or the status of the failure. */
static cn_status run_pair(cn_conn conn, const char *text, bool sink, bool rel, int64_t *rows)
{
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    if (sink) {
        const cn_sink bound = {
            .struct_size = sizeof bound, .write = sink_write, .finish = sink_finish, .ctx = &sink_state};
        status = cn_bind_sink(stmt, "out", 3, &bound);
    }
    if (rel && status == CN_OK) {
        const cn_sink bound = {
            .struct_size = sizeof bound, .write = sink_write, .finish = sink_finish, .ctx = &rel_state};
        status = cn_bind_sink(stmt, "rels", 4, &bound);
    }
    if (status == CN_OK) status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, &error);
        if (status == CN_OK) {
            cn_value value;
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK && value.type == CN_TYPE_INT64) *rows = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return status;
}

static cn_status run_one(cn_conn conn, const char *text, bool sink, int64_t *rows)
{
    return run_pair(conn, text, sink, false, rows);
}

static cn_status count_of(cn_conn conn, const char *text, int64_t *out)
{
    return run_one(conn, text, false, out);
}

static uint32_t file_read(const char *name, uint8_t *out, uint32_t cap)
{
    char path[CN_TEST_PATH];
    file_path(path, name);
    FILE *file = fopen(path, "rb");
    if (file == nullptr) return UINT32_MAX;
    const size_t n = fread(out, 1, cap, file);
    fclose(file);
    return (uint32_t)n;
}

static bool file_exists(const char *name)
{
    char path[CN_TEST_PATH];
    file_path(path, name);
    return cn_test_exists(path);
}

static void file_remove(const char *name)
{
    char path[CN_TEST_PATH];
    file_path(path, name);
    cn_test_remove(path);
}

/* The files that a run left in dir besides the named ones, such as a staged file that was not removed. */
static uint32_t stray_files(void)
{
    return cn_test_entries(dir, "", false, nullptr, 0);
}

static const char people[] =
    "UNWIND range(1, 500) AS i CREATE (:P {id: i, name: 'n' + toString(i), score: i * 0.5, ok: i % 2 = 0, "
    "born: date('2000-01-01') + duration({days: i}), note: CASE WHEN i % 7 = 0 THEN null ELSE 'x,\"y\"' END})";
static const char query[] =
    "MATCH (p:P) RETURN p.id AS id, p.name AS name, p.score AS score, p.ok AS ok, p.born AS born, p.note AS note "
    "ORDER BY id";

struct format_case {
    const char *file;
    const char *options;
    const char *read_options;
};

static const struct format_case cases[] = {
    {"p.csv", "{format: 'csv'}", "{key: 'id', header: true, types: {born: 'date'}}"},
    {"p.tsv", "{format: 'tsv', null_text: 'NULL'}",
     "{key: 'id', format: 'tsv', header: true, null_text: 'NULL', types: {born: 'date'}}"},
    {"p.csv.gz", "{format: 'csv', outer_codec: 'gzip', delimiter: ';'}",
     "{key: 'id', header: true, delimiter: ';', outer_codec: 'gzip', types: {born: 'date'}}"},
    {"p.parquet", "{format: 'parquet', outer_codec: 'snappy'}", "{key: 'id', format: 'parquet'}"},
    {"p_gz.parquet", "{format: 'parquet', outer_codec: 'gzip'}", "{key: 'id', format: 'parquet'}"},
    {"p.jsonl", "{format: 'jsonl'}", "{key: 'id', format: 'jsonl', types: {born: 'date'}}"},
    {"p.json.gz", "{format: 'json', outer_codec: 'gzip'}",
     "{key: 'id', format: 'json', outer_codec: 'gzip', types: {born: 'date'}}"},
};

/* The rows read back from the copy under label: the same count, the same sums and the same nulls. */
static bool same_rows(cn_conn conn, const char *label)
{
    char text[256];
    int64_t got = 0;
    snprintf(text, sizeof text, "MATCH (q:%s) RETURN count(q)", label);
    if (count_of(conn, text, &got) != CN_OK || got != PEOPLE) return false;
    snprintf(text, sizeof text,
             "MATCH (q:%s), (p:P {id: q.id}) WHERE q.name = p.name AND q.score = p.score AND q.ok = p.ok AND "
             "q.born = p.born AND (q.note = p.note OR (q.note IS NULL AND p.note IS NULL)) RETURN count(q)",
             label);
    if (count_of(conn, text, &got) != CN_OK || got != PEOPLE) {
        printf("  %s: %lld rows equal\n", label, (long long)got);
        return false;
    }
    return true;
}

/* Every format to a file and to a host sink: the same bytes, the row count, and the rows again through COPY FROM. */
CN_TEST(u_api_export_formats)
{
    static uint8_t file_bytes[SINK_MAX];
    static char path[CN_TEST_PATH], text[1024];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_formats");
    CN_CHECK(open_granted("export_formats", path, &database, &conn));
    CN_CHECK(exec_text(conn, people) == CN_OK);
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char target[CN_TEST_PATH], label[16];
        file_path(target, cases[i].file);
        file_remove(cases[i].file);
        snprintf(text, sizeof text, "COPY (%s) TO '%s' %s", query, target, cases[i].options);
        rows = 0;
        CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == PEOPLE);
        if (rows != PEOPLE) printf("  %s: %s\n", cases[i].file, cn_error_message(&error));
        const uint32_t len = file_read(cases[i].file, file_bytes, SINK_MAX);
        CN_CHECK(len != UINT32_MAX && len > 0);
        sink_reset(0);
        snprintf(text, sizeof text, "COPY (%s) TO $out %s", query, cases[i].options);
        rows = 0;
        CN_CHECK(run_one(conn, text, true, &rows) == CN_OK && rows == PEOPLE);
        CN_CHECK(sink_state.finishes == 1 && sink_state.commit == 1);
        // Parquet and gzip carry no time or random bytes, so the two outputs are equal.
        CN_CHECK(sink_state.len == len && memcmp(sink_state.bytes, file_bytes, len) == 0);
        snprintf(label, sizeof label, "F%u", i);
        snprintf(text, sizeof text, "COPY %s FROM '%s' %s", label, target, cases[i].read_options);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        CN_CHECK(same_rows(conn, label));
        cn_stmt stmt;
        struct source_state source = {.bytes = sink_state.bytes, .len = sink_state.len};
        const cn_source bound = {.struct_size = sizeof bound, .read = source_read, .ctx = &source};
        snprintf(label, sizeof label, "H%u", i);
        snprintf(text, sizeof text, "COPY %s FROM $in %s", label, cases[i].read_options);
        CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error) == CN_OK);
        CN_CHECK(cn_bind_source(stmt, "in", 2, &bound) == CN_OK);
        cn_result result;
        CN_CHECK(cn_execute(stmt, &result, &error) == CN_OK);
        cn_result_close(result);
        cn_stmt_close(stmt);
        CN_CHECK(same_rows(conn, label));
        file_remove(cases[i].file);
    }
    const char *dialects[] = {"quote: \"'\"", "escape: '\\\\'"};
    for (uint32_t i = 0; i < 2; i++) {
        char target[CN_TEST_PATH];
        file_path(target, "quotes.csv");
        snprintf(text, sizeof text, "COPY (RETURN 'a\"b,c' AS v, \"it's\" AS w, 'a\\\\b' AS x) TO '%s' {%s}", target,
                 dialects[i]);
        CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 1);
        snprintf(text, sizeof text, "COPY Q%u FROM '%s' {header: true, %s}", i, target, dialects[i]);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        snprintf(text, sizeof text,
                 "MATCH (n:Q%u) WHERE n.v = 'a\"b,c' AND n.w = \"it's\" AND n.x = 'a\\\\b' RETURN count(n)", i);
        CN_CHECK(count_of(conn, text, &rows) == CN_OK && rows == 1);
        file_remove("quotes.csv");
    }
    CN_CHECK(stray_files() == 0);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

CN_TEST(u_api_export_numeric_text)
{
    char path[CN_TEST_PATH], text[512], target[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("numeric_text");
    CN_CHECK(open_granted("numeric_text", path, &database, &conn));
    file_path(target, "t.csv");
    snprintf(text, sizeof text, "COPY (RETURN '02134' AS zip, 'true' AS b, '42' AS n) TO '%s'", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 1);
    snprintf(text, sizeof text, "COPY X FROM '%s' {header: true}", target);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (x:X) WHERE x.zip = '02134' AND x.b = true AND x.n = 42 RETURN count(x)", &rows) ==
                 CN_OK &&
             rows == 1);
    file_remove("t.csv");
    CN_CHECK(close_granted(path, database, conn));
    CN_CHECK(cn_test_rmdir(dir));
}

/* A delimiter or quote that a number or a date's text holds: the field is quoted and reads back whole. A graph's
 * label holding the delimiter, which no quote can hold, is refused before any file is written. */
CN_TEST(u_api_export_delimiter_in_value)
{
    static const char *const dialects[] = {"delimiter: '.'", "delimiter: '-'", "delimiter: ':'", "quote: '5'"};
    static char path[CN_TEST_PATH], text[512], target[CN_TEST_PATH], rels[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("delimiter_in_value");
    CN_CHECK(open_granted("delimiter_in_value", path, &database, &conn));
    file_path(target, "t.csv");
    for (uint32_t i = 0; i < sizeof dialects / sizeof dialects[0]; i++) {
        snprintf(text, sizeof text,
                 "COPY (RETURN 1.5 AS v, -3 AS i, localtime('12:34:56') AS t, date('2024-02-29') AS d) TO '%s' {%s}",
                 target, dialects[i]);
        CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 1);
        snprintf(text, sizeof text, "COPY D%u FROM '%s' {header: true, %s}", i, target, dialects[i]);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        snprintf(text, sizeof text,
                 "MATCH (x:D%u) WHERE size(keys(x)) = 4 AND x.v = 1.5 AND x.i = -3 AND toString(x.t) = '12:34:56' "
                 "AND toString(x.d) = '2024-02-29' RETURN count(x)",
                 i);
        CN_CHECK(count_of(conn, text, &rows) == CN_OK && rows == 1);
        file_remove("t.csv");
    }
    CN_CHECK(exec_text(conn, "CREATE (:`a\tb`)") == CN_OK);
    file_path(target, "nodes.csv");
    file_path(rels, "rels.csv");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s', delimiter: '\t'}", target, rels);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(!file_exists("nodes.csv") && !file_exists("rels.csv") && stray_files() == 0);
    CN_CHECK(close_granted(path, database, conn));
    CN_CHECK(cn_test_rmdir(dir));
}

/* The exact text of a small CSV and N-Quads export, and the default format with a header. */
CN_TEST(u_api_export_text)
{
    static uint8_t bytes[4096];
    static char path[CN_TEST_PATH], text[1024], target[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_text");
    CN_CHECK(open_granted("export_text", path, &database, &conn));
    file_path(target, "t.csv");
    file_remove("t.csv");
    snprintf(text, sizeof text, "COPY (UNWIND [1, 2, null] AS x RETURN x, 'a' + toString(x) AS s) TO '%s'", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 3);
    uint32_t len = file_read("t.csv", bytes, sizeof bytes);
    static const char csv[] = "\"x\",\"s\"\n1,\"a1\"\n2,\"a2\"\n,\n";
    CN_CHECK(len == sizeof csv - 1 && memcmp(bytes, csv, len) == 0);
    if (len != sizeof csv - 1) printf("  csv %u: %.*s\n", len, (int)(len == UINT32_MAX ? 0 : len), (const char *)bytes);
    file_remove("t.csv");
    snprintf(text, sizeof text, "COPY (UNWIND [1.5, 0.0/0.0, 1.0/0.0] AS f RETURN f) TO '%s'", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 3);
    snprintf(text, sizeof text, "COPY X FROM '%s' {header: true}", target);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    const char *query_floats = "MATCH (n:X) RETURN n.f";
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, query_floats, strlen(query_floats), 0, &stmt, &error) == CN_OK);
    CN_CHECK(cn_execute(stmt, &result, &error) == CN_OK);
    uint32_t seen = 0;
    cn_status status;
    while ((status = cn_result_next(result, &batch, &error)) == CN_OK) {
        uint32_t n = 0;
        CN_CHECK(cn_batch_rows(batch, &n) == CN_OK);
        for (uint32_t i = 0; i < n; i++) {
            cn_value value;
            CN_CHECK(cn_batch_value(batch, 0, i, &value) == CN_OK);
            CN_CHECK(value.type == CN_TYPE_FLOAT64);
            if (value.u.f64 == 1.5) seen |= 1;
            if (__builtin_isnan(value.u.f64)) seen |= 2;
            if (value.u.f64 == __builtin_inf()) seen |= 4;
        }
        cn_batch_release(batch);
    }
    CN_CHECK(status == CN_EOF && seen == 7);
    cn_result_close(result);
    cn_stmt_close(stmt);
    file_remove("t.csv");
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (RETURN 0 AS n) TO $out {null_text: '0'}", true, &rows) == CN_OK);
    CN_CHECK(sink_state.len == 8 && memcmp(sink_state.bytes, "\"n\"\n\"0\"\n", 8) == 0);
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (RETURN null AS n) TO $out {null_text: 'a,b'}", true, &rows) == CN_ERR_ARGUMENT);
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (RETURN true AS n) TO $out {format: 'tsv', null_text: 'true'}", true, &rows) ==
             CN_ERR_EXPORT_LOSSY);
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (RETURN 'a\tb' AS s) TO $out {format: 'tsv'}", true, &rows) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(sink_state.finishes == 1 && sink_state.commit == 0);
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (UNWIND range(1, 0) AS x RETURN x) TO $out {format: 'tsv'}", true, &rows) == CN_OK &&
             rows == 0);
    CN_CHECK(sink_state.len == 2 && memcmp(sink_state.bytes, "x\n", 2) == 0 && sink_state.finishes == 1 &&
             sink_state.commit == 1);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

/* An existing target, a node column, a sink write that fails and a key of COPY FROM. Each one fails and publishes
 * nothing, and a sink that the statement took gets one finish(0). */
CN_TEST(u_api_export_failures)
{
    static char path[CN_TEST_PATH], text[1024], target[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_failures");
    CN_CHECK(open_granted("export_failures", path, &database, &conn));
    CN_CHECK(exec_text(conn, people) == CN_OK);
    file_path(target, "exists.csv");
    FILE *file = fopen(target, "wb");
    CN_CHECK(file != nullptr);
    if (file != nullptr) fclose(file);
    snprintf(text, sizeof text, "COPY (%s) TO '%s'", query, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_FILE_ACCESS_DENIED);
    file_remove("exists.csv");
    file_path(target, "lossy.csv");
    snprintf(text, sizeof text, "COPY (MATCH (p:P) RETURN p) TO '%s'", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY && !file_exists("lossy.csv"));
    // A value found to be unrepresentable after output began: the staged file goes.
    snprintf(text, sizeof text, "COPY (UNWIND [1, 2, 'x'] AS v RETURN v) TO '%s' {format: 'parquet'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY && !file_exists("lossy.csv"));
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (MATCH (p:P) RETURN p) TO $out", true, &rows) == CN_ERR_EXPORT_LOSSY);
    CN_CHECK(sink_state.writes == 0 && sink_state.finishes == 1 && sink_state.commit == 0);
    // Found after the first row: the host had received nothing yet, and gets the discard.
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (UNWIND [1, 2, 'x'] AS v RETURN v) TO $out {format: 'parquet'}", true, &rows) ==
             CN_ERR_EXPORT_LOSSY);
    CN_CHECK(sink_state.writes == 0 && sink_state.finishes == 1 && sink_state.commit == 0);
    sink_reset(1);
    snprintf(text, sizeof text, "COPY (%s) TO $out", query);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_ERR_IO);
    CN_CHECK(sink_state.writes == 1 && sink_state.finishes == 1 && sink_state.commit == 0);
    sink_reset(0);
    snprintf(text, sizeof text, "COPY (%s) TO $out {key: 'id'}", query);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_ERR_SEMANTIC && sink_state.finishes == 0);
    CN_CHECK(run_one(conn, "COPY (RETURN 1 AS x) TO 1", false, &rows) == CN_ERR_SEMANTIC);
    // The plan depends on the format, so Parquet named by a parameter is refused when the statement runs.
    cn_stmt stmt;
    cn_result result;
    const char *by_param = "COPY (RETURN 1 AS x) TO $out {format: $f}";
    const cn_value parquet = {.type = CN_TYPE_STRING, .u.bytes = {(const uint8_t *)"parquet", 7}};
    const cn_sink bound = {.struct_size = sizeof bound, .write = sink_write, .finish = sink_finish, .ctx = &sink_state};
    sink_reset(0);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, by_param, strlen(by_param), 0, &stmt, &error) == CN_OK);
    CN_CHECK(cn_bind_sink(stmt, "out", 3, &bound) == CN_OK && cn_bind_value(stmt, "f", 1, &parquet) == CN_OK);
    cn_status status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        cn_batch batch;
        status = cn_result_next(result, &batch, &error);
        if (status == CN_OK) cn_batch_release(batch);
        cn_result_close(result);
    }
    CN_CHECK(status == CN_ERR_ARGUMENT && strstr(cn_error_message(&error), "string literal") != nullptr);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK && sink_state.writes == 0);
    CN_CHECK(stray_files() == 0);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

cn_status api_stmt_plan_has(cn_stmt handle, uint16_t op, bool *out); /* api's test hook */

enum : uint16_t { OP_ARGUMENT = 1 }; /* PLAN_OP_ARGUMENT */

/* A path whose extension names another format needs its format; a statement's errors past compile have no position;
 * a folder that takes no new file is named as such; the query of COPY plans as a statement of its own. */
CN_TEST(u_api_export_named_files)
{
    static char path[CN_TEST_PATH], text[1024], target[CN_TEST_PATH], locked[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_named");
    CN_CHECK(open_granted("export_named", path, &database, &conn));
    CN_CHECK(exec_text(conn, people) == CN_OK);
    file_path(target, "people.parquet");
    snprintf(text, sizeof text, "COPY (%s) TO '%s'", query, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_ARGUMENT && !file_exists("people.parquet"));
    CN_CHECK(strstr(cn_error_message(&error), "format: 'parquet'") != nullptr);
    file_path(target, "people.JSONL.gz");
    snprintf(text, sizeof text, "COPY (%s) TO '%s' {outer_codec: 'gzip'}", query, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_ARGUMENT && !file_exists("people.JSONL.gz"));
    CN_CHECK(strstr(cn_error_message(&error), "format: 'jsonl'") != nullptr);
    file_path(target, "people.parquet");
    snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: 'csv', header: true}", query, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && file_exists("people.parquet"));
    snprintf(text, sizeof text, "COPY Q FROM '%s' {key: 'id', header: true}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_ARGUMENT);
    CN_CHECK(strstr(cn_error_message(&error), "format: 'parquet'") != nullptr);
    snprintf(text, sizeof text, "COPY Q FROM '%s' {key: 'id', header: true, format: 'csv'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK);
    file_remove("people.parquet");

    file_path(target, "bad.csv");
    FILE *file = fopen(target, "wb");
    CN_CHECK(file != nullptr);
    if (file != nullptr) {
        fputs("id\n\"1\"x\n", file);
        fclose(file);
    }
    snprintf(text, sizeof text, "COPY B FROM '%s' {key: 'id', header: true}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(cn_error_phase(&error) == CN_PHASE_RUNTIME && cn_error_position(&error) == UINT64_MAX);
    file_remove("bad.csv");

    snprintf(locked, sizeof locked, "%s/locked", dir);
    CN_CHECK(cn_test_mkdir(locked));
    CN_CHECK(cn_test_dir_writable(locked, false));
    snprintf(text, sizeof text, "COPY (%s) TO '%s/out.csv'", query, locked);
    cn_status status = run_one(conn, text, false, &rows);
    CN_CHECK(cn_test_dir_writable(locked, true));
    CN_CHECK(status == CN_ERR_FILE_ACCESS_DENIED && strstr(cn_error_message(&error), "cn-stage") == nullptr);
    CN_CHECK(cn_test_rmdir(locked));

    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    bool argument = true;
    const char *copy = "COPY (MATCH (p:P) RETURN p.id AS id) TO $out";
    const cn_sink bound = {.struct_size = sizeof bound, .write = sink_write, .finish = sink_finish, .ctx = &sink_state};
    sink_reset(0);
    CN_CHECK(cn_prepare(conn, CN_LANG_OPENCYPHER, copy, strlen(copy), 0, &stmt, &error) == CN_OK);
    CN_CHECK(cn_bind_sink(stmt, "out", 3, &bound) == CN_OK && cn_execute(stmt, &result, &error) == CN_OK);
    CN_CHECK(cn_result_next(result, &batch, &error) == CN_OK);
    cn_batch_release(batch);
    CN_CHECK(cn_result_close(result) == CN_OK && sink_state.commit == 1);
    CN_CHECK(api_stmt_plan_has(stmt, OP_ARGUMENT, &argument) == CN_OK && !argument);
    CN_CHECK(cn_stmt_close(stmt) == CN_OK);
    CN_CHECK(stray_files() == 0);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

/* The exported file is exactly want. It is printed when it is not. */
static bool file_is(const char *name, const char *want)
{
    static uint8_t bytes[8192];
    const uint32_t len = file_read(name, bytes, sizeof bytes);
    const bool same = len == strlen(want) && memcmp(bytes, want, len) == 0;
    if (!same) printf("  %s: %.*s\n", name, (int)(len == UINT32_MAX ? 0 : len), (const char *)bytes);
    return same;
}

static int64_t id_of(cn_conn conn, const char *text)
{
    int64_t id = -1;
    return count_of(conn, text, &id) == CN_OK ? id : -1;
}

/* COPY GRAPH. A CSV pair and GraphML of the property graph are exact, to files and to host sinks. N-Quads and TriG of
 * its quads are exact and read back. Refused, publishing nothing: a property of two types, a list in GraphML, a triple
 * format with a named graph, a format parameter, a missing relationships target, and one sink for both. COPY GRAPH FROM
 * still loads label GRAPH. */
CN_TEST(u_api_export_graph)
{
    static char want[4096];
    static char path[CN_TEST_PATH], text[1024], target[CN_TEST_PATH], rels[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_graph");
    CN_CHECK(open_granted("export_graph", path, &database, &conn));
    CN_CHECK(exec_text(conn, "CREATE (:A:B {name: 'x', n: 1})-[:R {w: 1.5}]->(:C {name: 'y'})") == CN_OK);
    const int64_t a = id_of(conn, "MATCH (a:A) RETURN id(a)"), c = id_of(conn, "MATCH (c:C) RETURN id(c)");
    const int64_t r = id_of(conn, "MATCH ()-[r]->() RETURN id(r)");
    file_path(target, "nodes.csv");
    file_path(rels, "rels.csv");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s'}", target, rels);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 3);
    snprintf(want, sizeof want, "\":ID\",\":LABEL\",\"n\",\"name\"\n%lld,\"A;B\",1,\"x\"\n%lld,\"C\",,\"y\"\n",
             (long long)a, (long long)c);
    CN_CHECK(file_is("nodes.csv", want));
    snprintf(want, sizeof want, "\":START_ID\",\":END_ID\",\":TYPE\",\"w\"\n%lld,%lld,\"R\",1.5\n", (long long)a,
             (long long)c);
    CN_CHECK(file_is("rels.csv", want));
    // The same pair to two host sinks, each finished once both have all their bytes. Then nodes to a host sink and
    // relationships to a path.
    static uint8_t nodes_bytes[4096];
    const uint32_t nodes_len = file_read("nodes.csv", nodes_bytes, sizeof nodes_bytes);
    sink_reset(0);
    CN_CHECK(run_pair(conn, "COPY GRAPH TO $out {relationships: $rels}", true, true, &rows) == CN_OK && rows == 3);
    CN_CHECK(sink_state.len == nodes_len && memcmp(sink_state.bytes, nodes_bytes, nodes_len) == 0);
    CN_CHECK(rel_state.len == strlen(want) && memcmp(rel_state.bytes, want, rel_state.len) == 0);
    CN_CHECK(sink_state.commit == 1 && rel_state.commit == 1 && sink_state.finishes == 1 && rel_state.finishes == 1);
    CN_CHECK(sink_state.finished_at > rel_state.last_write && rel_state.finished_at > sink_state.finished_at);
    file_remove("rels.csv");
    sink_reset(0);
    snprintf(text, sizeof text, "COPY GRAPH TO $out {relationships: '%s'}", rels);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_OK && rows == 3 && sink_state.len == nodes_len);
    CN_CHECK(sink_state.commit == 1 && file_is("rels.csv", want));
    // A host sink that fails leaves no file of the pair.
    file_remove("nodes.csv");
    file_remove("rels.csv");
    sink_reset(1);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_ERR_IO && sink_state.commit == 0);
    CN_CHECK(!file_exists("rels.csv") && stray_files() == 0);
    sink_reset(0);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_OK && file_is("rels.csv", want));
    file_remove("rels.csv");
    file_path(target, "g.graphml");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {format: 'graphml'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 3);
    snprintf(want, sizeof want,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<graphml xmlns=\"http://graphml.graphdrawing.org/xmlns\">\n"
             "<key id=\"labels\" for=\"node\" attr.name=\":LABEL\" attr.type=\"string\"/>\n"
             "<key id=\"type\" for=\"edge\" attr.name=\":TYPE\" attr.type=\"string\"/>\n"
             "<key id=\"n6e\" for=\"node\" attr.name=\"n\" attr.type=\"long\"/>\n"
             "<key id=\"n6e616d65\" for=\"node\" attr.name=\"name\" attr.type=\"string\"/>\n"
             "<key id=\"e77\" for=\"edge\" attr.name=\"w\" attr.type=\"double\"/>\n"
             "<graph id=\"G\" edgedefault=\"directed\">\n"
             "<node id=\"n%lld\"><data key=\"labels\">A;B</data><data key=\"n6e\">1</data>"
             "<data key=\"n6e616d65\">x</data></node>\n"
             "<node id=\"n%lld\"><data key=\"labels\">C</data><data key=\"n6e616d65\">y</data></node>\n"
             "<edge id=\"e%lld\" source=\"n%lld\" target=\"n%lld\"><data key=\"type\">R</data>"
             "<data key=\"e77\">1.5</data></edge>\n</graph>\n</graphml>\n",
             (long long)a, (long long)c, (long long)r, (long long)a, (long long)c);
    CN_CHECK(file_is("g.graphml", want));
    // The same document to a host sink.
    static uint8_t file_bytes[8192];
    const uint32_t len = file_read("g.graphml", file_bytes, sizeof file_bytes);
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY GRAPH TO $out {format: 'graphml'}", true, &rows) == CN_OK && rows == 3);
    CN_CHECK(sink_state.len == len && memcmp(sink_state.bytes, file_bytes, len) == 0 && sink_state.commit == 1);
    file_remove("g.graphml");
    // A triple in each RDF format, then a quad of a named graph. The default graph comes first, TriG puts the named one
    // in a block, and a triple format cannot hold it.
    static const char triple[] = "<http://e/s> <http://e/p> \"v\"@en .\n";
    static const char quads[] =
        "<http://e/s> <http://e/p> \"v\"@en .\n<http://e/s> <http://e/p> <http://e/o> <http://e/g> .\n";
    static const struct {
        const char *format, *file, *text, *named; /* named: with the named graph, nullptr when it cannot hold it */
    } rdf[] = {
        {"turtle", "t.ttl", triple, nullptr},
        {"rdfxml", "t.rdf",
         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<rdf:RDF "
         "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n"
         "<rdf:Description rdf:about=\"http://e/s\"><p:p xmlns:p=\"http://e/\" xml:lang=\"en\">v</p:p>"
         "</rdf:Description>\n</rdf:RDF>\n",
         nullptr},
        {"jsonld", "t.jsonld",
         "[\n{\"@id\":\"http://e/s\",\"http://e/p\":[{\"@value\":\"v\",\"@language\":\"en\"}]}\n]\n",
         "[\n{\"@id\":\"http://e/s\",\"http://e/p\":[{\"@value\":\"v\",\"@language\":\"en\"}]},\n"
         "{\"@id\":\"http://e/g\",\"@graph\":[{\"@id\":\"http://e/s\",\"http://e/p\":[{\"@id\":\"http://e/"
         "o\"}]}]}\n]\n"},
    };
    for (uint32_t i = 0; i < 2; i++) {
        file_path(target, "in.nq");
        FILE *file = fopen(target, "wb");
        CN_CHECK(file != nullptr);
        if (file != nullptr) {
            fputs(i == 0 ? triple : quads, file);
            fclose(file);
        }
        snprintf(text, sizeof text, "COPY _ FROM '%s' {format: 'nquads'}", target);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        file_remove("in.nq");
        for (uint32_t f = 0; f < sizeof rdf / sizeof rdf[0]; f++) {
            file_path(target, rdf[f].file);
            snprintf(text, sizeof text, "COPY GRAPH TO '%s' {format: '%s'}", target, rdf[f].format);
            const cn_status status = run_one(conn, text, false, &rows);
            const char *want_text = i == 0 ? rdf[f].text : rdf[f].named;
            CN_CHECK(want_text != nullptr ? status == CN_OK && file_is(rdf[f].file, want_text)
                                          : status == CN_ERR_EXPORT_LOSSY && !file_exists(rdf[f].file));
            file_remove(rdf[f].file);
        }
    }
    file_path(target, "out.nq");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {format: 'nquads'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 2);
    CN_CHECK(file_is("out.nq", quads));
    snprintf(text, sizeof text, "COPY _ FROM '%s' {format: 'nquads'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 2);
    file_remove("out.nq");
    file_path(target, "out.trig");
    snprintf(text, sizeof text, "COPY GRAPH `default` TO '%s' {format: 'trig'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 2);
    CN_CHECK(
        file_is("out.trig",
                "<http://e/s> <http://e/p> \"v\"@en .\n<http://e/g> { <http://e/s> <http://e/p> <http://e/o> . }\n"));
    file_remove("out.trig");
    // Refusals.
    file_path(target, "bad.csv");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s'", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_ARGUMENT && !file_exists("bad.csv"));
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY GRAPH TO $out {relationships: $out}", true, &rows) == CN_ERR_ARGUMENT);
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s'}", target, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_ARGUMENT && !file_exists("bad.csv") && stray_files() == 0);
    CN_CHECK(sink_state.writes == 0 && sink_state.commit == 0);
    CN_CHECK(run_one(conn, "COPY GRAPH TO $out {format: $f}", true, &rows) == CN_ERR_SEMANTIC);
    CN_CHECK(run_one(conn, "COPY GRAPH TO $out {format: 'parquet'}", true, &rows) == CN_ERR_SEMANTIC);
    CN_CHECK(run_one(conn, "COPY GRAPH nope TO $out", true, &rows) == CN_ERR_ENTITY_NOT_FOUND);
    CN_CHECK(run_one(conn, "COPY (RETURN 1 AS x) TO $out {format: 'graphml'}", true, &rows) == CN_ERR_UNSUPPORTED);
    CN_CHECK(exec_text(conn, "CREATE (:M {p: 1}), (:M {p: 'one'}), (:L {tags: ['t']})") == CN_OK);
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s'}", target, rels);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY &&
             strstr(cn_error_message(&error), "'p'") != nullptr);
    CN_CHECK(!file_exists("bad.csv") && !file_exists("rels.csv"));
    CN_CHECK(exec_text(conn, "MATCH (m:M {p: 'one'}) DELETE m") == CN_OK);
    file_path(target, "bad.graphml");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {format: 'graphml'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY &&
             strstr(cn_error_message(&error), "'tags'") != nullptr);
    CN_CHECK(!file_exists("bad.graphml") && stray_files() == 0);
    // Gzip ends the stream of the nodes file and starts that of the relationships file. Both read back.
    CN_CHECK(exec_text(conn, "MATCH (l:L) DELETE l") == CN_OK);
    file_path(target, "nodes.csv.gz");
    file_path(rels, "rels.csv.gz");
    snprintf(text, sizeof text, "COPY GRAPH TO '%s' {relationships: '%s', outer_codec: 'gzip'}", target, rels);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 4);
    snprintf(text, sizeof text, "COPY N FROM '%s' {key: ':ID', header: true, outer_codec: 'gzip'}", target);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    snprintf(text, sizeof text, "COPY Q FROM '%s' {key: ':START_ID', header: true, outer_codec: 'gzip'}", rels);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (n:N) RETURN count(n)", &rows) == CN_OK && rows == 3);
    CN_CHECK(count_of(conn, "MATCH (q:Q) RETURN count(q)", &rows) == CN_OK && rows == 1);
    file_remove("nodes.csv.gz");
    file_remove("rels.csv.gz");
    // GRAPH before FROM is a label.
    file_path(target, "g.csv");
    FILE *file = fopen(target, "wb");
    CN_CHECK(file != nullptr);
    if (file != nullptr) {
        fputs("id\n1\n2\n", file);
        fclose(file);
    }
    snprintf(text, sizeof text, "COPY GRAPH FROM '%s' {key: 'id', header: true}", target);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (g:GRAPH) RETURN count(g)", &rows) == CN_OK && rows == 2);
    // The second file has the bad record: the error, met while its header is read, names that file.
    file_path(rels, "h.csv");
    file = fopen(rels, "wb");
    CN_CHECK(file != nullptr);
    if (file != nullptr) {
        fputs("id\n\"5\n", file);
        fclose(file);
    }
    snprintf(text, sizeof text, "COPY H FROM ['%s', '%s'] {key: 'id', header: true}", target, rels);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_IMPORT_CORRUPT);
    CN_CHECK(strstr(cn_error_message(&error), "source #1:1: quoted field not closed") != nullptr);
    // A row without its key names its source too.
    for (uint32_t i = 0; i < 2; i++) {
        file = fopen(i == 0 ? target : rels, "wb");
        CN_CHECK(file != nullptr);
        if (file != nullptr) {
            fputs(i == 0 ? "id,v\n1,1\n" : "id,v\n,1\n", file);
            fclose(file);
        }
    }
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_CONSTRAINT);
    CN_CHECK(strstr(cn_error_message(&error), "of source 1 has no key") != nullptr);
    file_remove("h.csv");
    file_remove("g.csv");
    // The names RDF/XML has for its own syntax are predicates in the other formats: it would not read them back.
    static const char *const names[] = {"li",       "RDF",       "ID",          "about", "nodeID",    "resource",
                                        "datatype", "parseType", "Description", "bagID", "aboutEach", "aboutEachPrefix",
                                        "type",     "_1"};
    for (uint32_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        cn_stmt stmt;
        cn_result result;
        cn_batch batch;
        snprintf(want, sizeof want, "<http://e/s> <http://www.w3.org/1999/02/22-rdf-syntax-ns#%s> <http://e/o> .\n",
                 names[i]);
        snprintf(text, sizeof text, "CREATE GRAPH syntax%u ANY", i);
        CN_CHECK(cn_prepare(conn, CN_LANG_GQL, text, strlen(text), 0, &stmt, &error) == CN_OK);
        CN_CHECK(cn_execute(stmt, &result, &error) == CN_OK && cn_result_next(result, &batch, &error) == CN_EOF);
        CN_CHECK(cn_result_close(result) == CN_OK && cn_stmt_close(stmt) == CN_OK);
        file_path(target, "name.nt");
        file = fopen(target, "wb");
        CN_CHECK(file != nullptr);
        if (file != nullptr) {
            fputs(want, file);
            fclose(file);
        }
        snprintf(text, sizeof text, "COPY _ FROM '%s' {format: 'ntriples'} OPTIONS {graph: 'syntax%u'}", target, i);
        CN_CHECK(exec_text(conn, text) == CN_OK);
        file_remove("name.nt");
        snprintf(text, sizeof text, "COPY GRAPH syntax%u TO '%s' {format: 'ntriples'}", i, target);
        CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 1 && file_is("name.nt", want));
        file_remove("name.nt");
        file_path(target, "name.rdf");
        snprintf(text, sizeof text, "COPY GRAPH syntax%u TO '%s' {format: 'rdfxml'}", i, target);
        CN_CHECK(run_one(conn, text, false, &rows) == (i < 12 ? CN_ERR_EXPORT_LOSSY : CN_OK));
        CN_CHECK(file_exists("name.rdf") == (i >= 12));
        file_remove("name.rdf");
    }
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

/* A Parquet export of more than 1,000,000 rows is two row groups, cut by ParquetTranspose. Every row loads back. */
CN_TEST(u_api_export_parquet_groups)
{
    enum : int64_t { ROWS = 1000001 };
    char path[CN_TEST_PATH], text[1024], target[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_groups");
    CN_CHECK(open_granted("export_groups", path, &database, &conn));
    file_path(target, "groups.parquet");
    snprintf(text, sizeof text,
             "COPY (UNWIND range(1, %lld) AS i RETURN i, CASE WHEN i %% 3 = 0 THEN null ELSE 'n' + toString(i) END "
             "AS s) TO '%s' {format: 'parquet', outer_codec: 'snappy'}",
             (long long)ROWS, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == ROWS);
    snprintf(text, sizeof text, "COPY G FROM '%s' {key: 'i', format: 'parquet'}", target);
    CN_CHECK(exec_text(conn, text) == CN_OK);
    CN_CHECK(count_of(conn, "MATCH (g:G) RETURN count(g)", &rows) == CN_OK && rows == ROWS);
    CN_CHECK(count_of(conn, "MATCH (g:G) RETURN sum(g.i)", &rows) == CN_OK && rows == ROWS * (ROWS + 1) / 2);
    CN_CHECK(count_of(conn, "MATCH (g:G) WHERE g.s IS NULL RETURN count(g)", &rows) == CN_OK && rows == ROWS / 3);
    CN_CHECK(count_of(conn, "MATCH (g:G {i: 1000000}) RETURN size(g.s)", &rows) == CN_OK && rows == 8);
    file_remove("groups.parquet");
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

/* JSON Lines and JSON of nested lists and maps, exact, and a list above an inline value with a large list inside. A
 * float NaN, a date in a list and a node are refused, publishing nothing. */
CN_TEST(u_api_export_json)
{
    static char want[16384];
    static uint8_t bytes[16384];
    static char path[CN_TEST_PATH], text[1024], target[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_json");
    CN_CHECK(open_granted("export_json", path, &database, &conn));
    static const char query_json[] =
        "UNWIND [1, null] AS x RETURN x, 'a\"b' AS s, [1, 2.5, 'q', null, [true], {k: 'v'}] AS l, "
        "{m: {n: [1]}} AS m, date('2024-01-02') AS d";
    static const char row1[] =
        "{\"x\":1,\"s\":\"a\\\"b\",\"l\":[1,2.5,\"q\",null,[true],{\"k\":\"v\"}],\"m\":{\"m\":{\"n\":[1]}},"
        "\"d\":\"2024-01-02\"}";
    static const char row2[] =
        "{\"x\":null,\"s\":\"a\\\"b\",\"l\":[1,2.5,\"q\",null,[true],{\"k\":\"v\"}],\"m\":{\"m\":{\"n\":[1]}},"
        "\"d\":\"2024-01-02\"}";
    file_path(target, "t.jsonl");
    snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: 'jsonl'}", query_json, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 2);
    snprintf(want, sizeof want, "%s\n%s\n", row1, row2);
    uint32_t len = file_read("t.jsonl", bytes, sizeof bytes);
    CN_CHECK(len == strlen(want) && memcmp(bytes, want, len) == 0);
    if (len != strlen(want)) printf("  jsonl %u: %.*s\n", len, (int)(len == UINT32_MAX ? 0 : len), (const char *)bytes);
    file_remove("t.jsonl");
    sink_reset(0);
    snprintf(text, sizeof text, "COPY (%s) TO $out {format: 'json'}", query_json);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_OK && rows == 2 && sink_state.commit == 1);
    snprintf(want, sizeof want, "[\n%s,\n%s\n]\n", row1, row2);
    CN_CHECK(sink_state.len == strlen(want) && memcmp(sink_state.bytes, want, sink_state.len) == 0);
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (UNWIND [] AS x RETURN x) TO $out {format: 'json'}", true, &rows) == CN_OK &&
             rows == 0 && sink_state.len == 3 && memcmp(sink_state.bytes, "[]\n", 3) == 0);
    // Above an inline value, at two levels.
    sink_reset(0);
    CN_CHECK(run_one(conn,
                     "COPY (RETURN [range(1, 400), [i IN range(1, 300) | 'abcdefgh'], {k: [1]}] AS big) TO $out "
                     "{format: 'jsonl'}",
                     true, &rows) == CN_OK &&
             rows == 1);
    int at = snprintf(want, sizeof want, "{\"big\":[[");
    for (int i = 1; i <= 400; i++) at += snprintf(want + at, sizeof want - (size_t)at, i > 1 ? ",%d" : "%d", i);
    at += snprintf(want + at, sizeof want - (size_t)at, "],[");
    for (int i = 1; i <= 300; i++)
        at += snprintf(want + at, sizeof want - (size_t)at, i > 1 ? ",\"abcdefgh\"" : "\"abcdefgh\"");
    snprintf(want + at, sizeof want - (size_t)at, "],{\"k\":[1]}]}\n");
    CN_CHECK(sink_state.len == strlen(want) && memcmp(sink_state.bytes, want, sink_state.len) == 0);
    // Four large levels, so two wait saved while the deepest is read, then the items after them.
    sink_reset(0);
    CN_CHECK(run_one(conn,
                     "COPY (RETURN [[[range(1, 300)], 5], {k: range(1, 200)}, 6] AS deep) TO $out {format: 'jsonl'}",
                     true, &rows) == CN_OK &&
             rows == 1);
    at = snprintf(want, sizeof want, "{\"deep\":[[[[");
    for (int i = 1; i <= 300; i++) at += snprintf(want + at, sizeof want - (size_t)at, i > 1 ? ",%d" : "%d", i);
    at += snprintf(want + at, sizeof want - (size_t)at, "]],5],{\"k\":[");
    for (int i = 1; i <= 200; i++) at += snprintf(want + at, sizeof want - (size_t)at, i > 1 ? ",%d" : "%d", i);
    snprintf(want + at, sizeof want - (size_t)at, "]},6]}\n");
    CN_CHECK(sink_state.len == strlen(want) && memcmp(sink_state.bytes, want, sink_state.len) == 0);
    // Refusals.
    file_path(target, "bad.jsonl");
    static const char *const refused[] = {"RETURN 0.0 / 0.0 AS f", "RETURN [date('2024-01-01')] AS l",
                                          "CREATE (n:N) RETURN n"};
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: 'jsonl'}", refused[i], target);
        CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY && !file_exists("bad.jsonl"));
    }
    CN_CHECK(stray_files() == 0);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}

/* Runs text to a file, with $u, $d and $x bound to a UUID, the decimal -12.50 and three bytes. Returns its status. */
static cn_status run_typed(cn_conn conn, const char *text, int64_t *rows)
{
    static const uint8_t uuid[16] = {0x12, 0x3e, 0x45, 0x67, 0xe8, 0x9b, 0x12, 0xd3,
                                     0xa4, 0x56, 0x42, 0x66, 0x14, 0x17, 0x40, 0x00};
    static const uint8_t raw[3] = {0, 1, 255};
    cn_stmt stmt;
    cn_result result;
    cn_batch batch;
    cn_status status = cn_prepare(conn, CN_LANG_OPENCYPHER, text, strlen(text), 0, &stmt, &error);
    if (status != CN_OK) return status;
    cn_value u = {.type = CN_TYPE_UUID}, x = {.type = CN_TYPE_BYTES, .u.bytes = {raw, sizeof raw}};
    memcpy(u.u.uuid, uuid, sizeof uuid);
    if (strstr(text, "$u") != nullptr) status = cn_bind_value(stmt, "u", 1, &u);
    if (status == CN_OK && strstr(text, "$d") != nullptr)
        status = cn_bind_text(stmt, "d", 1, CN_TYPE_DECIMAL, "-12.50", 6, nullptr);
    if (status == CN_OK && strstr(text, "$x") != nullptr) status = cn_bind_value(stmt, "x", 1, &x);
    if (status == CN_OK) status = cn_execute(stmt, &result, &error);
    if (status == CN_OK) {
        status = cn_result_next(result, &batch, &error);
        if (status == CN_OK) {
            cn_value value;
            if (cn_batch_value(batch, 0, 0, &value) == CN_OK) *rows = value.u.i64;
            cn_batch_release(batch);
        }
        cn_result_close(result);
    }
    cn_stmt_close(stmt);
    return status;
}

/* The arrow_stream of a column of integers and a column of strings with a null, as pyarrow reads it. */
static const uint8_t arrow_small[] = {
    0xff, 0xff, 0xff, 0xff, 0xc8, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x18, 0x00, 0x04, 0x00, 0x06,
    0x00, 0x08, 0x00, 0x10, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x08, 0x00, 0x00, 0x00, 0x04, 0x00, 0x08,
    0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x5c, 0x00, 0x00, 0x00,
    0x10, 0x00, 0x16, 0x00, 0x04, 0x00, 0x14, 0x00, 0x15, 0x00, 0x08, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x10, 0x00, 0x00,
    0x00, 0x14, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02,
    0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x78, 0x00, 0x00, 0x00, 0x08, 0x00, 0x09, 0x00, 0x04, 0x00, 0x08, 0x00, 0x08,
    0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x16, 0x00,
    0x04, 0x00, 0x14, 0x00, 0x15, 0x00, 0x08, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x10, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00,
    0x00, 0x1c, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x14, 0x00, 0x00, 0x01, 0x00,
    0x00, 0x00, 0x73, 0x00, 0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
    0xff, 0xff, 0xff, 0xd0, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x18, 0x00, 0x04, 0x00, 0x06, 0x00,
    0x08, 0x00, 0x10, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x04, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x18, 0x00, 0x10, 0x00, 0x04, 0x00, 0x08, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x3c, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x31, 0x33, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
};

/* Arrow IPC: the exact bytes of a stream, and the file around the same stream, to a path and to a host sink. Also
 * every type in both, read back by pyarrow when written, and an empty result. Refused, publishing nothing: a value
 * without an Arrow form, two types in one column, a column that is null in the first batch and has values in the
 * second, and gzip. */
CN_TEST(u_api_export_arrow)
{
    static uint8_t bytes[16384];
    static char path[CN_TEST_PATH], text[2048], target[CN_TEST_PATH];
    cn_db database;
    cn_conn conn;
    int64_t rows = 0;
    dir_make("export_arrow");
    CN_CHECK(open_granted("export_arrow", path, &database, &conn));
    static const char small[] = "UNWIND [1, null, 3] AS x RETURN x, toString(x) AS s";
    file_path(target, "s.arrows");
    snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: 'arrow_stream'}", small, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 3);
    uint32_t len = file_read("s.arrows", bytes, sizeof bytes);
    CN_CHECK(len == sizeof arrow_small && memcmp(bytes, arrow_small, len) == 0);
    file_remove("s.arrows");
    // The file holds the same stream between its magic and its footer.
    file_path(target, "s.arrow");
    snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: 'arrow_file'}", small, target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_OK && rows == 3);
    len = file_read("s.arrow", bytes, sizeof bytes);
    CN_CHECK(len != UINT32_MAX && len > 8 + sizeof arrow_small + 10 && memcmp(bytes, "ARROW1\0\0", 8) == 0 &&
             memcmp(bytes + 8, arrow_small, sizeof arrow_small) == 0 && memcmp(bytes + len - 6, "ARROW1", 6) == 0);
    sink_reset(0);
    snprintf(text, sizeof text, "COPY (%s) TO $out {format: 'arrow_file'}", small);
    CN_CHECK(run_one(conn, text, true, &rows) == CN_OK && rows == 3);
    CN_CHECK(sink_state.commit == 1 && sink_state.len == len && memcmp(sink_state.bytes, bytes, len) == 0);
    file_remove("s.arrow");
    static const char rich[] =
        "UNWIND [1, 2] AS i RETURN i AS n, CASE i WHEN 1 THEN true ELSE null END AS b, i * 0.5 AS f, "
        "'\xc3\xa9' + toString(i) AS s, date('2024-01-02') AS d, localtime('12:30:00.5') AS t, "
        "localdatetime('2024-01-02T03:04:05.123') AS ldt, datetime('2024-01-02T03:04:05Z') AS dt, $u AS u, "
        "$d AS dec, $x AS bin";
    static const char *const formats[] = {"arrow_stream", "arrow_file"};
    for (uint32_t i = 0; i < 2; i++) {
        file_path(target, "rich.arrow");
        snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: '%s'}", rich, target, formats[i]);
        CN_CHECK(run_typed(conn, text, &rows) == CN_OK && rows == 2 && file_exists("rich.arrow"));
        file_remove("rich.arrow");
    }
    sink_reset(0);
    CN_CHECK(run_one(conn, "COPY (UNWIND [] AS x RETURN x) TO $out {format: 'arrow_stream'}", true, &rows) == CN_OK &&
             rows == 0);
    CN_CHECK(sink_state.commit == 1 && sink_state.len > 8 &&
             memcmp(sink_state.bytes + sink_state.len - 8, "\xff\xff\xff\xff\0\0\0\0", 8) == 0);
    // Refusals.
    file_path(target, "bad.arrow");
    static const char *const refused[] = {"RETURN duration('P1D') AS d", "UNWIND [1, 'a'] AS v RETURN v",
                                          "UNWIND range(1, 1000001) AS i RETURN CASE WHEN i > 1000000 THEN 1 END AS v"};
    for (uint32_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        snprintf(text, sizeof text, "COPY (%s) TO '%s' {format: 'arrow_stream'}", refused[i], target);
        CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_EXPORT_LOSSY && !file_exists("bad.arrow"));
    }
    CN_CHECK(strstr(cn_error_message(&error), "first record batch") != nullptr);
    snprintf(text, sizeof text, "COPY (RETURN 1 AS x) TO '%s' {format: 'arrow_stream', outer_codec: 'gzip'}", target);
    CN_CHECK(run_one(conn, text, false, &rows) == CN_ERR_UNSUPPORTED && !file_exists("bad.arrow"));
    CN_CHECK(stray_files() == 0);
    CN_CHECK(close_granted(path, database, conn));
    cn_test_rmdir(dir);
}
