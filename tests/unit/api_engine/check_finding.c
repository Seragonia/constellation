/* A real finding through cn_check: a statistic that disagrees with the graph, written by a test procedure the way no
 * statement can, comes back as one report row of the documented shape. */
#include "engine_test.h"

#include "api_internal.h"
#include "exec.h"
#include "store_internal.h"

/* test.stat_add(label): one more node counted under label than the graph holds. */
static cn_status proc_stat_add(struct exec_ctx *ctx, const val_ref *args, uint32_t, struct exec_proc_sink *sink)
{
    if (args[0].tag != FMT_TAG_STRING) return CN_ERR_TYPE;
    const struct base_src name = base_src_slice(&args[0].u.s);
    bool found = false;
    uint64_t label = 0;
    CN_TRY(store_name_find(ctx->txn, FMT_NAME_LABEL, &name, &found, &label));
    if (!found) return CN_ERR_ARGUMENT;
    struct store_key key;
    store_key_tag(&key, FMT_KS_STATDELTA);
    store_key_u64(&key, sink->graph);
    store_key_u8(&key, STAT_NODES);
    store_key_u64(&key, label);
    store_key_u64(&key, 0);
    store_key_u64(&key, 0);
    // The write state stays in the procedure's state across a CN_WAIT, as store_add asks.
    return store_add(ctx->txn, (struct store_wstate *)(void *)sink->state, ctx->wait, store_key_slice(&key), 1);
}

static const struct func_entry stat_add = {
    .name = "test.stat_add",
    // NOLINTNEXTLINE(performance-no-int-to-ptr): impl holds the procedure's pointer
    .impl = (const void *)(uintptr_t)proc_stat_add,
    .name_len = sizeof "test.stat_add" - 1,
    .langs = 1u << CN_LANG_OPENCYPHER,
    .arg_types = {1u << FMT_TAG_STRING},
    .argc_min = 1,
    .argc_max = 1,
    .kind = FUNC_PROCEDURE_TABLE,
    .error_rule = FUNC_ERR_ANY,
    .side_effect = FUNC_FX_WRITES,
};

static bool cell_string(cn_batch batch, uint32_t col, const char *want)
{
    cn_value value;
    return cn_batch_value(batch, col, 0, &value) == CN_OK && value.type == CN_TYPE_STRING &&
           value.u.bytes.len == strlen(want) && memcmp(value.u.bytes.ptr, want, value.u.bytes.len) == 0;
}

CN_TEST(u_api_check_finding)
{
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    cn_result report;
    cn_batch batch;
    struct exec_funcs *funcs = nullptr;
    scratch_path(path, sizeof path, "check_finding");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(api_db_funcs(database, &funcs) == CN_OK && exec_func_register(funcs, &stat_add) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    // Base trees after a reopen, then the faulty count in the delta.
    CN_CHECK(exec_text(conn, "UNWIND range(1, 500) AS i CREATE (:P {id: i})") == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK);
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(api_db_funcs(database, &funcs) == CN_OK && exec_func_register(funcs, &stat_add) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CALL test.stat_add('P')") == CN_OK);

    // The page level reads only pages and finds nothing; the full level compares the count with the nodes.
    CN_CHECK(cn_check(conn, CN_CHECK_PAGES, &report, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(report, &batch, nullptr) == CN_EOF && cn_result_close(report) == CN_OK);
    CN_CHECK(cn_check(conn, CN_CHECK_FULL, &report, nullptr) == CN_OK);
    uint32_t cols = 0, rows = 0;
    CN_CHECK(cn_result_column_count(report, &cols) == CN_OK && cols == 5);
    static const char *const names[] = {"severity", "kind", "page", "keyspace", "detail"};
    for (uint32_t col = 0; col < 5; col++) {
        char name[16];
        uint32_t n = 0;
        CN_CHECK(cn_result_column_name(report, col, 0, name, sizeof name, &n) == CN_OK && n == strlen(names[col]) &&
                 memcmp(name, names[col], n) == 0);
    }
    CN_CHECK(cn_result_next(report, &batch, nullptr) == CN_OK);
    CN_CHECK(cn_batch_rows(batch, &rows) == CN_OK && rows == 1);
    cn_value page, keyspace, detail;
    CN_CHECK(cell_string(batch, 0, "error") && cell_string(batch, 1, "stat"));
    CN_CHECK(cn_batch_value(batch, 2, 0, &page) == CN_OK && page.type == CN_TYPE_NULL);
    CN_CHECK(cn_batch_value(batch, 3, 0, &keyspace) == CN_OK && keyspace.type == CN_TYPE_INT64 &&
             keyspace.u.i64 == FMT_KS_STATDELTA);
    CN_CHECK(cn_batch_value(batch, 4, 0, &detail) == CN_OK && detail.type == CN_TYPE_STRING);
    CN_CHECK(strstr((const char *)detail.u.bytes.ptr, "stat 1") != nullptr);
    CN_CHECK(cn_batch_release(batch) == CN_OK);
    CN_CHECK(cn_result_next(report, &batch, nullptr) == CN_EOF);
    CN_CHECK(cn_result_close(report) == CN_OK);

    CN_CHECK(cn_disconnect(conn) == CN_OK && all_closed(database));
    CN_CHECK(cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}

/* Delete only the incoming key of the first edge, leaving a valid page and an invalid graph. */
static cn_status proc_drop_twin(struct exec_ctx *ctx, const val_ref *, uint32_t, struct exec_proc_sink *sink)
{
    struct store_key key;
    const cn_slice name = {(const uint8_t *)"R", 1};
    const struct base_src src = base_src_slice(&name);
    bool found;
    uint64_t type;
    CN_TRY(store_name_find(ctx->txn, FMT_NAME_RTYPE, &src, &found, &type));
    if (!found) return CN_ERR_INTERNAL;
    store_key_ids(&key, FMT_KS_IN, (const uint64_t[]){sink->graph, 2, type, 1, 1}, 5);
    return store_del(ctx->txn, (struct store_wstate *)(void *)sink->state, ctx->wait, store_key_slice(&key));
}

CN_TEST(u_api_check_twin)
{
    static const struct func_entry drop = {
        .name = "test.drop_twin",
        .name_len = sizeof "test.drop_twin" - 1,
        .impl = (const void *)(uintptr_t)proc_drop_twin,
        .langs = 1u << CN_LANG_OPENCYPHER,
        .kind = FUNC_PROCEDURE_TABLE,
        .error_rule = FUNC_ERR_ANY,
        .side_effect = FUNC_FX_WRITES,
    };
    char path[MAX_PATH];
    cn_db database;
    cn_conn conn;
    struct exec_funcs *funcs = nullptr;
    scratch_path(path, sizeof path, "check_twin");
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(api_db_funcs(database, &funcs) == CN_OK && exec_func_register(funcs, &drop) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "CREATE (:P)-[:R]->(:P)") == CN_OK);
    CN_CHECK(exec_text(conn, "CALL test.drop_twin()") == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(db_open_at(path, &database) == CN_OK);
    CN_CHECK(cn_connect(database, &conn, nullptr) == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (a:P)-[r:R]->(b) RETURN id(r)") == CN_OK);
    CN_CHECK(exec_text(conn, "MATCH (a:P)<-[r:R]-(b) RETURN id(r)") == CN_OK);
    cn_result report;
    cn_batch batch;
    CN_CHECK(cn_check(conn, CN_CHECK_FULL, &report, nullptr) == CN_OK);
    CN_CHECK(cn_result_next(report, &batch, nullptr) == CN_OK && cell_string(batch, 1, "twin"));
    CN_CHECK(cn_batch_release(batch) == CN_OK && cn_result_close(report) == CN_OK);
    CN_CHECK(cn_disconnect(conn) == CN_OK && cn_close(database) == CN_OK);
    CN_CHECK(DeleteFileA(path));
}
